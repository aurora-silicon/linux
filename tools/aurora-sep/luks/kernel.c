// SPDX-License-Identifier: GPL-2.0-only
#include <blkid.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libcryptsetup.h>
#include <libdevmapper.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include "kernel.h"

#define ANS_NODE	"/dev/apple-sep-ans"
#define ATTEST_NODE	"/dev/sep-attest"

struct map_io {
	int fd;
};

static bool in_initramfs(void)
{
	return access("/etc/initrd-release", F_OK) == 0;
}

static bool sep_module_loaded(void)
{
	return access("/sys/module/apple_sep", F_OK) == 0;
}

/* Refuse to load apple_sep inside initramfs unless it exposes keystore_only. */
static bool sep_module_supports_keystore_only(void)
{
	char *const argv[] = { "modinfo", "-F", "parm", "apple_sep", NULL };
	char *const envp[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL };
	static const char *const paths[] = { "/usr/sbin/modinfo", "/sbin/modinfo",
					     "/usr/bin/modinfo", "/bin/modinfo" };
	int pipefd[2];
	posix_spawn_file_actions_t fa;
	pid_t pid = -1;
	bool spawned = false;
	char buf[4096];
	size_t used = 0;
	int status = 0;

	if (pipe2(pipefd, O_CLOEXEC) < 0)
		return false;
	if (posix_spawn_file_actions_init(&fa)) {
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO) ||
	    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0)) {
		posix_spawn_file_actions_destroy(&fa);
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
		if (!posix_spawn(&pid, paths[i], &fa, NULL, argv, envp)) {
			spawned = true;
			break;
		}
	}
	posix_spawn_file_actions_destroy(&fa);
	close(pipefd[1]);
	if (!spawned) {
		close(pipefd[0]);
		return false;
	}
	while (used < sizeof(buf) - 1) {
		ssize_t n = read(pipefd[0], buf + used, sizeof(buf) - 1 - used);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (!n)
			break;
		used += (size_t)n;
	}
	{
		char discard[256];
		ssize_t n;

		do {
			n = read(pipefd[0], discard, sizeof(discard));
		} while (n > 0 || (n < 0 && errno == EINTR));
	}
	close(pipefd[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return false;
	buf[used] = '\0';
	for (const char *p = buf; *p; ) {
		const char *nl = strchr(p, '\n');

		if (!strncmp(p, "keystore_only:", 14))
			return true;
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

static void load_module_named(const char *modname, const char *param)
{
	char *const argv[] = { "modprobe", "-q", (char *)modname, (char *)param, NULL };
	char *const envp[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL };
	static const char *const paths[] = { "/usr/sbin/modprobe", "/sbin/modprobe",
					     "/usr/bin/modprobe" };
	pid_t pid;

	for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
		if (posix_spawn(&pid, paths[i], NULL, NULL, argv, envp))
			continue;
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
		return;
	}
}

static int node_ioctl(int *fd_cache, const char *node, const char *modname,
		      const char *modparam, bool auto_load, bool wait_if_loaded,
		      unsigned long request, void *arg)
{
	int fd = *fd_cache;

	if (fd < 0)
		fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT && (auto_load || wait_if_loaded)) {
		if (auto_load)
			load_module_named(modname, modparam);
		/* devtmpfs makes the node before modprobe returns; udev may lag. */
		for (int i = 0; i < 50 && fd < 0; i++) {
			if (i)
				nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
			fd = open(node, O_RDWR | O_CLOEXEC);
			if (fd < 0 && errno != ENOENT)
				break;
		}
	}
	if (fd < 0)
		return -errno;
	*fd_cache = fd;
	return ioctl(fd, request, arg) ? -errno : 0;
}

static int ans_ioctl(unsigned long request, void *arg)
{
	static int fd = -1;
	bool auto_load = true;

	/*
	 * apple-sep-ans depends on apple_sep. In the initramfs, never let
	 * modprobe apple-sep-ans implicitly pull in apple_sep without
	 * keystore_only=1.
	 */
	if (fd < 0 && in_initramfs()) {
		if (!sep_module_loaded() && sep_module_supports_keystore_only())
			load_module_named("apple_sep", "keystore_only=1");
		auto_load = sep_module_loaded();
	}
	return node_ioctl(&fd, ANS_NODE, "apple-sep-ans", NULL, auto_load,
			  false, request, arg);
}

static int attest_ioctl(unsigned long request, void *arg, bool auto_load)
{
	static int fd = -1;
	bool initrd = in_initramfs();
	bool can_load = auto_load;

	if (fd < 0 && initrd && can_load && !sep_module_loaded())
		can_load = sep_module_supports_keystore_only();
	return node_ioctl(&fd, ATTEST_NODE, "apple_sep",
			  initrd ? "keystore_only=1" : NULL,
			  can_load, initrd && sep_module_loaded(),
			  request, arg);
}

int ans_info(struct apple_sep_ans_info *info)
{
	return ans_ioctl(APPLE_SEP_ANS_GET_INFO, info);
}

int ans_create(struct apple_sep_ans_key *key)
{
	return ans_ioctl(APPLE_SEP_ANS_CREATE, key);
}

int ans_verify(const struct apple_sep_ans_key *key)
{
	return ans_ioctl(APPLE_SEP_ANS_VERIFY, (void *)key);
}

int ans_load(const struct apple_sep_ans_load *load)
{
	return ans_ioctl(APPLE_SEP_ANS_LOAD, (void *)load);
}

int sep_attest_info(struct sep_attest_info *info)
{
	memset(info, 0, sizeof(*info));
	return attest_ioctl(ATTEST_INFO_CMD, info, true);
}

int sep_attest_mbl_read(uint8_t *buf, size_t cap, size_t *out_len)
{
	size_t off = 0;

	*out_len = 0;
	while (off < cap) {
		struct sep_attest_read rd = {
			.data = (uintptr_t)(buf + off),
			.len = (uint32_t)(cap - off),
			.op_or_offset = (uint32_t)off,
		};
		int ret = attest_ioctl(ATTEST_MBL_READ_CMD, &rd, true);

		if (ret)
			return ret;
		if (!rd.len)
			break;
		if (rd.len > cap - off)
			return -EIO;
		off += rd.len;
	}
	*out_len = off;
	return 0;
}

int sep_policy_info(struct sep_attest_policy_info *info)
{
	memset(info, 0, sizeof(*info));
	return attest_ioctl(ATTEST_POLICY_INFO_CMD, info, true);
}

int sep_policy_seal(struct sep_attest_policy_seal *req)
{
	return attest_ioctl(ATTEST_POLICY_SEAL_CMD, req, true);
}

int sep_policy_unseal(struct sep_attest_policy_unseal *req)
{
	return attest_ioctl(ATTEST_POLICY_UNSEAL_CMD, req, true);
}

int sep_policy_lock_unseal(void)
{
	/*
	 * In the initramfs, do not auto-probe apple_sep on plaintext roots
	 * where it was never loaded; if it is already loaded, wait briefly
	 * for /dev/sep-attest and latch it closed.
	 */
	return attest_ioctl(ATTEST_POLICY_LOCK_UNSEAL_CMD, NULL, !in_initramfs());
}

int sep_policy_unseal_locked(bool *locked)
{
	uint32_t state = 0;
	int ret = attest_ioctl(ATTEST_POLICY_UNSEAL_STATE_CMD, &state, !in_initramfs());

	if (!ret)
		*locked = state != 0;
	return ret;
}

int sw_map_activate(struct crypt_device *cd, const char *name,
		    const uint8_t *vk, size_t vk_len,
		    bool readonly, bool discards)
{
	uint32_t flags = (readonly ? CRYPT_ACTIVATE_READONLY : 0) |
			 (discards ? CRYPT_ACTIVATE_ALLOW_DISCARDS : 0);
	int ret = crypt_activate_by_volume_key(cd, name, (const char *)vk,
					       vk_len, flags);

	return ret < 0 ? ret : 0;
}

int disk_open(const char *path, int mode, bool exclusive, struct disk *disk)
{
	int fd = open(path, mode | (exclusive ? O_EXCL : 0) | O_CLOEXEC);
	int ret;

	if (fd < 0)
		return -errno;
	ret = disk_get(fd, disk);
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}

int disk_get(int fd, struct disk *disk)
{
	struct stat st;

	if (fstat(fd, &st))
		return -errno;
	if (!S_ISBLK(st.st_mode))
		return -ENOTBLK;
	disk->major = major(st.st_rdev);
	disk->minor = minor(st.st_rdev);
	return ioctl(fd, BLKGETSIZE64, &disk->bytes) ? -errno : 0;
}

void disk_flush_cache(int fd)
{
	(void)fsync(fd);
	(void)ioctl(fd, BLKFLSBUF, 0);
}

/* An attribute of the disk's inline encryption, of the parent for a partition. */
static bool crypto_attr(const struct disk *disk, const char *name, uint64_t *value)
{
	static const char *const where[] = { "queue", "../queue" };
	char path[256];
	bool found = false;

	for (size_t i = 0; i < 2 && !found; i++) {
		FILE *f;

		snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/%s/crypto/%s",
			 disk->major, disk->minor, where[i], name);
		f = fopen(path, "re");
		if (!f)
			continue;
		/* hw_wrapped_keys has no number to read: that it is there counts. */
		*value = 0;
		if (fscanf(f, "%" SCNi64, value) != 1)
			*value = 0;
		fclose(f);
		found = true;
	}
	return found;
}

