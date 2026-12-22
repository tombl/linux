// SPDX-License-Identifier: GPL-2.0
/*
 * Test extended attributes on ramfs (CONFIG_RAMFS_XATTR).
 *
 * Each test mounts a fresh ramfs instance in a private mount namespace.
 * The tests are skipped if ramfs was built without xattr support.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../../kselftest_harness.h"

#define USER_NAME	"user.ramfs_test"
#define TRUSTED_NAME	"trusted.ramfs_test"
#define VALUE		"value"
#define VALUE2		"another value"

/* Does the NUL-separated list of @len bytes in @list contain @name? */
static bool list_has(const char *list, ssize_t len, const char *name)
{
	const char *p;

	for (p = list; p < list + len; p += strlen(p) + 1)
		if (!strcmp(p, name))
			return true;
	return false;
}

FIXTURE(ramfs_xattr)
{
	char dir[64];
	char file[PATH_MAX];
};

FIXTURE_SETUP(ramfs_xattr)
{
	int fd;

	if (unshare(CLONE_NEWNS))
		SKIP(return, "unshare(CLONE_NEWNS): %s", strerror(errno));
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);

	snprintf(self->dir, sizeof(self->dir), "/tmp/ramfs_xattr.XXXXXX");
	ASSERT_NE(mkdtemp(self->dir), NULL);
	ASSERT_EQ(mount("ramfs", self->dir, "ramfs", 0, NULL), 0);

	snprintf(self->file, sizeof(self->file), "%s/file", self->dir);
	fd = open(self->file, O_CREAT | O_RDWR, 0644);
	ASSERT_GE(fd, 0);
	close(fd);

	if (setxattr(self->file, USER_NAME, VALUE, strlen(VALUE), 0) &&
	    errno == EOPNOTSUPP)
		SKIP(return, "ramfs without CONFIG_RAMFS_XATTR");
	ASSERT_EQ(removexattr(self->file, USER_NAME), 0);
}

FIXTURE_TEARDOWN(ramfs_xattr)
{
	umount2(self->dir, MNT_DETACH);
	rmdir(self->dir);
}

TEST_F(ramfs_xattr, user_set_get_list_remove)
{
	char buf[256];
	ssize_t len;

	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE, strlen(VALUE), 0), 0);

	len = getxattr(self->file, USER_NAME, buf, sizeof(buf));
	ASSERT_EQ(len, strlen(VALUE));
	ASSERT_EQ(memcmp(buf, VALUE, len), 0);

	/* size query, then a buffer that is too small */
	ASSERT_EQ(getxattr(self->file, USER_NAME, NULL, 0), strlen(VALUE));
	ASSERT_EQ(getxattr(self->file, USER_NAME, buf, 1), -1);
	ASSERT_EQ(errno, ERANGE);

	len = listxattr(self->file, buf, sizeof(buf));
	ASSERT_GT(len, 0);
	ASSERT_TRUE(list_has(buf, len, USER_NAME));
	ASSERT_EQ(listxattr(self->file, NULL, 0), len);

	ASSERT_EQ(removexattr(self->file, USER_NAME), 0);
	ASSERT_EQ(getxattr(self->file, USER_NAME, buf, sizeof(buf)), -1);
	ASSERT_EQ(errno, ENODATA);
	ASSERT_EQ(removexattr(self->file, USER_NAME), -1);
	ASSERT_EQ(errno, ENODATA);

	len = listxattr(self->file, buf, sizeof(buf));
	ASSERT_GE(len, 0);
	ASSERT_FALSE(list_has(buf, len, USER_NAME));
}

TEST_F(ramfs_xattr, create_replace_flags)
{
	char buf[256];

	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE, strlen(VALUE),
			   XATTR_REPLACE), -1);
	ASSERT_EQ(errno, ENODATA);

	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE, strlen(VALUE),
			   XATTR_CREATE), 0);
	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE2, strlen(VALUE2),
			   XATTR_CREATE), -1);
	ASSERT_EQ(errno, EEXIST);

	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE2, strlen(VALUE2),
			   XATTR_REPLACE), 0);
	ASSERT_EQ(getxattr(self->file, USER_NAME, buf, sizeof(buf)),
		  strlen(VALUE2));
	ASSERT_EQ(memcmp(buf, VALUE2, strlen(VALUE2)), 0);

	/* An empty value is a value, not a removal. */
	ASSERT_EQ(setxattr(self->file, USER_NAME, "", 0, 0), 0);
	ASSERT_EQ(getxattr(self->file, USER_NAME, buf, sizeof(buf)), 0);
}

TEST_F(ramfs_xattr, large_value)
{
	size_t size = XATTR_SIZE_MAX;
	char *in, *out;

	in = malloc(size);
	out = malloc(size);
	ASSERT_NE(in, NULL);
	ASSERT_NE(out, NULL);
	memset(in, 'x', size);

	ASSERT_EQ(setxattr(self->file, USER_NAME, in, size, 0), 0);
	ASSERT_EQ(getxattr(self->file, USER_NAME, out, size), size);
	ASSERT_EQ(memcmp(in, out, size), 0);

	free(in);
	free(out);
}

