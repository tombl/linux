// SPDX-License-Identifier: GPL-2.0-only
/*
 * Execs from a CLONE_VM (vfork) child and from a plain (fork-like) clone
 * child must give the new image the credentials execve() defines, whether
 * the child changed its own credentials first, as login and sudo do, or the
 * executable is set-id. Some architectures run an exec in the same context
 * that hosted the child before it, and must not do so when the credentials
 * change; this checks what the new image sees either way.
 *
 * Runs as root. Each case runs in a child of its own, so a case that changes
 * credentials leaves the next one unaffected.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest.h"

#define USER 1000
#define STACK_SIZE (256 * 1024)

static char self[4096];
static char dir[] = "/tmp/exec_creds.XXXXXX";
static char setuid_copy[4096];
static char setgid_copy[4096];

/* "check uid euid gid egid": exit 0 if this image runs with exactly those. */
static int check(char **argv)
{
	uid_t uid = getuid(), euid = geteuid();
	gid_t gid = getgid(), egid = getegid();

	if (uid == (uid_t)atoi(argv[2]) && euid == (uid_t)atoi(argv[3]) &&
	    gid == (gid_t)atoi(argv[4]) && egid == (gid_t)atoi(argv[5]))
		return 0;
	printf("# got uid %u euid %u gid %u egid %u, want %s %s %s %s\n", uid,
	       euid, gid, egid, argv[2], argv[3], argv[4], argv[5]);
	return 1;
}

/* Raw syscalls: libc's set*id() may coordinate threads, unsafe in vfork. */
static int become(uid_t uid, gid_t gid)
{
	if (syscall(SYS_setgroups, 0, NULL) ||
	    syscall(SYS_setresgid, gid, gid, gid) ||
	    syscall(SYS_setresuid, uid, uid, uid))
		return -1;
	return 0;
}

struct exec_args {
	const char *path;
	const char *want[4];
	/* Credentials to take before the exec, or -1 to keep them. */
	int become_uid;
};

static int exec_child(void *arg)
{
	struct exec_args *a = arg;
	char *argv[] = { (char *)a->path, "check", (char *)a->want[0],
			 (char *)a->want[1], (char *)a->want[2],
			 (char *)a->want[3], NULL };

	if (a->become_uid >= 0 && become(a->become_uid, a->become_uid))
		_exit(126);
	execv(a->path, argv);
	_exit(127);
}

static int wait_status(pid_t pid)
{
	int status;

	if (pid < 0)
		return -1;
	if (waitpid(pid, &status, __WALL) != pid)
		return -1;
	if (!WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

/* Clones a child that execs; CLONE_VM | CLONE_VFORK for a vfork. */
static int spawn(unsigned long flags, struct exec_args *a)
{
	char *stack = malloc(STACK_SIZE);
	int ret;

	if (!stack)
		return -1;
	ret = wait_status(clone(exec_child, stack + STACK_SIZE,
				flags | SIGCHLD, a));
	free(stack);
	return ret;
}

struct case_args {
	const char *name;
	unsigned long flags;
	struct exec_args exec;
	/* Run the clone from a process that first became USER. */
	bool as_user;
};

static int run_case(void *arg)
{
	struct case_args *c = arg;

	if (c->as_user && become(USER, USER))
		_exit(125);
	_exit(spawn(c->flags, &c->exec) == 0 ? 0 : 1);
}

static void test(struct case_args c)
{
	char *stack = malloc(STACK_SIZE);
	int status;

	if (!stack) {
		ksft_test_result_fail("%s: out of memory\n", c.name);
		return;
	}
	status = wait_status(clone(run_case, stack + STACK_SIZE, SIGCHLD, &c));
	free(stack);
	ksft_test_result(status == 0, "%s\n", c.name);
}

static int copy_file(const char *from, const char *to, uid_t uid, gid_t gid,
		     mode_t mode)
{
	char buf[65536];
	ssize_t n;
	int in, out, ret = -1;

	in = open(from, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return -1;
	out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
	if (out < 0)
		goto close_in;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			goto close_out;
	if (n == 0 && !fchown(out, uid, gid) && !fchmod(out, mode))
		ret = 0;
close_out:
	close(out);
close_in:
	close(in);
	return ret;
}

int main(int argc, char **argv)
{
	ssize_t len;

	if (argc == 6 && !strcmp(argv[1], "check"))
		return check(argv);

	ksft_print_header();
	if (geteuid() != 0)
		ksft_exit_skip("must run as root\n");

	len = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (len < 0)
		ksft_exit_fail_msg("readlink /proc/self/exe: %s\n", strerror(errno));
	self[len] = 0;
	if (!mkdtemp(dir) || chmod(dir, 0755))
		ksft_exit_fail_msg("mkdtemp: %s\n", strerror(errno));
	snprintf(setuid_copy, sizeof(setuid_copy), "%s/setuid-root", dir);
	snprintf(setgid_copy, sizeof(setgid_copy), "%s/setgid-user", dir);
	if (copy_file(self, setuid_copy, 0, 0, 04755) ||
	    copy_file(self, setgid_copy, 0, USER, 02755))
		ksft_exit_fail_msg("copying %s: %s\n", self, strerror(errno));

	ksft_set_plan(10);
	for (int vm = 1; vm >= 0; vm--) {
		unsigned long flags = vm ? CLONE_VM | CLONE_VFORK : 0;
		const char *kind = vm ? "vfork child" : "fork child";
		char name[128];

#define CASE(desc, ...)                                                     \
	do {                                                                \
		snprintf(name, sizeof(name), "%s %s", kind, desc);          \
		test((struct case_args){ .name = name, .flags = flags,      \
					 __VA_ARGS__ });                     \
	} while (0)

		CASE("execs as root",
		     .exec = { self, { "0", "0", "0", "0" }, -1 });
		CASE("becomes a user, then execs",
		     .exec = { self, { "1000", "1000", "1000", "1000" }, USER });
		CASE("of root execs a setuid-root image",
		     .exec = { setuid_copy, { "0", "0", "0", "0" }, -1 });
		CASE("of a user execs a setuid-root image",
		     .exec = { setuid_copy, { "1000", "0", "1000", "1000" }, -1 },
		     .as_user = true);
		CASE("of root execs a setgid image",
		     .exec = { setgid_copy, { "0", "0", "0", "1000" }, -1 });
#undef CASE
	}

	unlink(setuid_copy);
	unlink(setgid_copy);
	rmdir(dir);
	ksft_finished();
}