int disk_takes_enclave_keys(const struct disk *disk)
{
	uint64_t wrapped, sizes;

	if (!crypto_attr(disk, "hw_wrapped_keys", &wrapped) ||
	    !crypto_attr(disk, "modes/AES-256-XTS", &sizes) ||
	    !(sizes & APPLE_SEP_ANS_SECTOR_SIZE))
		return -ENOTSUP;
	return 0;
}

int disk_part_type(int fd, const struct disk *disk, char type[static PART_TYPE_LEN + 1])
{
	const char *scheme, *found;
	blkid_probe probe;
	int ret = -ENODATA;
	char path[64];

	/* The kernel knows what is a partition, whatever the disk says by now. */
	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/partition", disk->major, disk->minor);
	if (access(path, F_OK))
		return -ENODEV;

	probe = blkid_new_probe();
	if (probe && !blkid_probe_set_device(probe, fd, 0, 0) &&
	    !blkid_probe_enable_superblocks(probe, 0) &&
	    !blkid_probe_enable_partitions(probe, 1) &&
	    !blkid_probe_set_partitions_flags(probe, BLKID_PARTS_ENTRY_DETAILS) &&
	    blkid_do_fullprobe(probe) >= 0 &&
	    !blkid_probe_lookup_value(probe, "PART_ENTRY_SCHEME", &scheme, NULL) &&
	    !blkid_probe_lookup_value(probe, "PART_ENTRY_TYPE", &found, NULL) &&
	    !strcmp(scheme, "gpt") && strlen(found) == PART_TYPE_LEN) {
		for (size_t i = 0; i <= PART_TYPE_LEN; i++)
			type[i] = tolower((unsigned char)found[i]);
		ret = 0;
	}
	blkid_free_probe(probe);
	return ret;
}