TEST_F(ramfs_xattr, ctime_updated)
{
	struct stat before, after;

	ASSERT_EQ(stat(self->file, &before), 0);
	/* Allow a coarse filesystem clock to advance even at HZ=100. */
	usleep(100000);
	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE, strlen(VALUE), 0), 0);
	ASSERT_EQ(stat(self->file, &after), 0);
	ASSERT_TRUE(after.st_ctim.tv_sec > before.st_ctim.tv_sec ||
		    (after.st_ctim.tv_sec == before.st_ctim.tv_sec &&
		     after.st_ctim.tv_nsec > before.st_ctim.tv_nsec));
}

TEST_F(ramfs_xattr, trusted_on_all_inode_types)
{
	static const char * const names[] = { "dir", "symlink", "fifo", "file" };
	char path[PATH_MAX], buf[256];
	ssize_t len;
	int i;

	if (geteuid())
		SKIP(return, "trusted.* xattrs need CAP_SYS_ADMIN");

	snprintf(path, sizeof(path), "%s/dir", self->dir);
	ASSERT_EQ(mkdir(path, 0755), 0);
	snprintf(path, sizeof(path), "%s/symlink", self->dir);
	ASSERT_EQ(symlink("dangling", path), 0);
	snprintf(path, sizeof(path), "%s/fifo", self->dir);
	ASSERT_EQ(mknod(path, S_IFIFO | 0644, 0), 0);

	for (i = 0; i < 4; i++) {
		snprintf(path, sizeof(path), "%s/%s", self->dir, names[i]);
		ASSERT_EQ(lsetxattr(path, TRUSTED_NAME, names[i],
				    strlen(names[i]), 0), 0);
	}

	for (i = 0; i < 4; i++) {
		snprintf(path, sizeof(path), "%s/%s", self->dir, names[i]);
		len = lgetxattr(path, TRUSTED_NAME, buf, sizeof(buf));
		ASSERT_EQ(len, strlen(names[i]));
		ASSERT_EQ(memcmp(buf, names[i], len), 0);

		len = llistxattr(path, buf, sizeof(buf));
		ASSERT_GT(len, 0);
		ASSERT_TRUE(list_has(buf, len, TRUSTED_NAME)) {
			TH_LOG("%s missing from listxattr", names[i]);
		}
	}

	/* The root directory has xattrs too. */
	ASSERT_EQ(setxattr(self->dir, TRUSTED_NAME, VALUE, strlen(VALUE), 0), 0);
	ASSERT_EQ(getxattr(self->dir, TRUSTED_NAME, buf, sizeof(buf)),
		  strlen(VALUE));
}

TEST_F(ramfs_xattr, user_not_on_symlink)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/symlink", self->dir);
	ASSERT_EQ(symlink("file", path), 0);
	ASSERT_EQ(lsetxattr(path, USER_NAME, VALUE, strlen(VALUE), 0), -1);
	ASSERT_EQ(errno, EPERM);
}

TEST_F(ramfs_xattr, survives_rename_and_link)
{
	char from[PATH_MAX], to[PATH_MAX], buf[256];

	ASSERT_EQ(setxattr(self->file, USER_NAME, VALUE, strlen(VALUE), 0), 0);

	snprintf(from, sizeof(from), "%s/link", self->dir);
	ASSERT_EQ(link(self->file, from), 0);
	ASSERT_EQ(unlink(self->file), 0);
	snprintf(to, sizeof(to), "%s/renamed", self->dir);
	ASSERT_EQ(rename(from, to), 0);

	ASSERT_EQ(getxattr(to, USER_NAME, buf, sizeof(buf)), strlen(VALUE));
	ASSERT_EQ(memcmp(buf, VALUE, strlen(VALUE)), 0);
}

/*
 * Free xattrs both by unlinking their inodes and by unmounting the
 * filesystem with them still attached; a fresh mount starts empty.
 */
TEST_F(ramfs_xattr, lifecycle)
{
	char path[PATH_MAX], name[64];
	int i, j, fd;

	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "%s/f%d", self->dir, i);
		fd = open(path, O_CREAT | O_RDWR, 0644);
		ASSERT_GE(fd, 0);
		for (j = 0; j < 8; j++) {
			snprintf(name, sizeof(name), "user.n%d", j);
			ASSERT_EQ(fsetxattr(fd, name, path, strlen(path), 0), 0);
		}
		close(fd);
		if (i % 2)
			ASSERT_EQ(unlink(path), 0);
	}

	/* An open, unlinked inode keeps its xattrs until the last close. */
	snprintf(path, sizeof(path), "%s/f0", self->dir);
	fd = open(path, O_RDWR);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(unlink(path), 0);
	ASSERT_EQ(fgetxattr(fd, "user.n0", NULL, 0), strlen(path));
	close(fd);

	ASSERT_EQ(umount(self->dir), 0);
	ASSERT_EQ(mount("ramfs", self->dir, "ramfs", 0, NULL), 0);

	fd = open(self->file, O_CREAT | O_RDWR, 0644);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(fgetxattr(fd, "user.n0", NULL, 0), -1);
	ASSERT_EQ(errno, ENODATA);
	close(fd);
}

TEST_HARNESS_MAIN
