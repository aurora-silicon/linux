// SPDX-License-Identifier: GPL-2.0
/*
 * PID 1 for the fault-injection boots: run one KUnit suite again and again
 * through debugfs and fail a different driver allocation each time.
 * Command line: b4.suite=NAME b4.req=START-END b4.rej=START-END b4.max=N
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FS "/sys/kernel/debug/failslab/"
static char cmd[8192];

static int put(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY), rc;

	if (fd < 0)
		return -errno;
	rc = write(fd, val, strlen(val)) < 0 ? -errno : 0;
	close(fd);
	return rc;
}

static long get(const char *path)
{
	char b[64] = "";
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	if (read(fd, b, sizeof(b) - 1) < 0)
		b[0] = 0;
	close(fd);
	return strtol(b, NULL, 0);
}

static void arg(const char *key, char *out, size_t n)
{
	char *p = strstr(cmd, key);
	size_t i = 0;

	out[0] = 0;
	if (!p)
		return;
	for (p += strlen(key); *p && *p != ' ' && *p != '\n' && i < n - 1; )
		out[i++] = *p++;
	out[i] = 0;
}

static void range(const char *key, const char *lo, const char *hi)
{
	char v[96], *dash;

	arg(key, v, sizeof(v));
	dash = strchr(v, '-');
	if (!dash) {
		printf("B4 ERROR no %s\n", key);
		return;
	}
	*dash = 0;
	if (put(lo, v) || put(hi, dash + 1))
		printf("B4 ERROR cannot set %s\n", key);
}

static void bye(const char *why)
{
	printf("B4 END %s\n", why);
	fflush(stdout);
	sleep(1);
	reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int main(void)
{
	char suite[128], run[256], num[32], line[512];
	int fd, max, n, fired = 0, dry = 0;
	long bad = 1 << 7 | 1 << 9;
	FILE *f;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	fd = open("/dev/console", O_RDWR);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0 || read(fd, cmd, sizeof(cmd) - 1) <= 0)
		bye("no-cmdline");
	arg("b4.suite=", suite, sizeof(suite));
	arg("b4.max=", num, sizeof(num));
	max = atoi(num);
	snprintf(run, sizeof(run), "/sys/kernel/debug/kunit/%s/run", suite);
	range("b4.req=", FS "require-start", FS "require-end");
	range("b4.rej=", FS "reject-start", FS "reject-end");
	put(FS "stacktrace-depth", "32");
	put(FS "ignore-gfp-wait", "N");
	put(FS "verbose", "2");
	put(FS "verbose_ratelimit_interval_ms", "0");
	put(FS "space", "0");
	put(FS "times", "1");

	printf("B4 BEGIN %s\n", suite);
	if (put(run, "1"))
		bye("no-run-file");
	/* A suite that warns by itself: only a crash stops it early then. */
	if (get("/proc/sys/kernel/tainted") & 1 << 7)
		bye("baseline-crashed");
	if (get("/proc/sys/kernel/tainted") & 1 << 9) {
		printf("B4 BASELINE warns\n");
		bad = 1 << 7;
	}
	put("/sys/kernel/debug/kmemleak", "clear");

	for (n = 1; n <= max; n++) {
		snprintf(num, sizeof(num), "%d", n);
		put(FS "interval", num);
		put(FS "times", "1");
		put(FS "probability", "100");
		printf("B4 RUN %s n=%d\n", suite, n);
		put(run, "1");
		put(FS "probability", "0");
		if (get(FS "times") == 0) {
			fired++;
			dry = 0;
		} else if (++dry >= 3) {
			break;
		}
		printf("B4 DONE n=%d fired=%d\n", n, fired);
		if (get("/proc/sys/kernel/tainted") & bad)
			bye("tainted");
	}
	sleep(6);
	put("/sys/kernel/debug/kmemleak", "scan");
	sleep(1);
	put("/sys/kernel/debug/kmemleak", "scan");
	f = fopen("/sys/kernel/debug/kmemleak", "r");
	for (n = 0; f && n < 400 && fgets(line, sizeof(line), f); n++)
		printf("B4 LEAK %s", line);
	bye("complete");
}
