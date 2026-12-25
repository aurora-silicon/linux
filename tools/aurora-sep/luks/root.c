// SPDX-License-Identifier: GPL-2.0-only
/*
 * Root filesystem encryption enable/disable and initramfs staged execution
 * for Btrfs roots (FileVault SEP ANS and Software LUKS2).
 *
 * Copyright 2026 Dj
 */

#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <mntent.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"
#include "header.h"
#include "kernel.h"
#include "migrate.h"
#include "root.h"

extern char **environ;

#define BTRFS_SUPER_OFFSET	65536ULL
#define BTRFS_SUPER_LEN		4096U
#define BTRFS_MAGIC		"_BHRfS_M"
#define BTRFS_FSID_OFF		0x20U
#define BTRFS_MAGIC_OFF		0x40U
#define BTRFS_TOTAL_BYTES_OFF	0x70U
#define BTRFS_SECTORSIZE_OFF	0x90U
#define MIN_ROOT_BYTES		(64ULL << 20)
#define MIN_SHRINK_FREE_BYTES	(64ULL << 20)

struct btrfs_info {
	char uuid[40];
	uint64_t total_bytes;
	uint32_t sectorsize;
};

/* ------------------------------------------------------------ small helpers */

static int mkdir_p(const char *path, mode_t mode)
{
	char buf[PATH_MAX];
	size_t len = strlen(path);

	if (!len || len >= sizeof(buf))
		return -ENAMETOOLONG;
	memcpy(buf, path, len + 1);
	for (char *p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, mode) && errno != EEXIST)
			return -errno;
		*p = '/';
	}
	if (mkdir(buf, mode) && errno != EEXIST)
		return -errno;
	return 0;
}

static bool shred_and_unlink(const char *path)
{
	struct stat st;
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return errno == ENOENT;
	if (!fstat(fd, &st) && st.st_size > 0) {
		uint8_t zero[4096] = {};
		off_t off = 0;

		while (off < st.st_size) {
			size_t n = (size_t)(st.st_size - off);

			if (n > sizeof(zero))
				n = sizeof(zero);
			if (!write_all(fd, zero, n, off))
				break;
			off += (off_t)n;
		}
		(void)fsync(fd);
	}
	close(fd);
	return !unlink(path) || errno == ENOENT;
}

static bool have_program(const char *name)
{
	const char *path_env = getenv("PATH");
	const char *p;
	char cand[PATH_MAX];

	if (strchr(name, '/'))
		return access(name, X_OK) == 0;
	if (!path_env)
		path_env = "/usr/sbin:/usr/bin:/sbin:/bin";
	p = path_env;
	while (*p) {
		const char *sep = strchr(p, ':');
		size_t dlen = sep ? (size_t)(sep - p) : strlen(p);

		if (dlen && dlen + 1 + strlen(name) < sizeof(cand)) {
			memcpy(cand, p, dlen);
			cand[dlen] = '/';
			strcpy(cand + dlen + 1, name);
			if (access(cand, X_OK) == 0)
				return true;
		}
		if (!sep)
			break;
		p = sep + 1;
	}
	return false;
}

static int run_program(char *const argv[])
{
	pid_t pid;
	int status = 0;
	int err = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);

	if (err)
		return -err;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -EIO;
}

static bool generate_uuid_v4(char out[static 40])
{
	uint8_t b[16];

	if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b))
		return false;
	b[6] = (b[6] & 0x0fU) | 0x40U;
	b[8] = (b[8] & 0x3fU) | 0x80U;
	snprintf(out, 40,
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
		 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return true;
}

static bool format_uuid(const uint8_t b[16], char out[static 40])
{
	snprintf(out, 40,
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
		 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return true;
}

static bool write_text_atomic(const char *path, const char *content, mode_t mode)
{
	char tmp[PATH_MAX];
	int fd;
	size_t len = strlen(content);

	if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= sizeof(tmp))
		return false;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return false;
	if ((len && !write_all(fd, (const uint8_t *)content, len, 0)) ||
	    fchmod(fd, mode) || fsync(fd)) {
		close(fd);
		unlink(tmp);
		return false;
	}
	close(fd);
	if (rename(tmp, path)) {
		unlink(tmp);
		return false;
	}
	return true;
}

static char *read_text_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	char *buf;

	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) || st.st_size < 0 || st.st_size > (1 << 20)) {
		close(fd);
		return NULL;
	}
	buf = malloc((size_t)st.st_size + 1);
	if (!buf) {
		close(fd);
		return NULL;
	}
	if (st.st_size > 0 && !read_all(fd, (uint8_t *)buf, (size_t)st.st_size, 0)) {
		free(buf);
		close(fd);
		return NULL;
	}
	buf[st.st_size] = '\0';
	close(fd);
	return buf;
}

/* ----------------------------------------------------------- Btrfs helpers */

static int read_btrfs_super(int fd, struct btrfs_info *info)
{
	uint8_t sb[BTRFS_SUPER_LEN];
	uint64_t total_le;
	uint32_t sec_le;

	if (!read_all(fd, sb, sizeof(sb), (off_t)BTRFS_SUPER_OFFSET))
		return -EIO;
	if (memcmp(sb + BTRFS_MAGIC_OFF, BTRFS_MAGIC, 8))
		return -ENOENT;
	format_uuid(sb + BTRFS_FSID_OFF, info->uuid);
	memcpy(&total_le, sb + BTRFS_TOTAL_BYTES_OFF, sizeof(total_le));
	memcpy(&sec_le, sb + BTRFS_SECTORSIZE_OFF, sizeof(sec_le));
	info->total_bytes = le64toh(total_le);
	info->sectorsize = le32toh(sec_le);
	return 0;
}

