// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test that an exec which changes the effective user id reports AT_SECURE,
 * and one that does not, does not. Programs and C libraries use AT_SECURE to
 * distrust the environment that an unprivileged caller hands a program that
 * gained privileges.
 *
 * Run as root. The test copies itself twice, one copy setuid root, and runs
 * each copy as an unprivileged user, which reports what its auxiliary vector
 * says through its exit status. It spawns rather than forks, so it also runs
 * where there is no fork.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest.h"

#define UNPRIVILEGED 65534

extern char **environ;

/*
 * The auxiliary vector as the kernel wrote it. getauxval(AT_SECURE) will not
 * do: musl answers it from its own check, which also counts a uid that
 * differs from the euid as secure.
 */
static unsigned long raw_auxv(unsigned long type)
{
	unsigned long entry[2];
	unsigned long value = -1;
	int fd = open("/proc/self/auxv", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	while (read(fd, entry, sizeof(entry)) == sizeof(entry) && entry[0]) {
		if (entry[0] == type) {
			value = entry[1];
			break;
		}
	}
	close(fd);
	return value;
}

/*
 * In the copy: exit 0 if AT_SECURE and the effective id are as expected,
 * else 10 plus AT_SECURE.
 */
static int report(const char *expect)
{
	unsigned long secure = raw_auxv(AT_SECURE);
	unsigned long euid = raw_auxv(AT_EUID);

	if (secure > 1 || euid == (unsigned long)-1)
		return 4;
	if (!strcmp(expect, "secure"))
		return secure == 1 && euid == 0 ? 0 : 10 + (int)secure;
	return secure == 0 && euid == UNPRIVILEGED ? 0 : 10 + (int)secure;
}

/* In a spawned child: become unprivileged and run the copy. */
static int drop_and_exec(const char *copy, const char *expect)
{
	if (setgroups(0, NULL) || setresgid(UNPRIVILEGED, UNPRIVILEGED, UNPRIVILEGED) ||
	    setresuid(UNPRIVILEGED, UNPRIVILEGED, UNPRIVILEGED)) {
		perror("# dropping privileges");
		return 2;
	}
	execl(copy, copy, "--report", expect, (char *)NULL);
	perror("# exec");
	return 3;
}

static int copy_self(const char *to, mode_t mode)
{
	char buf[65536];
	ssize_t n;
	int in, out;

	in = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return -1;
	unlink(to);
	out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
	if (out < 0) {
		close(in);
		return -1;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n) {
			n = -1;
			break;
		}
	}
	close(in);
	if (close(out) || n < 0 || chown(to, 0, 0) || chmod(to, mode))
		return -1;
	return 0;
}

static void check(const char *self, const char *copy, const char *expect,
		  const char *name)
{
	char *argv[] = { (char *)self, "--drop", (char *)copy, (char *)expect, NULL };
	int status;
	pid_t pid;
	int err;

	err = posix_spawn(&pid, self, NULL, NULL, argv, environ);
	if (err) {
		ksft_test_result_fail("%s: posix_spawn: %s\n", name, strerror(err));
		return;
	}
	if (waitpid(pid, &status, 0) != pid) {
		ksft_test_result_fail("%s: waitpid: %s\n", name, strerror(errno));
		return;
	}
	if (!WIFEXITED(status))
		ksft_test_result_fail("%s: child did not exit\n", name);
	else if (WEXITSTATUS(status) >= 10)
		ksft_test_result_fail("%s: AT_SECURE was %d\n", name,
				      WEXITSTATUS(status) - 10);
	else
		ksft_test_result(WEXITSTATUS(status) == 0, "%s\n", name);
}

int main(int argc, char **argv)
{
	char self[4096], dir[] = "/tmp/secureexec.XXXXXX";
	char setuid_copy[sizeof(dir) + 16], plain_copy[sizeof(dir) + 16];
	ssize_t len;

	if (argc == 3 && !strcmp(argv[1], "--report"))
		return report(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "--drop"))
		return drop_and_exec(argv[2], argv[3]);

	ksft_print_header();
	if (geteuid() != 0)
		ksft_exit_skip("must run as root\n");
	ksft_set_plan(2);

	len = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (len < 0)
		ksft_exit_fail_msg("readlink /proc/self/exe: %s\n", strerror(errno));
	self[len] = '\0';

	mkdir("/tmp", 01777);
	if (!mkdtemp(dir))
		ksft_exit_fail_msg("mkdtemp: %s\n", strerror(errno));
	chmod(dir, 0755);
	snprintf(setuid_copy, sizeof(setuid_copy), "%s/setuid", dir);
	snprintf(plain_copy, sizeof(plain_copy), "%s/plain", dir);
	if (copy_self(setuid_copy, 04755) || copy_self(plain_copy, 0755))
		ksft_exit_fail_msg("copying %s: %s\n", self, strerror(errno));

	check(self, setuid_copy, "secure", "setuid root exec by another user sets AT_SECURE");
	check(self, plain_copy, "plain", "plain exec by the same user leaves AT_SECURE clear");

	unlink(setuid_copy);
	unlink(plain_copy);
	rmdir(dir);
	ksft_finished();
}