/* libdevmapper prints what goes wrong; dm_task_get_errno() says why. */
static int map_run(int type, const char *name, const char *uuid, bool uevent,
		   struct mapping *map)
{
	struct dm_task *task = dm_task_create(type);
	uint32_t cookie = 0;
	struct dm_info info;
	int ret = -ENOMEM;

	if (!task)
		return ret;
	if (!dm_task_set_name(task, name) || (uuid && !dm_task_set_uuid(task, uuid)))
		goto out;
	if (type == DM_DEVICE_REMOVE)
		dm_task_retry_remove(task);
	if (uevent && !dm_task_set_cookie(task, &cookie, 0))
		goto out;
	ret = 0;
	if (!dm_task_run(task))
		ret = -(dm_task_get_errno(task) ?: EIO);
	if (uevent)
		dm_udev_wait(cookie);
	if (!ret && map) {
		memset(map, 0, sizeof(*map));
		if (!dm_task_get_info(task, &info)) {
			ret = -EIO;
			goto out;
		}
		map->exists = info.exists;
		map->live = info.live_table;
		map->users = info.open_count;
		map->major = info.major;
		map->minor = info.minor;
		snprintf(map->uuid, sizeof(map->uuid), "%s",
			 info.exists && dm_task_get_uuid(task) ? dm_task_get_uuid(task) : "");
	}
out:
	dm_task_destroy(task);
	return ret;
}

int map_create(const char *name, const char *uuid, struct mapping *map)
{
	return map_run(DM_DEVICE_CREATE, name, uuid, false, map);
}

int map_resume(const char *name)
{
	int ret = map_run(DM_DEVICE_RESUME, name, NULL, true, NULL);

	dm_task_update_nodes();
	return ret;
}

int map_remove(const char *name)
{
	int ret = map_run(DM_DEVICE_REMOVE, name, NULL, true, NULL);

	dm_task_update_nodes();
	return ret;
}

int map_get(const char *name, struct mapping *map)
{
	int ret = map_run(DM_DEVICE_INFO, name, NULL, false, map);

	if (ret == -ENXIO) {
		memset(map, 0, sizeof(*map));
		ret = 0;
	}
	return ret;
}

int map_io_open(const char *name, int raw_fd, uint64_t data_offset,
		uint64_t data_size, bool readonly, struct map_io **out)
{
	char path[256];
	int flags = (readonly ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_DIRECT;
	int fd = -1;
	struct map_io *io;

	(void)raw_fd;
	(void)data_offset;
	(void)data_size;
	snprintf(path, sizeof(path), "/dev/mapper/%s", name);
	for (int i = 0; i < 50 && fd < 0; i++) {
		if (i)
			nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
		fd = open(path, flags);
		if (fd < 0 && errno == EINVAL) {
			flags &= ~O_DIRECT;
			fd = open(path, flags);
		}
		if (fd < 0 && errno != ENOENT)
			break;
	}
	if (fd < 0)
		return -errno;
	io = calloc(1, sizeof(*io));
	if (!io) {
		close(fd);
		return -ENOMEM;
	}
	io->fd = fd;
	*out = io;
	return 0;
}

ssize_t map_io_pread(struct map_io *io, void *buf, size_t len, uint64_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(io->fd, (uint8_t *)buf + done, len - done,
				  (off_t)(off + done));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? -errno : -EIO;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

ssize_t map_io_pwrite(struct map_io *io, const void *buf, size_t len, uint64_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pwrite(io->fd, (const uint8_t *)buf + done, len - done,
				   (off_t)(off + done));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? -errno : -EIO;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

int map_io_sync(struct map_io *io)
{
	return fdatasync(io->fd) ? -errno : 0;
}

void map_io_close(struct map_io *io)
{
	if (!io)
		return;
	if (io->fd >= 0) {
		(void)fsync(io->fd);
		(void)ioctl(io->fd, BLKFLSBUF, 0);
		close(io->fd);
	}
	free(io);
}
