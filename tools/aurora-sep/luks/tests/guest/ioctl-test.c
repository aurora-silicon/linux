// SPDX-License-Identifier: GPL-2.0-only
/*
 * What /dev/apple-sep-ans does with requests aurora-sep-luks never makes.
 *   ioctl-test MAJOR MINOR	a disk that takes no enclave keys
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <linux/apple-sep-ans.h>
#include <linux/dm-ioctl.h>

static int bad;

static void expect(const char *what, int ret, int want)
{
	int got = ret ? errno : 0;

	if (got != want) {
		printf("RIG FAIL ioctl %s: %s, expected %s\n", what, strerror(got), strerror(want));
		bad = 1;
	}
}

static void broken(const char *what)
{
	printf("RIG FAIL ioctl %s\n", what);
	bad = 1;
}

static int dm(int fd, unsigned long request, struct dm_ioctl *arg)
{
	memset(arg, 0, sizeof(*arg));
	arg->version[0] = DM_VERSION_MAJOR;
	arg->data_size = sizeof(*arg);
	strcpy(arg->name, "raw");
	return ioctl(fd, request, arg);
}

int main(int argc, char **argv)
{
	static struct apple_sep_ans_key key, copy;
	static struct apple_sep_ans_load load;
	struct dm_ioctl map;
	struct stat st;
	int fd = open("/dev/apple-sep-ans", O_RDWR), control = open("/dev/mapper/control", O_RDWR);

	if (argc != 3 || fd < 0 || control < 0 || stat("/dev/apple-sep-ans", &st))
		return 2;
	if ((st.st_mode & 07777) != 0600 || st.st_uid)
		broken("node is not private to root");
	expect("unknown", ioctl(fd, _IO(APPLE_SEP_ANS_IOC_MAGIC, 0x5f)), ENOTTY);
	expect("info, no buffer", ioctl(fd, APPLE_SEP_ANS_GET_INFO, NULL), EFAULT);
	expect("create, no buffer", ioctl(fd, APPLE_SEP_ANS_CREATE, NULL), EFAULT);
	expect("load, no buffer", ioctl(fd, APPLE_SEP_ANS_LOAD, NULL), EFAULT);
	expect("create, no secret", ioctl(fd, APPLE_SEP_ANS_CREATE, &key), EINVAL);

	memset(key.secret, 7, sizeof(key.secret));
	expect("create", ioctl(fd, APPLE_SEP_ANS_CREATE, &key), 0);
	if (memcmp(key.secret, copy.secret, sizeof(key.secret)))
		broken("create gave the secret back");
	memset(key.secret, 7, sizeof(key.secret));
	expect("verify", ioctl(fd, APPLE_SEP_ANS_VERIFY, &key), 0);
	copy = key;
	copy.record_len = sizeof(copy.record) + 1;
	expect("verify, too long", ioctl(fd, APPLE_SEP_ANS_VERIFY, &copy), EINVAL);
	copy.record_len = ~0U;
	expect("verify, far too long", ioctl(fd, APPLE_SEP_ANS_VERIFY, &copy), EINVAL);
	copy = key;
	copy.secret[0]++;
	expect("verify, wrong secret", ioctl(fd, APPLE_SEP_ANS_VERIFY, &copy), EBADMSG);

	load.key = key;
	load.sectors = 8;
	load.dm_major = 1000;
	expect("load, no mapped device", ioctl(fd, APPLE_SEP_ANS_LOAD, &load), ENXIO);
	load.flags = 1U << 31;
	expect("load, unknown flag", ioctl(fd, APPLE_SEP_ANS_LOAD, &load), EINVAL);
	load.flags = 0;

	expect("make a mapping", dm(control, DM_DEV_CREATE, &map), 0);
	load.dm_major = major(map.dev);
	load.dm_minor = minor(map.dev);
	load.data_major = 1000;
	if (!ioctl(fd, APPLE_SEP_ANS_LOAD, &load))
		broken("load without a disk worked");
	load.data_major = atoi(argv[1]);
	load.data_minor = atoi(argv[2]);
	if (!ioctl(fd, APPLE_SEP_ANS_LOAD, &load))
		broken("load on a disk without inline encryption worked");
	expect("look at the mapping", dm(control, DM_DEV_STATUS, &map), 0);
	if (map.flags & (DM_ACTIVE_PRESENT_FLAG | DM_INACTIVE_PRESENT_FLAG))
		broken("a failed load left a table");
	expect("remove the mapping", dm(control, DM_DEV_REMOVE, &map), 0);

	/* An inherited descriptor is no use without the capability. */
	if (setresuid(1000, 1000, 1000))
		return 2;
	expect("verify, not root", ioctl(fd, APPLE_SEP_ANS_VERIFY, &key), EPERM);
	expect("info, not root", ioctl(fd, APPLE_SEP_ANS_GET_INFO, &copy), EPERM);
	expect("open, not root", open("/dev/apple-sep-ans", O_RDWR) < 0, EACCES);
	puts(bad ? "RIG ioctls bad" : "RIG ioctls good");
	return bad;
}