static bool find_mountpoint_for_device(const char *device, char *mnt_out, size_t mnt_len)
{
	struct stat dev_st;
	FILE *f;
	struct mntent *ent;
	bool found = false;

	if (stat(device, &dev_st))
		return false;
	f = setmntent("/proc/self/mounts", "r");
	if (!f)
		return false;
	while ((ent = getmntent(f)) != NULL) {
		struct stat src_st;

		if (!strcmp(ent->mnt_fsname, device)) {
			snprintf(mnt_out, mnt_len, "%s", ent->mnt_dir);
			found = true;
			break;
		}
		if (S_ISBLK(dev_st.st_mode) && !stat(ent->mnt_fsname, &src_st) &&
		    S_ISBLK(src_st.st_mode) && src_st.st_rdev == dev_st.st_rdev) {
			snprintf(mnt_out, mnt_len, "%s", ent->mnt_dir);
			found = true;
			break;
		}
	}
	endmntent(f);
	return found;
}

static int btrfs_resize_mounted(const char *mountpoint, const char *size_arg)
{
	struct statvfs vfs;

	if (!strcmp(size_arg, "-32M")) {
		if (!statvfs(mountpoint, &vfs)) {
			uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;

			if (avail < MIN_SHRINK_FREE_BYTES) {
				complain("%s: insufficient free space to shrink Btrfs by 32 MiB "
					 "(need >= 64 MiB free)", mountpoint);
				return -ENOSPC;
			}
		}
	}
	if (!have_program("btrfs")) {
		complain("btrfs tool not found; install btrfs-progs");
		return -ENOENT;
	}
	{
		char *argv[] = {
			"btrfs", "filesystem", "resize", (char *)size_arg,
			(char *)mountpoint, NULL
		};
		int rc = run_program(argv);

		if (rc) {
			complain("btrfs filesystem resize %s %s failed (exit %d)",
				 size_arg, mountpoint, rc);
			return -EIO;
		}
	}
	sync();
	return 0;
}

static int btrfs_resize_offline(const char *device, const char *size_arg)
{
	char tmpl[PATH_MAX];
	char *mnt;
	int ret;

	if (geteuid() != 0)
		return -EPERM;
	snprintf(tmpl, sizeof(tmpl), "/run/aurora-sep-luks-XXXXXX");
	mnt = mkdtemp(tmpl);
	if (!mnt) {
		snprintf(tmpl, sizeof(tmpl), "/tmp/aurora-sep-luks-XXXXXX");
		mnt = mkdtemp(tmpl);
	}
	if (!mnt)
		return -errno;
	if (mount(device, mnt, "btrfs", 0, NULL)) {
		ret = -errno;
		rmdir(mnt);
		complain("%s: cannot temporarily mount Btrfs to resize: %s",
			 device, strerror(-ret));
		return ret;
	}
	ret = btrfs_resize_mounted(mnt, size_arg);
	if (umount(mnt))
		complain("%s: failed to unmount temporary Btrfs mount %s: %s",
			 device, mnt, strerror(errno));
	rmdir(mnt);
	return ret;
}

/* ------------------------------------------------ system config file updates */

static bool path_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

static void join_path(char *out, size_t out_len, const char *base, const char *rel)
{
	if (!strcmp(base, "/"))
		snprintf(out, out_len, "/%s", rel[0] == '/' ? rel + 1 : rel);
	else
		snprintf(out, out_len, "%s/%s", base, rel[0] == '/' ? rel + 1 : rel);
}

static bool update_crypttab_file(const char *path, const char *name,
				 const char *luks_uuid, enum root_mode mode, bool enable)
{
	char *orig = read_text_file(path);
	size_t cap = (orig ? strlen(orig) : 0) + 512;
	char *out = malloc(cap);
	size_t used = 0;
	char uuid_tok[64];
	bool ok;

	if (!out) {
		free(orig);
		return false;
	}
	snprintf(uuid_tok, sizeof(uuid_tok), "UUID=%s", luks_uuid ? luks_uuid : "");
	out[0] = '\0';

	if (orig) {
		char *p = orig;

		while (*p) {
			char *nl = strchr(p, '\n');
			size_t len = nl ? (size_t)(nl - p) : strlen(p);
			char line[1024];
			bool drop = false;

			if (len < sizeof(line)) {
				memcpy(line, p, len);
				line[len] = '\0';
				/* Trim leading whitespace for matching. */
				char *s = line;

				while (*s == ' ' || *s == '\t')
					s++;
				if (*s && *s != '#') {
					char col1[128] = "", col2[128] = "";

					if (sscanf(s, "%127s %127s", col1, col2) >= 1) {
						if (!strcmp(col1, name))
							drop = true;
						if (luks_uuid && luks_uuid[0] &&
						    !strcmp(col2, uuid_tok))
							drop = true;
					}
				}
			}
			if (!drop) {
				if (used + len + 2 > cap) {
					cap = (used + len + 512) * 2;
					char *tmp = realloc(out, cap);

					if (!tmp) {
						free(out);
						free(orig);
						return false;
					}
					out = tmp;
				}
				memcpy(out + used, p, len);
				used += len;
				out[used++] = '\n';
				out[used] = '\0';
			}
			if (!nl)
				break;
			p = nl + 1;
		}
	}
	if (enable) {
		char entry[256];
		int n;

		if (mode == ROOT_MODE_ANS)
			n = snprintf(entry, sizeof(entry),
				     "%s UUID=%s none luks,noauto,x-aurora-sep-ans\n",
				     name, luks_uuid);
		else
			n = snprintf(entry, sizeof(entry),
				     "%s UUID=%s none luks,discard\n",
				     name, luks_uuid);
		if (n > 0 && used + (size_t)n + 1 > cap) {
			cap = used + (size_t)n + 128;
			char *tmp = realloc(out, cap);

			if (!tmp) {
				free(out);
				free(orig);
				return false;
			}
			out = tmp;
		}
		if (n > 0) {
			memcpy(out + used, entry, (size_t)n);
			used += (size_t)n;
			out[used] = '\0';
		}
	}
	ok = write_text_atomic(path, out, 0644);
	free(out);
	free(orig);
	return ok;
}

static bool update_fstab_root_uuid(const char *path, const char *btrfs_uuid)
{
	char *orig = read_text_file(path);
	size_t cap;
	char *out;
	size_t used = 0;
	bool ok;

	if (!orig)
		return true;	/* no /etc/fstab present */
	cap = strlen(orig) + 256;
	out = malloc(cap);
	if (!out) {
		free(orig);
		return false;
	}
	out[0] = '\0';

	for (char *p = orig; *p;) {
		char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		char line[1024];
		bool rewritten = false;

		if (len < sizeof(line)) {
			memcpy(line, p, len);
			line[len] = '\0';
			char *s = line;

			while (*s == ' ' || *s == '\t')
				s++;
			if (*s && *s != '#') {
				char *tok1_end = s;

				while (*tok1_end && *tok1_end != ' ' && *tok1_end != '\t')
					tok1_end++;
				char *tok2 = tok1_end;

				while (*tok2 == ' ' || *tok2 == '\t')
					tok2++;
				char *tok2_end = tok2;

				while (*tok2_end && *tok2_end != ' ' && *tok2_end != '\t')
					tok2_end++;
				if (tok2_end - tok2 == 1 && *tok2 == '/') {
					char rebuilt[1024];
					int n = snprintf(rebuilt, sizeof(rebuilt),
							 "UUID=%s%s", btrfs_uuid, tok1_end);

					if (n > 0 && (size_t)n < sizeof(rebuilt)) {
						if (used + (size_t)n + 2 > cap) {
							cap = (used + (size_t)n + 256) * 2;
							char *tmp = realloc(out, cap);

							if (!tmp) {
								free(out);
								free(orig);
								return false;
							}
							out = tmp;
						}
						memcpy(out + used, rebuilt, (size_t)n);
						used += (size_t)n;
						out[used++] = '\n';
						out[used] = '\0';
						rewritten = true;
					}
				}
			}
		}
		if (!rewritten) {
			if (used + len + 2 > cap) {
				cap = (used + len + 256) * 2;
				char *tmp = realloc(out, cap);

				if (!tmp) {
					free(out);
					free(orig);
					return false;
				}
				out = tmp;
			}
			memcpy(out + used, p, len);
			used += len;
			out[used++] = '\n';
			out[used] = '\0';
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	ok = write_text_atomic(path, out, 0644);
	free(out);
	free(orig);
	return ok;
}

static bool update_kernel_cmdline_file(const char *path, const char *name,
				       const char *luks_uuid, const char *btrfs_uuid,
				       enum root_mode mode, bool enable)
{
	char *orig = read_text_file(path);
	char out[4096];
	size_t used = 0;
	bool ok;

	if (!orig)
		return true;
	out[0] = '\0';
	for (char *p = orig; *p;) {
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p)
			break;
		char *end = p;

		while (*end && !isspace((unsigned char)*end))
			end++;
		size_t tlen = (size_t)(end - p);
		bool drop = false;

		if (!strncmp(p, "aurora.sep.ans.uuid=", 20) ||
		    !strncmp(p, "aurora.sep.ans.name=", 20) ||
		    !strncmp(p, "root=", 5))
			drop = true;
		if (luks_uuid && luks_uuid[0]) {
			char pat1[128], pat2[128];

			snprintf(pat1, sizeof(pat1), "rd.luks.name=%s=", luks_uuid);
			snprintf(pat2, sizeof(pat2), "rd.luks.uuid=%s", luks_uuid);
			if (!strncmp(p, pat1, strlen(pat1)) ||
			    (tlen == strlen(pat2) && !strncmp(p, pat2, tlen)))
				drop = true;
		}
		if (!drop && used + tlen + 2 < sizeof(out)) {
			if (used)
				out[used++] = ' ';
			memcpy(out + used, p, tlen);
			used += tlen;
			out[used] = '\0';
		}
		p = end;
	}
	if (enable) {
		char add[512];

		if (mode == ROOT_MODE_ANS)
			snprintf(add, sizeof(add),
				 "aurora.sep.ans.uuid=%s aurora.sep.ans.name=%s root=UUID=%s",
				 luks_uuid, name, btrfs_uuid);
		else
			snprintf(add, sizeof(add),
				 "rd.luks.name=%s=%s rd.luks.uuid=%s root=UUID=%s",
				 luks_uuid, name, luks_uuid, btrfs_uuid);
		if (used + strlen(add) + 3 < sizeof(out)) {
			if (used)
				out[used++] = ' ';
			strcpy(out + used, add);
			used += strlen(add);
		}
	} else if (btrfs_uuid && btrfs_uuid[0]) {
		char add[128];

		snprintf(add, sizeof(add), "root=UUID=%s", btrfs_uuid);
		if (used + strlen(add) + 3 < sizeof(out)) {
			if (used)
				out[used++] = ' ';
			strcpy(out + used, add);
			used += strlen(add);
		}
	}
	if (used + 2 < sizeof(out)) {
		out[used++] = '\n';
		out[used] = '\0';
	}
	ok = write_text_atomic(path, out, 0644);
	free(orig);
	return ok;
}

static bool update_grub_dropin(const char *root_dir, const char *name,
			       const char *luks_uuid, const char *btrfs_uuid,
			       enum root_mode mode, bool enable)
{
	char grub_file[PATH_MAX], grub_d[PATH_MAX], dropin[PATH_MAX];

	join_path(grub_file, sizeof(grub_file), root_dir, "etc/default/grub");
	join_path(grub_d, sizeof(grub_d), root_dir, "etc/default/grub.d");
	join_path(dropin, sizeof(dropin), root_dir,
		  "etc/default/grub.d/50-aurora-sep-luks.cfg");

	if (!enable) {
		if (unlink(dropin) && errno != ENOENT)
			return false;
		return true;
	}
	if (!path_exists(grub_d) && !path_exists(grub_file))
		return true;
	if (mkdir_p(grub_d, 0755))
		return false;
	{
		char body[512];

		if (mode == ROOT_MODE_ANS)
			snprintf(body, sizeof(body),
				 "# Managed by aurora-sep-luks\n"
				 "GRUB_CMDLINE_LINUX=\"$GRUB_CMDLINE_LINUX "
				 "aurora.sep.ans.uuid=%s aurora.sep.ans.name=%s "
				 "root=UUID=%s\"\n",
				 luks_uuid, name, btrfs_uuid);
		else
			snprintf(body, sizeof(body),
				 "# Managed by aurora-sep-luks\n"
				 "GRUB_CMDLINE_LINUX=\"$GRUB_CMDLINE_LINUX "
				 "rd.luks.name=%s=%s rd.luks.uuid=%s "
				 "root=UUID=%s\"\n",
				 luks_uuid, name, luks_uuid, btrfs_uuid);
		return write_text_atomic(dropin, body, 0644);
	}
}

static bool update_system_configs(const char *root_dir, const char *name,
				  const char *luks_uuid, const char *btrfs_uuid,
				  enum root_mode mode, bool enable)
{
	char etc_dir[PATH_MAX], path[PATH_MAX];

	join_path(etc_dir, sizeof(etc_dir), root_dir, "etc");
	if (!path_exists(etc_dir))
		return true;

	join_path(path, sizeof(path), root_dir, "etc/crypttab");
	if (!update_crypttab_file(path, name, luks_uuid, mode, enable)) {
		complain("cannot update %s", path);
		return false;
	}
	join_path(path, sizeof(path), root_dir, "etc/crypttab.initramfs");
	if (path_exists(path) &&
	    !update_crypttab_file(path, name, luks_uuid, mode, enable)) {
		complain("cannot update %s", path);
		return false;
	}
	if (btrfs_uuid && btrfs_uuid[0]) {
		join_path(path, sizeof(path), root_dir, "etc/fstab");
		if (!update_fstab_root_uuid(path, btrfs_uuid)) {
			complain("cannot update %s", path);
			return false;
		}
	}
	join_path(path, sizeof(path), root_dir, "etc/kernel/cmdline");
	if (path_exists(path) &&
	    !update_kernel_cmdline_file(path, name, luks_uuid, btrfs_uuid, mode, enable)) {
		complain("cannot update %s", path);
		return false;
	}
	if (!update_grub_dropin(root_dir, name, luks_uuid, btrfs_uuid, mode, enable)) {
		complain("cannot update GRUB drop-in under %s/etc/default/grub.d", root_dir);
		return false;
	}
	return true;
}

static void rebuild_initramfs_and_boot(bool no_initramfs)
{
	if (no_initramfs)
		return;
	if (geteuid() != 0) {
		fprintf(stderr, "Note: non-root; skipping initramfs/bootloader rebuild.\n");
		return;
	}
	if (have_program("dracut")) {
		char *argv[] = { "dracut", "--regenerate-all", "--force", NULL };

		if (run_program(argv))
			complain("dracut --regenerate-all failed; rebuild initramfs manually");
	} else if (have_program("mkinitcpio")) {
		char *argv[] = { "mkinitcpio", "-P", NULL };

		if (run_program(argv))
			complain("mkinitcpio -P failed; rebuild initramfs manually");
	}
	if (have_program("aurora-limine-update")) {
		char *argv[] = { "aurora-limine-update", NULL };

		(void)run_program(argv);
	} else if (have_program("grub2-mkconfig") && path_exists("/boot/grub2/grub.cfg")) {
		char *argv[] = { "grub2-mkconfig", "-o", "/boot/grub2/grub.cfg", NULL };

		(void)run_program(argv);
	} else if (have_program("grub-mkconfig") && path_exists("/boot/grub/grub.cfg")) {
		char *argv[] = { "grub-mkconfig", "-o", "/boot/grub/grub.cfg", NULL };

		(void)run_program(argv);
	}
}

/* ------------------------------------------- cryptsetup reencrypt (SW mode) */

static int run_sw_encrypt(const char *device, const char *key_file,
			  const char *force_uuid, uint32_t pbkdf2_iterations,
			  char uuid_out[static 40])
{
	char *argv[32];
	char iter_buf[32];
	int argc = 0, rc;
	struct crypt_device *cd = NULL;

	if (!have_program("cryptsetup")) {
		complain("cryptsetup not found");
		return -ENOENT;
	}
	argv[argc++] = "cryptsetup";
	argv[argc++] = "reencrypt";
	argv[argc++] = "--encrypt";
	argv[argc++] = "--type";
	argv[argc++] = "luks2";
	argv[argc++] = "--cipher";
	argv[argc++] = "aes-xts-plain64";
	argv[argc++] = "--key-size";
	argv[argc++] = "512";
	argv[argc++] = "--sector-size";
	argv[argc++] = "4096";
	argv[argc++] = "--reduce-device-size";
	argv[argc++] = "32M";
	argv[argc++] = "--batch-mode";
	if (geteuid() != 0)
		argv[argc++] = "--disable-locks";
	if (force_uuid && force_uuid[0]) {
		argv[argc++] = "--uuid";
		argv[argc++] = (char *)force_uuid;
	}
	if (pbkdf2_iterations) {
		snprintf(iter_buf, sizeof(iter_buf), "%u", pbkdf2_iterations);
		argv[argc++] = "--pbkdf";
		argv[argc++] = "pbkdf2";
		argv[argc++] = "--pbkdf-force-iterations";
		argv[argc++] = iter_buf;
	}
	if (key_file) {
		argv[argc++] = "--key-file";
		argv[argc++] = (char *)key_file;
	}
	argv[argc++] = (char *)device;
	argv[argc] = NULL;

	rc = run_program(argv);
	if (rc) {
		complain("%s: cryptsetup reencrypt --encrypt failed (exit %d)", device, rc);
		return -EIO;
	}
	if (crypt_init(&cd, device) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		crypt_free(cd);
		complain("%s: encrypted volume header verification failed", device);
		return -EIO;
	}
	snprintf(uuid_out, 40, "%s", crypt_get_uuid(cd));
	crypt_free(cd);
	return 0;
}

/* ----------------------------------------------------------- staging config */

static bool write_stage_conf(const char *boot_dir, const char *body)
{
	char dir[PATH_MAX], conf[PATH_MAX];

	if ((size_t)snprintf(dir, sizeof(dir), "%s/aurora-sep-luks", boot_dir) >= sizeof(dir) ||
	    (size_t)snprintf(conf, sizeof(conf), "%s/aurora-sep-luks/stage.conf", boot_dir) >= sizeof(conf)) {
		complain("boot directory path too long: %s", boot_dir);
		return false;
	}
	if (mkdir_p(dir, 0700)) {
		complain("cannot create staging directory %s: %s", dir, strerror(errno));
		return false;
	}
	if (!write_text_atomic(conf, body, 0600)) {
		complain("cannot write %s: %s", conf, strerror(errno));
		return false;
	}
	return true;
}

/* --------------------------------------------------------------- enable-root */

static bool confirm_root_action(const char *device, const char *desc)
{
	char answer[8] = "";

	fprintf(stderr, "This will %s on %s. Type YES to go on: ", desc, device);
	return fgets(answer, sizeof(answer), stdin) && !strcmp(answer, "YES\n");
}

int cmd_enable_root(const struct root_options *options)
{
	const char *root_dir = options->root_dir ? options->root_dir : "/";
	const char *boot_dir = options->boot_dir ? options->boot_dir : "/boot";
	const char *name = options->name ? options->name : "root";
	char mnt[PATH_MAX] = "";
	bool is_mounted;
	bool do_stage;
	struct disk disk;
	struct btrfs_info btrfs;
	int fd = -1, ret, status = EXIT_FAILURE;
	bool need_shrink;
	char luks_uuid[40] = "";

	if (options->mode == ROOT_MODE_ANS && !options->experimental && !options->dry_run) {
		complain("enable-root --mode ans needs --experimental: "
			 "only J700 is verified across reboot");
		return EXIT_USAGE;
	}
	is_mounted = find_mountpoint_for_device(options->device, mnt, sizeof(mnt));
	do_stage = options->stage_only || (is_mounted && !options->offline);

	if (options->offline && is_mounted) {
		complain("%s: currently mounted at %s; unmount first or omit --offline to stage",
			 options->device, mnt);
		return EXIT_FAILURE;
	}

	/* Inspect disk & Btrfs superblock (read-only if staging, O_EXCL if offline). */
	if (do_stage) {
		fd = open(options->device, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || disk_get(fd, &disk)) {
			complain("%s: %s", options->device, strerror(errno));
			goto out;
		}
	} else {
		fd = claim_disk(options->device, O_RDWR, &disk);
		if (fd < 0)
			goto out;
	}
	if (!check_partition(options->device, fd, &disk) ||
	    !check_apfs(options->device, fd))
		goto out;
	if (disk.bytes < MIN_ROOT_BYTES || (disk.bytes % APPLE_SEP_ANS_SECTOR_SIZE)) {
		complain("%s: root partition must be >= 64 MiB and 4096-byte aligned",
			 options->device);
		goto out;
	}
	if (options->mode == ROOT_MODE_ANS &&
	    (!check_disk(options->device, &disk) || check_driver()))
		goto out;
	ret = read_btrfs_super(fd, &btrfs);
	if (ret) {
		complain("%s: no valid Btrfs superblock found at offset 64 KiB",
			 options->device);
		goto out;
	}
	need_shrink = btrfs.total_bytes > disk.bytes - REDUCE_BYTES;

	if (options->dry_run) {
		printf("plan:      enable-root (%s)\n",
		       options->mode == ROOT_MODE_ANS ? "FileVault SEP ANS" : "SW LUKS2");
		printf("device:    %s (%" PRIu64 " bytes)\n", options->device, disk.bytes);
		printf("btrfs:     UUID %s (%" PRIu64 " bytes, shrink -32M: %s)\n",
		       btrfs.uuid, btrfs.total_bytes, need_shrink ? "yes" : "already shrunk");
		printf("execution: %s\n", do_stage ? "live-staged (initramfs stage-exec on reboot)"
						   : "offline in-place");
		printf("mapping:   /dev/mapper/%s\n", name);
		printf("configs:   %s/etc/{crypttab,fstab,default/grub.d,kernel/cmdline}\n",
		       root_dir);
		status = EXIT_SUCCESS;
		goto out;
	}
	if (!options->yes &&
	    !confirm_root_action(options->device,
				 options->mode == ROOT_MODE_ANS
				 ? "encrypt Btrfs root to FileVault SEP ANS"
				 : "encrypt Btrfs root to Software LUKS2")) {
		complain("nothing changed");
		goto out;
	}

	if (do_stage) {
		char stage_dir[PATH_MAX], prep_hdr[PATH_MAX] = "";
		char conf[2 * PATH_MAX + 512];

		close(fd);
		fd = -1;

		if (need_shrink) {
			if (is_mounted) {
				if (btrfs_resize_mounted(mnt, "-32M"))
					goto out;
			} else {
				ret = btrfs_resize_offline(options->device, "-32M");
				if (ret) {
					complain("%s: shrink Btrfs by 32 MiB first "
						 "(btrfs filesystem resize -32M)",
						 options->device);
					goto out;
				}
			}
			/* Re-verify Btrfs superblock after shrink. */
			fd = open(options->device, O_RDONLY | O_CLOEXEC);
			if (fd < 0 || read_btrfs_super(fd, &btrfs) ||
			    btrfs.total_bytes > disk.bytes - REDUCE_BYTES) {
				complain("%s: Btrfs size still exceeds disk - 32 MiB after shrink",
					 options->device);
				goto out;
			}
			close(fd);
			fd = -1;
		}
		if ((size_t)snprintf(stage_dir, sizeof(stage_dir), "%s/aurora-sep-luks",
				     boot_dir) >= sizeof(stage_dir)) {
			complain("boot directory path too long: %s", boot_dir);
			goto out;
		}
		if (mkdir_p(stage_dir, 0700)) {
			complain("cannot create %s: %s", stage_dir, strerror(errno));
			goto out;
		}
		if (options->mode == ROOT_MODE_ANS) {
			if ((size_t)snprintf(prep_hdr, sizeof(prep_hdr),
					     "%s/aurora-sep-luks/stage-target.hdr",
					     boot_dir) >= sizeof(prep_hdr)) {
				complain("boot directory path too long: %s", boot_dir);
				goto out;
			}
			ret = migrate_prepare_ans_header(options->device, HEADER_BYTES, NULL,
							 options->pbkdf2_iterations,
							 options->key_file, prep_hdr,
							 luks_uuid);
			if (ret) {
				status = ret;
				goto out;
			}
		} else {
			if (!generate_uuid_v4(luks_uuid)) {
				complain("no random numbers: %s", strerror(errno));
				goto out;
			}
		}
		snprintf(conf, sizeof(conf),
			 "action=enable-root\n"
			 "mode=%s\n"
			 "device=%s\n"
			 "name=%s\n"
			 "btrfs_uuid=%s\n"
			 "luks_uuid=%s\n"
			 "prepared_header=%s\n"
			 "pbkdf2_iterations=%u\n"
			 "experimental=%d\n",
			 options->mode == ROOT_MODE_ANS ? "ans" : "sw",
			 options->device, name, btrfs.uuid, luks_uuid, prep_hdr,
			 options->pbkdf2_iterations, options->experimental ? 1 : 0);
		if (!write_stage_conf(boot_dir, conf))
			goto out;
		if (!update_system_configs(root_dir, name, luks_uuid, btrfs.uuid,
					   options->mode, true))
			goto out;
		rebuild_initramfs_and_boot(options->no_initramfs);
		printf("%s: staged %s root encryption (LUKS UUID %s, Btrfs UUID %s)\n",
		       options->device,
		       options->mode == ROOT_MODE_ANS ? "FileVault SEP ANS" : "SW LUKS2",
		       luks_uuid, btrfs.uuid);
		printf("Reboot to complete encryption automatically in initramfs.\n");
		status = EXIT_SUCCESS;
		goto out;
	}

	/* Offline execution path. */
	close(fd);
	fd = -1;
	if (need_shrink) {
		ret = btrfs_resize_offline(options->device, "-32M");
		if (ret) {
			if (ret == -EPERM)
				complain("%s: Btrfs not yet shrunk by 32 MiB and non-root "
					 "cannot mount to shrink; run `btrfs filesystem resize -32M` first",
					 options->device);
			goto out;
		}
		fd = open(options->device, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || read_btrfs_super(fd, &btrfs) ||
		    btrfs.total_bytes > disk.bytes - REDUCE_BYTES) {
			complain("%s: Btrfs size still exceeds disk - 32 MiB after shrink",
				 options->device);
			goto out;
		}
		close(fd);
		fd = -1;
	}

	if (options->mode == ROOT_MODE_ANS) {
		ret = migrate_plain_to_ans(options->device, options->key_file,
					   options->prepared_header,
					   options->pbkdf2_iterations,
					   options->experimental, true, luks_uuid);
		if (ret) {
			status = ret;
			goto out;
		}
	} else {
		ret = run_sw_encrypt(options->device, options->key_file, NULL,
				     options->pbkdf2_iterations, luks_uuid);
		if (ret)
			goto out;
	}

	if (!update_system_configs(root_dir, name, luks_uuid, btrfs.uuid,
				   options->mode, true))
		goto out;
	rebuild_initramfs_and_boot(options->no_initramfs);
	printf("%s: root encryption enabled (%s, LUKS UUID %s, Btrfs UUID %s)\n",
	       options->device,
	       options->mode == ROOT_MODE_ANS ? "FileVault SEP ANS" : "SW LUKS2",
	       luks_uuid, btrfs.uuid);
	status = EXIT_SUCCESS;
out:
	if (fd >= 0)
		close(fd);
	return status;
}

/* -------------------------------------------------------------- disable-root */

int cmd_disable_root(const struct root_options *options)
{
	const char *root_dir = options->root_dir ? options->root_dir : "/";
	const char *boot_dir = options->boot_dir ? options->boot_dir : "/boot";
	const char *name = options->name ? options->name : "root";
	char hdr_path[PATH_MAX];
	struct crypt_device *cd = NULL;
	struct volume ans_vol;
	struct sw_volume sw_vol;
	struct apple_sep_ans_key *ans_key = crypt_safe_alloc(sizeof(*ans_key));
	struct disk disk;
	struct btrfs_info btrfs = {};
	bool is_ans = false;
	bool is_busy = false;
	bool do_stage;
	char luks_uuid[40] = "";
	int fd = -1, ret, status = EXIT_FAILURE;

	if (!ans_key)
		goto out;

	/* Probe whether device is currently claimed/in-use. */
	fd = open(options->device, O_RDWR | O_EXCL | O_CLOEXEC);
	if (fd < 0) {
		if (errno == EBUSY && !options->offline) {
			is_busy = true;
			fd = open(options->device, O_RDONLY | O_CLOEXEC);
		} else {
			complain("%s: %s", options->device,
				 errno == EBUSY ? "in use (omit --offline to stage for reboot)"
						: strerror(errno));
			goto out;
		}
	}
	if (fd < 0 || disk_get(fd, &disk)) {
		complain("%s: %s", options->device, strerror(errno));
		goto out;
	}
	if (!check_partition(options->device, fd, &disk) ||
	    !check_apfs(options->device, fd))
		goto out;
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", options->device);
		goto out;
	}
	ret = header_read(cd, &ans_vol, ans_key);
	if (ret == -EINPROGRESS) {
		complain("%s: migration/reencrypt already in progress; run migrate --resume",
			 options->device);
		goto out;
	}
	if (!ret) {
		is_ans = true;
	} else {
		ret = header_read_sw(cd, &sw_vol);
		if (ret == -EINPROGRESS) {
			complain("%s: migration/reencrypt already in progress; run migrate --resume",
				 options->device);
			goto out;
		}
		if (ret) {
			complain("%s: unsupported LUKS2 volume (%s)",
				 options->device, strerror(-ret));
			goto out;
		}
	}
	snprintf(luks_uuid, sizeof(luks_uuid), "%s", crypt_get_uuid(cd));
	crypt_free(cd);
	cd = NULL;

	if (options->header_file)
		snprintf(hdr_path, sizeof(hdr_path), "%s", options->header_file);
	else
		snprintf(hdr_path, sizeof(hdr_path), "%s/aurora-sep-luks/decrypt-%s.hdr",
			 boot_dir, luks_uuid);

	do_stage = options->stage_only || (is_busy && !options->offline);

	if (options->dry_run) {
		printf("plan:      disable-root (%s -> plaintext Btrfs)\n",
		       is_ans ? "FileVault SEP ANS" : "SW LUKS2");
		printf("device:    %s (LUKS UUID %s)\n", options->device, luks_uuid);
		printf("header:    persistent detached recovery header at %s\n", hdr_path);
		printf("execution: %s\n", do_stage ? "live-staged (initramfs stage-exec on reboot)"
						   : "offline in-place");
		printf("configs:   remove %s entries under %s/etc/\n", name, root_dir);
		status = EXIT_SUCCESS;
		goto out;
	}
	if (!options->yes &&
	    !confirm_root_action(options->device,
				 "decrypt root volume back to plaintext Btrfs")) {
		complain("nothing changed");
		goto out;
	}

	if (do_stage) {
		char conf[2 * PATH_MAX + 512];

		close(fd);
		fd = -1;
		if ((size_t)snprintf(conf, sizeof(conf),
				     "action=disable-root\n"
				     "mode=%s\n"
				     "device=%s\n"
				     "name=%s\n"
				     "luks_uuid=%s\n"
				     "header_file=%s\n",
				     is_ans ? "ans" : "sw", options->device, name,
				     luks_uuid, hdr_path) >= sizeof(conf)) {
			complain("staging config too long");
			goto out;
		}
		if (!write_stage_conf(boot_dir, conf))
			goto out;
		rebuild_initramfs_and_boot(options->no_initramfs);
		printf("%s: staged root decryption (LUKS UUID %s)\n",
		       options->device, luks_uuid);
		printf("Reboot to complete decryption automatically in initramfs.\n");
		status = EXIT_SUCCESS;
		goto out;
	}

	/* Ensure parent directory for detached recovery header exists. */
	{
		char dir_copy[PATH_MAX];
		char *slash;

		snprintf(dir_copy, sizeof(dir_copy), "%s", hdr_path);
		slash = strrchr(dir_copy, '/');
		if (slash && slash != dir_copy) {
			*slash = '\0';
			if (mkdir_p(dir_copy, 0700)) {
				complain("cannot create %s: %s", dir_copy, strerror(errno));
				goto out;
			}
		}
	}

	close(fd);
	fd = -1;

	if (is_ans) {
		ret = migrate_ans_to_plain(options->device, options->key_file, hdr_path, true);
		if (ret) {
			status = ret;
			goto out;
		}
	} else {
		ret = migrate_sw_to_plain(options->device, options->key_file, hdr_path, true);
		if (ret) {
			status = ret;
			goto out;
		}
	}

	/* Verify restored Btrfs superblock and expand to full partition if root. */
	fd = open(options->device, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ret = read_btrfs_super(fd, &btrfs);
		close(fd);
		fd = -1;
		if (!ret) {
			if (geteuid() == 0) {
				if (btrfs_resize_offline(options->device, "max"))
					complain("%s: decrypted cleanly, but Btrfs expand failed; "
						 "run `btrfs filesystem resize max /` after boot",
						 options->device);
			}
		} else {
			fprintf(stderr, "Note: decrypted volume is not Btrfs; skipping resize.\n");
		}
	}

	if (!update_system_configs(root_dir, name, luks_uuid, btrfs.uuid,
				   is_ans ? ROOT_MODE_ANS : ROOT_MODE_SW, false))
		goto out;
	rebuild_initramfs_and_boot(options->no_initramfs);
	printf("%s: root decryption complete (former LUKS UUID %s%s%s)\n",
	       options->device, luks_uuid,
	       btrfs.uuid[0] ? ", Btrfs UUID " : "", btrfs.uuid);
	status = EXIT_SUCCESS;
out:
	crypt_free(cd);
	crypt_safe_free(ans_key);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ---------------------------------------------------------------- stage-exec */

static bool parse_kv(const char *text, const char *key, char *out, size_t out_len)
{
	size_t klen = strlen(key);
	const char *p = text;

	out[0] = '\0';
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);

		if (len > klen && !strncmp(p, key, klen) && p[klen] == '=') {
			size_t vlen = len - klen - 1;

			if (vlen >= out_len)
				vlen = out_len - 1;
			memcpy(out, p + klen + 1, vlen);
			out[vlen] = '\0';
			return true;
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

int cmd_stage_exec(const struct stage_options *options)
{
	const char *boot_dir = options->boot_dir ? options->boot_dir : "/boot";
	char conf_path[PATH_MAX];
	char *text;
	char action[64], mode[32], device[PATH_MAX], name[128];
	char btrfs_uuid[40], luks_uuid[40], prep_hdr[PATH_MAX], hdr_file[PATH_MAX];
	char iter_str[32], exp_str[16];
	uint32_t pbkdf2_iter = 0;
	int status = EXIT_FAILURE;

	snprintf(conf_path, sizeof(conf_path), "%s/aurora-sep-luks/stage.conf", boot_dir);
	text = read_text_file(conf_path);
	if (!text)
		return EXIT_SUCCESS;	/* no staged task */

	parse_kv(text, "action", action, sizeof(action));
	parse_kv(text, "mode", mode, sizeof(mode));
	parse_kv(text, "device", device, sizeof(device));
	parse_kv(text, "name", name, sizeof(name));
	parse_kv(text, "btrfs_uuid", btrfs_uuid, sizeof(btrfs_uuid));
	parse_kv(text, "luks_uuid", luks_uuid, sizeof(luks_uuid));
	parse_kv(text, "prepared_header", prep_hdr, sizeof(prep_hdr));
	parse_kv(text, "header_file", hdr_file, sizeof(hdr_file));
	parse_kv(text, "pbkdf2_iterations", iter_str, sizeof(iter_str));
	parse_kv(text, "experimental", exp_str, sizeof(exp_str));
	free(text);

	if (!action[0] || !device[0]) {
		complain("%s: malformed stage.conf", conf_path);
		return EXIT_FAILURE;
	}
	if (iter_str[0])
		(void)parse_iterations(iter_str, &pbkdf2_iter);

	/* Check if a prior boot was interrupted mid-operation and auto-resume! */
	if (migrate_has_pending_journal(device, hdr_file[0] ? hdr_file : NULL)) {
		struct migrate_options mopt = {
			.action = MIGRATE_ACTION_RESUME,
			.device = device,
			.key_file = options->key_file,
			.header_file = hdr_file[0] ? hdr_file : NULL,
			.yes = true,
		};

		fprintf(stderr, "aurora-sep-luks: resuming interrupted %s on %s\n",
			action, device);
		status = cmd_migrate(&mopt);
		if (status == EXIT_SUCCESS && !strcmp(action, "disable-root")) {
			struct btrfs_info bi = {};
			int bfd = open(device, O_RDONLY | O_CLOEXEC);

			if (bfd >= 0) {
				if (!read_btrfs_super(bfd, &bi) && geteuid() == 0)
					(void)btrfs_resize_offline(device, "max");
				close(bfd);
			}
			if (options->root_dir)
				(void)update_system_configs(options->root_dir,
							    name[0] ? name : "root",
							    luks_uuid, bi.uuid,
							    !strcmp(mode, "ans") ? ROOT_MODE_ANS
										 : ROOT_MODE_SW,
							    false);
		}
		goto finish;
	}

	if (!strcmp(action, "enable-root")) {
		if (!strcmp(mode, "sw")) {
			char got_uuid[40];

			if (run_sw_encrypt(device, options->key_file,
					   luks_uuid[0] ? luks_uuid : NULL,
					   pbkdf2_iter, got_uuid))
				goto out;
			if (options->root_dir)
				(void)update_system_configs(options->root_dir,
							    name[0] ? name : "root",
							    got_uuid, btrfs_uuid,
							    ROOT_MODE_SW, true);
			status = EXIT_SUCCESS;
		} else {
			char got_uuid[40];

			status = migrate_plain_to_ans(device, options->key_file,
						      prep_hdr[0] ? prep_hdr : NULL,
						      pbkdf2_iter,
						      !strcmp(exp_str, "1"), true, got_uuid);
			if (!status && options->root_dir)
				(void)update_system_configs(options->root_dir,
							    name[0] ? name : "root",
							    got_uuid, btrfs_uuid,
							    ROOT_MODE_ANS, true);
		}
	} else if (!strcmp(action, "disable-root")) {
		struct root_options ropt = {
			.device = device,
			.name = name[0] ? name : "root",
			.key_file = options->key_file,
			.header_file = hdr_file[0] ? hdr_file : NULL,
			.root_dir = options->root_dir ? options->root_dir : "/nonexistent",
			.boot_dir = boot_dir,
			.offline = true,
			.no_initramfs = true,
			.yes = true,
		};

		status = cmd_disable_root(&ropt);
		/* In real initramfs (root_dir unset & root user), clean configs inside decrypted root. */
		if (!status && !options->root_dir && geteuid() == 0) {
			char tmpl[PATH_MAX] = "/run/aurora-sep-luks-cfg-XXXXXX";
			char *mnt = mkdtemp(tmpl);

			if (mnt && !mount(device, mnt, "btrfs", 0, NULL)) {
				struct btrfs_info bi = {};
				int bfd = open(device, O_RDONLY | O_CLOEXEC);

				if (bfd >= 0) {
					(void)read_btrfs_super(bfd, &bi);
					close(bfd);
				}
				(void)update_system_configs(mnt, ropt.name, luks_uuid, bi.uuid,
							    !strcmp(mode, "ans") ? ROOT_MODE_ANS
										 : ROOT_MODE_SW,
							    false);
				sync();
				(void)umount(mnt);
			}
			if (mnt)
				rmdir(mnt);
		}
	} else if (!strcmp(action, "migrate-to-ans") || !strcmp(action, "migrate-to-sw")) {
		struct migrate_options mopt = {
			.action = !strcmp(action, "migrate-to-ans")
				  ? MIGRATE_ACTION_TO_ANS : MIGRATE_ACTION_TO_SW,
			.device = device,
			.key_file = options->key_file,
			.prepared_header = prep_hdr[0] ? prep_hdr : NULL,
			.experimental = !strcmp(exp_str, "1"),
			.yes = true,
			.pbkdf2_iterations = pbkdf2_iter,
		};

		status = cmd_migrate(&mopt);
		if (!status && options->root_dir && luks_uuid[0])
			(void)update_system_configs(options->root_dir,
						    name[0] ? name : "root",
						    luks_uuid, btrfs_uuid,
						    mopt.action == MIGRATE_ACTION_TO_ANS
						    ? ROOT_MODE_ANS : ROOT_MODE_SW, true);
	} else {
		complain("%s: unknown staged action '%s'", conf_path, action);
	}

finish:
	if (status == EXIT_SUCCESS) {
		if (prep_hdr[0])
			(void)shred_and_unlink(prep_hdr);
		(void)unlink(conf_path);
	}
out:
	return status;
}
