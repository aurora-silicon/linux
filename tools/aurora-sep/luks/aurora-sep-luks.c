// SPDX-License-Identifier: GPL-2.0-only
/*
 * aurora-sep-luks - LUKS2 volumes that the Mac's storage controller encrypts
 * with a key that never leaves the Secure Enclave
 *
 * Copyright 2026 Dj
 *
 * The header is LUKS2 and its keyslots work as always: cryptsetup and
 * systemd-cryptenroll add, change and remove passphrases, recovery keys and
 * tokens. What the keyslots protect is a random secret, not the key of the
 * data. The enclave opens the volume's key for that secret, and the kernel
 * takes it from there. This program sees the secret, never a key.
 */

#include <blkid.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "header.h"
#include "kernel.h"
#include "migrate.h"
#include "policy.h"
#include "record.h"
#include "root.h"

/* How long to wait for the enclave after boot. */
#define WAIT_STEPS	120
#define WAIT_STEP_MS	500

static const char usage_text[] =
"usage: aurora-sep-luks COMMAND\n"
"\n"
"  format DEVICE            make a volume; destroys what the partition DEVICE holds\n"
"      --experimental       acknowledge experimental status (verified on MacBook Neo)\n"
"      --key-file FILE      take the passphrase from FILE, or - for stdin\n"
"      --wipe               overwrite another file system or volume\n"
"      --yes                do not ask for confirmation\n"
"      --pbkdf2-iterations N  use PBKDF2 instead of Argon2id\n"
"  open DEVICE NAME         map a volume to /dev/mapper/NAME (ANS or SW LUKS2)\n"
"      --key-file FILE      as above; without it SEP policy & tokens are tried first\n"
"      --pin-file FILE      SEP policy PIN file (or - for stdin) for PIN-gated tokens\n"
"      --no-fallback        fail closed if SEP verified-boot policy unlock fails\n"
"      --no-prompt          never prompt on /dev/tty (for Plymouth/scripted unlock)\n"
"      --readonly           map it read-only\n"
"      --allow-discards     pass TRIM on; shows which blocks are unused\n"
"      --test               only check that it opens; needs no NAME\n"
"  close NAME               remove a mapping and the key the kernel holds\n"
"  status [NAME | DEVICE]   describe the driver, a mapping or a volume\n"
"\n"
"  enroll DEVICE            seal a LUKS2 keyslot to native SEP measured-boot policy\n"
"      --banks LIST         SEP banks: stage1,stage2,uboot,dtb,kernel,initramfs,cmdline,\n"
"                           secboot,uki,local-policy,os-uuid,csr,default,boot,all\n"
"      --pcrs LIST          safe non-quote TPM2 PCR aliases (0,2,4,7,9,12; + or , separated)\n"
"      --require-enforcing  require an enforcing Stage 1 -> Stage 2 verified-boot chain\n"
"      --pin                require a SEP policy PIN on unlock (prompts interactively)\n"
"      --pin-file FILE      read SEP policy PIN from FILE, or - for stdin\n"
"      --key-file FILE      existing LUKS2 passphrase file to authorize enrollment\n"
"      --recovery-key       also generate and enroll a 256-bit recovery key\n"
"      --pbkdf2-iterations N  PBKDF2 iterations for --recovery-key\n"
"      --predict-{kernel,initramfs,dtb,uki} PATH|sha384:HEX\n"
"      --predict-cmdline STR|sha384:HEX\n"
"                           pre-seal against a future boot component before reboot\n"
"  reseal DEVICE            inherit banks, enforcement and PIN from the latest policy\n"
"      --drop-pin           explicitly create the new policy without a PIN\n"
"      --prune-stale        remove older SEP tokens that do not match the live boot\n"
"      (accepts all enroll options, including --predict-* for kernel upgrades)\n"
"  unenroll DEVICE          remove SEP policy token(s) and their bound keyslot(s)\n"
"      --token ID           remove a single SEP policy or recovery token\n"
"      --all                remove all SEP verified-boot policy tokens\n"
"  recovery-key DEVICE      generate and enroll a 256-bit fallback recovery key\n"
"      --key-file FILE      existing LUKS2 passphrase file\n"
"      --pbkdf2-iterations N  use PBKDF2 instead of Argon2id\n"
"  policy-status [DEVICE]   show native SEP measured-boot state and volume policy tokens\n"
"  lock-unseal              latch SEP policy unseal off until reboot (one-way)\n"
"\n"
"  migrate --to-ans|--to-sw|--resume DEVICE\n"
"                           crash-safe in-place migration between Software LUKS2 and SEP ANS\n"
"      --experimental       required for --to-ans\n"
"      --key-file FILE      passphrase file, or - for stdin\n"
"      --header-file FILE   detached header file for ANS -> plaintext --resume\n"
"      --prepared-header F  pre-minted ANS header (for initramfs execution)\n"
"      --dry-run            verify preconditions and print plan without writing\n"
"      --yes                do not ask for confirmation\n"
"      --pbkdf2-iterations N  use PBKDF2 instead of Argon2id for new header\n"
"\n"
"  enable-root DEVICE       encrypt a Btrfs root partition (shrinks -32M, updates boot config)\n"
"      --mode ans|sw        encryption mode (default: ans)\n"
"      --name NAME          dm-crypt/ANS mapping name (default: root)\n"
"      --root-dir DIR       target root directory for /etc updates (default: /)\n"
"      --boot-dir DIR       persistent /boot directory for initramfs staging (default: /boot)\n"
"      --offline            execute immediately on an unmounted partition\n"
"      --stage              stage for initramfs execution on next boot\n"
"      --no-initramfs       skip rebuilding initramfs and bootloader config\n"
"      --prepared-header F  pre-minted ANS header (for initramfs execution)\n"
"      --experimental       required for --mode ans\n"
"      --key-file FILE      passphrase file, or - for stdin\n"
"      --dry-run            verify preconditions and print plan without writing\n"
"      --yes                do not ask for confirmation\n"
"      --pbkdf2-iterations N  use PBKDF2 instead of Argon2id\n"
"\n"
"  disable-root DEVICE      decrypt a LUKS2 (ANS or SW) root back to plaintext Btrfs\n"
"      --name NAME          mapping name to remove from /etc/crypttab (default: root)\n"
"      --header-file FILE   persistent detached header path for crash recovery\n"
"      --root-dir DIR       target root directory for /etc updates (default: /)\n"
"      --boot-dir DIR       persistent /boot directory (default: /boot)\n"
"      --offline            execute immediately on an unmounted partition\n"
"      --stage              stage for initramfs execution on next boot\n"
"      --no-initramfs       skip rebuilding initramfs and bootloader config\n"
"      --key-file FILE      passphrase file, or - for stdin\n"
"      --dry-run            verify preconditions and print plan without writing\n"
"      --yes                do not ask for confirmation\n"
"\n"
"  stage-exec               execute staged root encryption/decryption/migration (initramfs)\n"
"      --boot-dir DIR       boot directory containing aurora-sep-luks/stage.conf\n"
"      --root-dir DIR       optional root directory for /etc updates\n"
"      --key-file FILE      passphrase file, or - for stdin\n"
"      --no-initramfs       skip initramfs rebuild\n"
"\n"
"  probe create FILE        have the enclave make a key; its secret goes to FILE\n"
"  probe check FILE         have it open the key again\n"
"  probe refuse FILE        show it one wrong secret, which it must refuse\n"
"  probe altered FILE PART  show it one record changed in PART: kek-middle,\n"
"                           kek-end, vek-middle or vek-end\n"
"\n"
"Before any probe, read \"Trying the enclave\" in README.md: FileVault off,\n"
"backups made, and stop at the first FAIL.\n"
"\n"
"Change passphrases, recovery keys and tokens with cryptsetup and\n"
"systemd-cryptenroll. Exit status: 0 success, 1 failure, 2 usage, 3 no\n"
"passphrase or token opens the volume, 4 the enclave refused.\n";

[[gnu::format(printf, 1, 2)]]
void complain(const char *format, ...)
{
	va_list args;

	fputs("aurora-sep-luks: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
}

int usage(void)
{
	fputs(usage_text, stderr);
	return EXIT_USAGE;
}

/* --------------------------------------------------------------- the enclave */

const char *why(int error)
{
	switch (error) {
	case -EBADMSG:
		return "the secret is not this record's, or the record is damaged";
	case -EKEYREJECTED:
		return "the Secure Enclave refused; made on another Mac, or before a restore?";
	case -EPROTONOSUPPORT:
		return "it was made by a newer version";
	case -EAGAIN:
		return "the Secure Enclave is still starting";
	case -ENODEV:
	case -ENOENT:
		return "no Secure Enclave; needs the apple-sep and apple-sep-ans modules";
	case -EROFS:
		return "the Secure Enclave's storage is read-only now, as in the initramfs";
	case -EPERM:
		return "not allowed; needs root";
	case -ENOSPC:
		return "the Secure Enclave's storage, which macOS shares, is nearly full";
	case -ECANCELED:
		return "xart_guard, not the Secure Enclave, refused a storage write";
	case -ENOTTY:
		return "the kernel's apple-sep-ans is too old";
	default:
		return strerror(-error);
	}
}

/* The same for CREATE, where there is no record yet that could be wrong. */
const char *why_no_key(int error)
{
	switch (error) {
	case -EKEYREJECTED:
		return "the Secure Enclave refused; see the kernel log";
	case -EPERM:
		return "not allowed; needs root, and xart_guard must not block writes";
	case -ECANCELED:
		return "xart_guard, not the Secure Enclave, refused; do not try again (README.md)";
	default:
		return why(error);
	}
}

int exit_for(int error)
{
	return error == -EBADMSG || error == -EKEYREJECTED ? EXIT_ENCLAVE : EXIT_FAILURE;
}

int check_driver(void)
{
	struct apple_sep_ans_info info;
	int ret = ans_info(&info);

	if (!ret && (info.version < APPLE_SEP_ANS_VERSION ||
		     info.secret_size != APPLE_SEP_ANS_SECRET_SIZE))
		ret = -EPROTONOSUPPORT;
	if (ret)
		complain("cannot use the Secure Enclave: %s", why(ret));
	return ret;
}

/* One request, repeated while the enclave is starting. */
int ask_enclave(enum enclave_request request, void *arg)
{
	int ret = -EAGAIN;

	for (int i = 0; i < WAIT_STEPS && ret == -EAGAIN; i++) {
		if (i == 1)
			fputs("Waiting for the Secure Enclave...\n", stderr);
		if (i)
			nanosleep(&(struct timespec){
				.tv_nsec = WAIT_STEP_MS * 1000000L }, NULL);
		ret = request == ENCLAVE_CREATE ? ans_create(arg) :
		      request == ENCLAVE_VERIFY ? ans_verify(arg) : ans_load(arg);
	}
	return ret;
}

bool new_secret(struct apple_sep_ans_key *key)
{
	memset(key, 0, sizeof(*key));
	if (getrandom(key->secret, sizeof(key->secret), 0) == sizeof(key->secret))
		return true;
	complain("no random numbers: %s", strerror(errno));
	return false;
}

/*
 * Have the enclave make a key for the secret in @key. It keeps something for
 * each one that nothing can remove yet, so whatever else may fail goes first.
 */
int new_record(struct apple_sep_ans_key *key)
{
	uint8_t *secret = crypt_safe_alloc(sizeof(key->secret));
	int ret = -ENOMEM;

	if (!secret)
		return ret;
	memcpy(secret, key->secret, sizeof(key->secret));
	memset(key->record, 0, sizeof(key->record));
	key->record_len = 0;
	ret = ask_enclave(ENCLAVE_CREATE, key);
	/* The kernel hands the record back without the secret. */
	memcpy(key->secret, secret, sizeof(key->secret));
	crypt_safe_free(secret);
	return !ret && !record_mac_good(key) ? -EIO : ret;
}

/* --------------------------------------------------------------- passphrases */

static struct termios terminal_before;
static int terminal;

/* Nothing was changed yet when a question is asked, but the echo is off. */
static void interrupted(int number)
{
	tcsetattr(terminal, TCSAFLUSH, &terminal_before);
	_exit(128 + number);
}

bool prompt_passphrase(const char *question, size_t max, struct passphrase *out)
{
	const struct sigaction catch = { .sa_handler = interrupted };
	struct sigaction before[2];
	struct termios old, quiet;
	bool good = false;
	size_t len = 0;
	char c = 0;
	int tty = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOCTTY);
	int flags, prompt_fd;

	*out = (struct passphrase){};
	/* PID 1 of an initramfs and its children have no controlling terminal. */
	if (tty < 0 && isatty(STDIN_FILENO))
		tty = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 0);
	if (tty < 0 || tcgetattr(tty, &old)) {
		complain("no terminal to ask on; use --key-file");
		goto out;
	}
	flags = fcntl(tty, F_GETFL);
	prompt_fd = (flags >= 0 && (flags & O_ACCMODE) == O_RDONLY) ? STDERR_FILENO : tty;
	out->bytes = crypt_safe_alloc(max + 1);
	if (!out->bytes)
		goto out;
	terminal = tty;
	terminal_before = old;
	sigaction(SIGINT, &catch, &before[0]);
	sigaction(SIGTERM, &catch, &before[1]);
	quiet = old;
	quiet.c_lflag &= ~ECHO;
	if (!tcsetattr(tty, TCSAFLUSH, &quiet)) {
		dprintf(prompt_fd, "%s", question);
		while (len <= max && read(tty, &c, 1) == 1 && c != '\n')
			out->bytes[len++] = c;
		good = c == '\n' && len;
		if (len > max)
			dprintf(prompt_fd, "\nToo long; at most %zu bytes.", max);
		c = 0;
		tcsetattr(tty, TCSAFLUSH, &old);
		dprintf(prompt_fd, "\n");
	}
	sigaction(SIGINT, &before[0], NULL);
	sigaction(SIGTERM, &before[1], NULL);
	if (good) {
		out->len = len;
	} else {
		crypt_safe_free(out->bytes);
		*out = (struct passphrase){};
	}
out:
	if (tty >= 0)
		close(tty);
	return good;
}

bool read_key_file(struct crypt_device *cd, const char *path, struct passphrase *out)
{
	if (!strcmp(path, "-"))
		path = "/dev/stdin";
	if (crypt_keyfile_device_read(cd, path, &out->bytes, &out->len, 0, 0, 0) || !out->len) {
		complain("cannot read a passphrase from %s", path);
		return false;
	}
	return true;
}

bool new_passphrase(struct crypt_device *cd, const char *key_file,
		    struct passphrase *out)
{
	struct passphrase again = {};
	bool same;

	if (key_file)
		return read_key_file(cd, key_file, out);
	if (!prompt_passphrase("New passphrase: ", PASSPHRASE_MAX, out))
		return false;
	same = prompt_passphrase("Again: ", PASSPHRASE_MAX, &again) && again.len == out->len &&
	       !memcmp(again.bytes, out->bytes, out->len);
	crypt_safe_free(again.bytes);
	if (!same)
		complain("the passphrases differ");
	return same;
}

/* Have a keyslot give up a key of arbitrary length. Takes over @context. */
static int volume_key_from(struct crypt_device *cd, struct crypt_keyslot_context *context,
			   uint8_t *vk, size_t *vk_len)
{
	int ret = crypt_volume_key_get_by_keyslot_context(cd, CRYPT_ANY_SLOT, (char *)vk,
							  vk_len, context);

	crypt_keyslot_context_free(context);
	return ret < 0 ? ret : 0;
}

/* Have a keyslot give up the secret. Takes over @context. */
static int secret_from(struct crypt_device *cd, struct crypt_keyslot_context *context,
		       uint8_t *secret)
{
	size_t len = APPLE_SEP_ANS_SECRET_SIZE;
	int ret = volume_key_from(cd, context, secret, &len);

	if (!ret && len != APPLE_SEP_ANS_SECRET_SIZE)
		ret = -EBADMSG;
	return ret;
}

int secret_from_passphrase(struct crypt_device *cd, const struct passphrase *pass,
			   uint8_t *secret)
{
	struct crypt_keyslot_context *context;
	int ret = crypt_keyslot_context_init_by_passphrase(cd, pass->bytes, pass->len, &context);

	return ret ? ret : secret_from(cd, context, secret);
}

static int volume_key_from_passphrase(struct crypt_device *cd, const struct passphrase *pass,
				      uint8_t *vk, size_t *vk_len)
{
	struct crypt_keyslot_context *context;
	int ret = crypt_keyslot_context_init_by_passphrase(cd, pass->bytes, pass->len, &context);

	return ret ? ret : volume_key_from(cd, context, vk, vk_len);
}

static int volume_key_from_tokens(struct crypt_device *cd, const struct passphrase *pin,
				  uint8_t *vk, size_t *vk_len)
{
	struct crypt_keyslot_context *context;
	int ret = crypt_keyslot_context_init_by_token(cd, CRYPT_ANY_TOKEN, NULL, pin->bytes,
						      pin->len, NULL, &context);

	return ret ? ret : volume_key_from(cd, context, vk, vk_len);
}

/* From a key file, or (when @allow_policy) SEP policy & other tokens, then terminal. */
int get_volume_key_opts(struct crypt_device *cd, const char *key_file,
			const char *pin_file, bool allow_policy,
			bool no_fallback, bool no_prompt,
			uint8_t *vk, size_t *vk_len,
			struct passphrase *used_pass)
{
	struct passphrase pass = {};
	size_t cap = *vk_len;
	int ret = -EPERM;

	if (used_pass)
		*used_pass = (struct passphrase){};
	if (key_file) {
		if (read_key_file(cd, key_file, &pass)) {
			*vk_len = cap;
			ret = volume_key_from_passphrase(cd, &pass, vk, vk_len);
		}
		if (!ret && used_pass)
			*used_pass = pass;
		else
			crypt_safe_free(pass.bytes);
		return ret;
	}
	if (allow_policy) {
		if (policy_has_verified_tokens(cd)) {
			*vk_len = cap;
			ret = policy_try_unlock_volume_key(cd, pin_file, no_prompt, vk, vk_len);
			if (!ret)
				return 0;
			if (no_fallback)
				return ret;
			fputs("aurora-sep-luks: SEP verified-boot unlock unavailable; falling back to passphrase/recovery\n",
			      stderr);
		} else if (no_fallback) {
			complain("no SEP verified-boot policy tokens enrolled");
			return -ENOENT;
		}
		*vk_len = cap;
		ret = volume_key_from_tokens(cd, &pass, vk, vk_len);
		/* -ENOANO: a token wants a PIN. */
		for (int i = 0; i < 3 && ret == -ENOANO && !no_prompt; i++) {
			if (!prompt_passphrase("Token PIN: ", PIN_MAX, &pass)) {
				i = 3;
			} else {
				*vk_len = cap;
				ret = volume_key_from_tokens(cd, &pass, vk, vk_len);
			}
			crypt_safe_free(pass.bytes);
			pass = (struct passphrase){};
		}
	}
	if (no_prompt)
		return ret;
	for (int i = 0; i < 3 && ret; i++) {
		if (!prompt_passphrase("Passphrase: ", PASSPHRASE_MAX, &pass)) {
			crypt_safe_free(pass.bytes);
			return -EPERM;
		}
		*vk_len = cap;
		ret = volume_key_from_passphrase(cd, &pass, vk, vk_len);
		if (!ret && used_pass) {
			*used_pass = pass;
			return 0;
		}
		if (ret)
			complain("no keyslot opens with that");
		crypt_safe_free(pass.bytes);
		pass = (struct passphrase){};
	}
	return ret;
}

int get_volume_key(struct crypt_device *cd, const char *key_file,
		   uint8_t *vk, size_t *vk_len, struct passphrase *used_pass)
{
	return get_volume_key_opts(cd, key_file, NULL, false, false, false,
				   vk, vk_len, used_pass);
}

int get_secret(struct crypt_device *cd, const char *key_file, uint8_t *secret)
{
	size_t len = APPLE_SEP_ANS_SECRET_SIZE;
	int ret = get_volume_key(cd, key_file, secret, &len, NULL);

	if (!ret && len != APPLE_SEP_ANS_SECRET_SIZE)
		ret = -EBADMSG;
	return ret;
}

/* --------------------------------------------------------------------- disks */

struct fd_path fd_path(int fd)
{
	struct fd_path path;

	snprintf(path.text, sizeof(path.text), "/proc/self/fd/%d", fd);
	return path;
}

static int open_disk_mode(const char *path, int mode, bool exclusive, struct disk *disk)
{
	int fd = disk_open(path, mode, exclusive, disk);

	if (fd < 0) {
		complain("%s: %s", path, fd == -EBUSY ? "in use" : strerror(-fd));
		return -1;
	}
	return fd;
}

/* The disk, held so that nothing else mounts or maps it. */
int claim_disk(const char *path, int mode, struct disk *disk)
{
	return open_disk_mode(path, mode, true, disk);
}

/* Open the disk without O_EXCL so live mapped roots can be inspected or updated. */
int open_disk_shared(const char *path, int mode, struct disk *disk)
{
	return open_disk_mode(path, mode, false, disk);
}

bool check_disk(const char *path, const struct disk *disk)
{
	if (!disk_takes_enclave_keys(disk))
		return true;
	complain("%s: its controller does not take Secure Enclave keys", path);
	return false;
}

/*
 * Only a partition, and one whose type is known not to be Apple's. All of
 * those end alike: APFS, the iBoot system container, recoveryOS.
 */
bool check_partition(const char *path, int fd, const struct disk *disk)
{
	static const char apple[] = "-11aa-aa11-00306543ecac";
	char type[PART_TYPE_LEN + 1];
	int ret = disk_part_type(fd, disk, type);

	if (ret == -ENODEV)
		complain("%s: not a partition; make one for the volume", path);
	else if (ret)
		complain("%s: cannot read its partition type, so it may be Apple's", path);
	else if (!strcmp(type + PART_TYPE_LEN - strlen(apple), apple))
		complain("%s: this is an Apple partition; macOS needs it", path);
	else
		return true;
	return false;
}

/*
 * Whether an APFS container begins here. libblkid knows one only while its
 * checksum is right; a damaged one may still be somebody's to repair.
 */
bool check_apfs(const char *path, int fd)
{
	char magic[4];

	if (pread(fd, magic, sizeof(magic), 32) != sizeof(magic))
		complain("%s: cannot read what it holds", path);
	else if (!memcmp(magic, "NXSB", sizeof(magic)))
		complain("%s: this holds APFS, or what is left of it", path);
	else
		return true;
	return false;
}

/* Refuse to overwrite Apple's data always, and other data without --wipe. */
static bool may_overwrite(const char *path, int fd, const struct disk *disk, bool wipe)
{
	blkid_probe probe;
	const char *type;
	bool good = false;

	if (!check_partition(path, fd, disk) || !check_apfs(path, fd))
		return false;
	probe = blkid_new_probe();
	if (!probe || blkid_probe_set_device(probe, fd, 0, 0) ||
	    blkid_probe_enable_superblocks(probe, 1) ||
	    blkid_probe_set_superblocks_flags(probe, BLKID_SUBLKS_TYPE | BLKID_SUBLKS_MAGIC) ||
	    blkid_probe_enable_partitions(probe, 1) ||
	    blkid_probe_set_partitions_flags(probe, BLKID_PARTS_MAGIC)) {
		complain("%s: cannot look for what it holds", path);
		goto out;
	}
	for (int ret; (ret = blkid_do_probe(probe)) != 1;) {
		if (ret < 0) {
			complain("%s: cannot tell what it holds", path);
			goto out;
		}
		if (!blkid_probe_lookup_value(probe, "PTTYPE", &type, NULL)) {
			complain("%s: this holds a %s partition table", path, type);
			goto out;
		}
		if (blkid_probe_lookup_value(probe, "TYPE", &type, NULL))
			continue;
		if (!wipe) {
			complain("%s: holds %s; --wipe overwrites it", path, type);
			goto out;
		}
	}
	good = true;
out:
	blkid_free_probe(probe);
	return good;
}

/* Remove the signatures of what the disk held, which may be at its end. */
static bool wipe_signatures(const char *path, int fd)
{
	blkid_probe probe = blkid_new_probe();
	bool good = probe && !blkid_probe_set_device(probe, fd, 0, 0) &&
		    !blkid_probe_enable_superblocks(probe, 1) &&
		    !blkid_probe_set_superblocks_flags(probe, BLKID_SUBLKS_MAGIC);

	while (good && !blkid_do_probe(probe))
		good = !blkid_do_wipe(probe, 0);
	blkid_free_probe(probe);
	if (!good)
		complain("%s: cannot remove old signatures", path);
	return good;
}

bool read_all(int fd, uint8_t *bytes, size_t len, off_t at)
{
	while (len) {
		ssize_t done = pread(fd, bytes, len, at);

		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return false;
		bytes += done;
		len -= done;
		at += done;
	}
	return true;
}

bool write_all(int fd, const uint8_t *bytes, size_t len, off_t at)
{
	while (len) {
		ssize_t done = pwrite(fd, bytes, len, at);

		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return false;
		bytes += done;
		len -= done;
		at += done;
	}
	return true;
}

/* Write what the header will replace back in place, to see that it can be. */
bool check_writable(const char *path, int fd)
{
	uint8_t *bytes = malloc(HEADER_BYTES);
	size_t len = 0;
	ssize_t done = 1;
	bool good;

	errno = ENOMEM;
	while (bytes && len < HEADER_BYTES && done > 0) {
		done = pread(fd, bytes + len, HEADER_BYTES - len, len);
		len += done > 0 ? done : 0;
	}
	good = bytes && len == HEADER_BYTES && write_all(fd, bytes, len, 0) && !fsync(fd);
	if (!good)
		complain("%s: cannot be written: %s", path, strerror(errno));
	free(bytes);
	return good;
}

/* ------------------------------------------------------------------- format */

struct format_options {
	const char *device, *key_file;
	bool experimental, wipe, yes;
	uint32_t pbkdf2_iterations;
};

/* A file in memory that looks as large as the disk. */
int memory_file(uint64_t bytes)
{
	int fd = memfd_create("aurora-sep-luks", MFD_CLOEXEC);

	if (fd >= 0 && ftruncate(fd, bytes)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/*
 * Make the header in memory, all but the record. libcryptsetup only knows how
 * to make one for dm-crypt; the disk must never hold that, or a stock tool
 * could map the volume with the secret as its key.
 */
static struct crypt_device *make_header(const struct format_options *options, int fd,
					const struct passphrase *pass, const uint8_t *secret)
{
	const struct crypt_pbkdf_type pbkdf2 = {
		.type = CRYPT_KDF_PBKDF2, .hash = "sha256",
		.iterations = options->pbkdf2_iterations, .flags = CRYPT_PBKDF_NO_BENCHMARK,
	};
	struct crypt_params_luks2 luks2 = { .sector_size = APPLE_SEP_ANS_SECTOR_SIZE };
	struct crypt_device *cd = NULL;

	if (!crypt_init(&cd, fd_path(fd).text) &&
	    !crypt_set_data_offset(cd, HEADER_BYTES / 512) &&
	    (!options->pbkdf2_iterations || !crypt_set_pbkdf_type(cd, &pbkdf2)) &&
	    !crypt_format(cd, CRYPT_LUKS2, "aes", "xts-plain64", NULL, (const char *)secret,
			  APPLE_SEP_ANS_SECRET_SIZE, &luks2) &&
	    !crypt_keyslot_set_encryption(cd, "aes-xts-plain64", 64) &&
	    crypt_keyslot_add_by_volume_key(cd, CRYPT_ANY_SLOT, (const char *)secret,
					    APPLE_SEP_ANS_SECRET_SIZE, pass->bytes,
					    pass->len) >= 0)
		return cd;
	crypt_free(cd);
	return NULL;
}

/* The bytes for the disk: the header @cd has at @fd, with the record in @key. */
static uint8_t *finish_header(struct crypt_device *cd, int fd,
			      const struct apple_sep_ans_key *key)
{
	uint8_t *image;

	if (header_set_record(cd, key))
		return NULL;
	image = mmap(NULL, HEADER_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (image == MAP_FAILED)
		return NULL;
	if (header_set_segment(image, HEADER_BYTES))
		return image;
	munmap(image, HEADER_BYTES);
	return NULL;
}

/* Get the secret and the record from the header at @fd, as the next boot will. */
int read_ans_volume_fd(int fd, const struct passphrase *pass, struct apple_sep_ans_key *key,
		       char uuid[static 40])
{
	struct crypt_device *cd = NULL;
	struct volume volume;
	int ret = crypt_init(&cd, fd_path(fd).text);

	if (!ret)
		ret = crypt_load(cd, CRYPT_LUKS2, NULL);
	if (!ret)
		ret = header_read(cd, &volume, key);
	if (!ret)
		ret = secret_from_passphrase(cd, pass, key->secret);
	if (!ret)
		snprintf(uuid, 40, "%s", crypt_get_uuid(cd));
	crypt_free(cd);
	return ret;
}

int build_ans_header_image(uint64_t disk_bytes, uint64_t data_offset,
			   const char *uuid, uint32_t pbkdf2_iterations,
			   const struct passphrase *pass,
			   const struct apple_sep_ans_key *key,
			   uint8_t **image_out, size_t *image_len_out,
			   char uuid_out[static 40])
{
	const struct crypt_pbkdf_type pbkdf2 = {
		.type = CRYPT_KDF_PBKDF2, .hash = "sha256",
		.iterations = pbkdf2_iterations, .flags = CRYPT_PBKDF_NO_BENCHMARK,
	};
	struct crypt_params_luks2 luks2 = { .sector_size = APPLE_SEP_ANS_SECTOR_SIZE };
	struct crypt_device *cd = NULL;
	int mfd = memory_file(disk_bytes);
	uint64_t hdr_size = 0, ks_end = 0;
	uint8_t *img = NULL;
	size_t img_len = 0;
	int ret = -EIO;

	*image_out = NULL;
	*image_len_out = 0;
	if (mfd < 0)
		return -ENOMEM;
	if (!crypt_init(&cd, fd_path(mfd).text) &&
	    !crypt_set_data_offset(cd, data_offset / 512ULL) &&
	    (!pbkdf2_iterations || !crypt_set_pbkdf_type(cd, &pbkdf2)) &&
	    !crypt_format(cd, CRYPT_LUKS2, "aes", "xts-plain64", uuid,
			  (const char *)key->secret, APPLE_SEP_ANS_SECRET_SIZE, &luks2) &&
	    !crypt_keyslot_set_encryption(cd, "aes-xts-plain64", 64) &&
	    crypt_keyslot_add_by_volume_key(cd, CRYPT_ANY_SLOT, (const char *)key->secret,
					    APPLE_SEP_ANS_SECRET_SIZE, pass->bytes,
					    pass->len) >= 0 &&
	    !header_set_record(cd, key) &&
	    !header_keyslots_bounds(cd, &hdr_size, &ks_end)) {
		img_len = (size_t)((ks_end + 4095ULL) & ~4095ULL);
		if (img_len < hdr_size * 2)
			img_len = (size_t)(hdr_size * 2);
		if (img_len <= data_offset && posix_memalign((void **)&img, 4096, img_len) == 0 &&
		    read_all(mfd, img, img_len, 0) &&
		    header_set_segment(img, img_len)) {
			snprintf(uuid_out, 40, "%s", crypt_get_uuid(cd));
			*image_out = img;
			*image_len_out = img_len;
			img = NULL;
			ret = 0;
		}
	}
	free(img);
	crypt_free(cd);
	close(mfd);
	return ret;
}

int build_sw_header_image(uint64_t disk_bytes, uint64_t data_offset,
			  const char *uuid, uint32_t pbkdf2_iterations,
			  const struct passphrase *pass,
			  const uint8_t *vk, size_t vk_len,
			  uint32_t sector_size,
			  uint8_t **image_out, size_t *image_len_out,
			  char uuid_out[static 40])
{
	const struct crypt_pbkdf_type pbkdf2 = {
		.type = CRYPT_KDF_PBKDF2, .hash = "sha256",
		.iterations = pbkdf2_iterations, .flags = CRYPT_PBKDF_NO_BENCHMARK,
	};
	struct crypt_params_luks2 luks2 = { .sector_size = sector_size };
	struct crypt_device *cd = NULL;
	int mfd = memory_file(disk_bytes);
	uint64_t hdr_size = 0, ks_end = 0;
	uint8_t *img = NULL;
	size_t img_len = 0;
	int ret = -EIO;

	*image_out = NULL;
	*image_len_out = 0;
	if (mfd < 0)
		return -ENOMEM;
	if (!crypt_init(&cd, fd_path(mfd).text) &&
	    !crypt_set_data_offset(cd, data_offset / 512ULL) &&
	    (!pbkdf2_iterations || !crypt_set_pbkdf_type(cd, &pbkdf2)) &&
	    !crypt_format(cd, CRYPT_LUKS2, "aes", "xts-plain64", uuid,
			  (const char *)vk, vk_len, &luks2) &&
	    !crypt_keyslot_set_encryption(cd, "aes-xts-plain64", 64) &&
	    crypt_keyslot_add_by_volume_key(cd, CRYPT_ANY_SLOT, (const char *)vk,
					    vk_len, pass->bytes, pass->len) >= 0 &&
	    !header_keyslots_bounds(cd, &hdr_size, &ks_end)) {
		img_len = (size_t)((ks_end + 4095ULL) & ~4095ULL);
		if (img_len < hdr_size * 2)
			img_len = (size_t)(hdr_size * 2);
		if (img_len <= data_offset && posix_memalign((void **)&img, 4096, img_len) == 0 &&
		    read_all(mfd, img, img_len, 0)) {
			snprintf(uuid_out, 40, "%s", crypt_get_uuid(cd));
			*image_out = img;
			*image_len_out = img_len;
			img = NULL;
			ret = 0;
		}
	}
	free(img);
	crypt_free(cd);
	close(mfd);
	return ret;
}

/* Try the header with the longest record there is, before the enclave makes the real one. */
static bool rehearse(struct crypt_device *cd, int fd, uint64_t bytes,
		     const struct passphrase *pass, struct apple_sep_ans_key *key)
{
	struct apple_sep_ans_key *back = crypt_safe_alloc(sizeof(*back));
	uint8_t *image = record_placeholder(key) ? finish_header(cd, fd, key) : NULL;
	int copy = memory_file(bytes);
	char uuid[40];
	bool good = back && image && copy >= 0 && write_all(copy, image, HEADER_BYTES, 0) &&
		    !read_ans_volume_fd(copy, pass, back, uuid) && back->record_len == key->record_len &&
		    !memcmp(back->record, key->record, key->record_len) &&
		    !memcmp(back->secret, key->secret, sizeof(key->secret));

	if (copy >= 0)
		close(copy);
	if (image)
		munmap(image, HEADER_BYTES);
	crypt_safe_free(back);
	return good;
}

/* The first block goes last, so that a partial header is no header. */
bool write_header_buf(const char *path, int fd, const uint8_t *image, size_t len)
{
	void *zeroes = NULL;
	bool ok = false;

	if (len >= 4096 && !posix_memalign(&zeroes, 4096, 4096)) {
		memset(zeroes, 0, 4096);
		ok = write_all(fd, zeroes, 4096, 0) && !fsync(fd) &&
		     write_all(fd, image + 4096, len - 4096, 4096) && !fsync(fd) &&
		     write_all(fd, image, 4096, 0) && !fsync(fd);
		free(zeroes);
	}
	if (ok)
		return true;
	complain("%s: cannot write the header: %s", path, strerror(errno));
	return false;
}

static bool write_header(const char *path, int fd, const uint8_t *image)
{
	return write_header_buf(path, fd, image, HEADER_BYTES);
}

static bool confirm(const char *device)
{
	char answer[8] = "";

	fprintf(stderr, "This destroys everything on %s. Type YES to go on: ", device);
	return fgets(answer, sizeof(answer), stdin) && !strcmp(answer, "YES\n");
}

static int cmd_format(const struct format_options *options)
{
	struct apple_sep_ans_key *key = crypt_safe_alloc(sizeof(*key));
	struct crypt_device *cd = NULL;
	struct passphrase pass = {};
	uint8_t *image = NULL;
	int fd, header = -1, ret, status = EXIT_FAILURE;
	struct disk disk;
	char uuid[40];

	fd = claim_disk(options->device, O_RDWR, &disk);
	if (fd < 0 || !key || !check_disk(options->device, &disk))
		goto out;
	if (disk.bytes < 2 * HEADER_BYTES) {
		complain("%s: too small; needs at least 32 MiB", options->device);
		goto out;
	}
	if (!may_overwrite(options->device, fd, &disk, options->wipe) || check_driver())
		goto out;
	fputs("Experimental: cold-reboot unlock is verified on MacBook Neo (J700),\n"
	      "while other Mac models and suspend survival remain untested.\n"
	      "And only this Mac can open it. Keep a backup of its data elsewhere.\n"
	      "Its key takes room for good in storage that macOS needs, too.\n", stderr);
	if (!options->yes && !confirm(options->device)) {
		complain("nothing changed");
		goto out;
	}
	if (!new_passphrase(NULL, options->key_file, &pass) || !new_secret(key))
		goto out;

	/* What can fail goes before new_record(), and leaves the disk as it was. */
	header = memory_file(disk.bytes);
	if (header >= 0)
		cd = make_header(options, header, &pass, key->secret);
	if (!cd || !rehearse(cd, header, disk.bytes, &pass, key)) {
		complain("cannot make a LUKS2 header");
		goto out;
	}
	if (!check_writable(options->device, fd))
		goto out;
	ret = new_record(key);
	if (ret) {
		complain("no key was made: %s", why_no_key(ret));
		status = exit_for(ret);
		goto out;
	}
	image = finish_header(cd, header, key);
	if (!image)
		complain("cannot finish the LUKS2 header");
	if (!image || !wipe_signatures(options->device, fd) ||
	    !write_header(options->device, fd, image))
		goto out;

	ret = read_ans_volume_fd(fd, &pass, key, uuid);
	if (!ret)
		ret = ask_enclave(ENCLAVE_VERIFY, key);
	if (ret) {
		complain("%s: the new volume does not open: %s", options->device, why(ret));
		status = exit_for(ret);
		goto out;
	}
	printf("%s: new volume %s\n", options->device, uuid);
	status = EXIT_SUCCESS;
out:
	if (image)
		munmap(image, HEADER_BYTES);
	crypt_free(cd);
	if (header >= 0)
		close(header);
	crypt_safe_free(pass.bytes);
	crypt_safe_free(key);
	if (fd >= 0)
		close(fd);
	return status;
}

/* --------------------------------------------------------------------- open */

struct open_options {
	const char *device, *name, *key_file, *pin_file;
	bool readonly, discards, test, no_fallback, no_prompt;
};

/* Say what header_read() found wrong. */
void complain_header(const char *device, int error)
{
	complain("%s: %s", device,
		 error == -ENOENT ? "not a Secure Enclave volume; use cryptsetup" :
		 error == -EINPROGRESS ? "migration in progress; run aurora-sep-luks migrate --resume" :
		 error == -EPROTONOSUPPORT ? "made by a newer version" :
		 error == -EUCLEAN ? "cryptsetup reencrypt changed the header; restore its backup" :
		 "its Secure Enclave record is missing or damaged");
}

/* Make the mapping. A failure leaves none behind. */
static int map_volume(const struct open_options *options, const char *uuid,
		      struct apple_sep_ans_load *load)
{
	struct mapping map;
	int ret;

	ret = map_create(options->name, uuid, &map);
	if (ret) {
		complain("%s: cannot make the mapping: %s", options->name,
			 ret == -EBUSY || ret == -EEXIST ? "the name or the volume is in use" :
			 strerror(-ret));
		return EXIT_FAILURE;
	}
	load->dm_major = map.major;
	load->dm_minor = map.minor;
	ret = ask_enclave(ENCLAVE_LOAD, load);
	if (ret) {
		complain("%s: cannot open the volume: %s", options->device, why(ret));
	} else {
		ret = map_resume(options->name);
		if (ret)
			complain("%s: cannot start the mapping: %s", options->name, strerror(-ret));
	}
	if (ret && map_remove(options->name))
		complain("%s: the mapping is left behind; remove it with dmsetup", options->name);
	return ret ? exit_for(ret) : EXIT_SUCCESS;
}

static int open_sw_verified(const struct open_options *options, struct crypt_device **cdp,
			    int *fdp)
{
	struct sw_volume sw_vol;
	struct mapping map;
	uint8_t *vk = NULL;
	size_t vk_len;
	int held = -1, ret, status = EXIT_FAILURE;

	ret = header_read_sw(*cdp, &sw_vol);
	if (ret) {
		complain_header(options->device, ret);
		return EXIT_FAILURE;
	}
	if (!options->test) {
		ret = map_get(options->name, &map);
		if (ret || map.exists) {
			complain("%s: %s", options->name, ret ? strerror(-ret) : "already exists");
			return EXIT_FAILURE;
		}
	}
	vk = crypt_safe_alloc(sw_vol.key_size);
	if (!vk)
		return EXIT_FAILURE;
	vk_len = sw_vol.key_size;
	ret = get_volume_key_opts(*cdp, options->key_file, options->pin_file,
				  true, options->no_fallback, options->no_prompt,
				  vk, &vk_len, NULL);
	if (ret || vk_len != sw_vol.key_size) {
		complain("%s: nothing opens it", options->device);
		status = options->no_fallback ? EXIT_ENCLAVE : EXIT_PASSPHRASE;
		goto out;
	}
	if (options->test) {
		status = EXIT_SUCCESS;
		goto out;
	}
	/* Release O_EXCL claim so dm-crypt can claim the backing device. */
	held = open(fd_path(*fdp).text, O_RDONLY | O_CLOEXEC);
	if (held < 0) {
		complain("%s: %s", options->device, strerror(errno));
		goto out;
	}
	crypt_free(*cdp);
	*cdp = NULL;
	close(*fdp);
	*fdp = -1;
	if (crypt_init(cdp, options->device) || crypt_load(*cdp, CRYPT_LUKS2, NULL)) {
		complain("%s: cannot reopen LUKS2 volume", options->device);
		goto out;
	}
	ret = sw_map_activate(*cdp, options->name, vk, vk_len,
			      options->readonly, options->discards);
	if (ret) {
		complain("%s: cannot open the volume: %s", options->device, strerror(-ret));
		goto out;
	}
	status = EXIT_SUCCESS;
out:
	crypt_safe_free(vk);
	if (held >= 0)
		close(held);
	return status;
}

static int cmd_open(const struct open_options *options)
{
	struct apple_sep_ans_load *load = crypt_safe_alloc(sizeof(*load));
	struct crypt_device *cd = NULL;
	struct volume volume;
	struct mapping map;
	struct disk disk;
	char uuid[128];
	size_t secret_len = APPLE_SEP_ANS_SECRET_SIZE;
	int fd, held = -1, ret, status = EXIT_FAILURE;

	fd = options->test
		? open_disk_shared(options->device, O_RDONLY, &disk)
		: claim_disk(options->device, options->readonly ? O_RDONLY : O_RDWR, &disk);
	if (fd < 0 || !load)
		goto out;
	memset(load, 0, sizeof(*load));
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", options->device);
		goto out;
	}
	ret = header_read(cd, &volume, &load->key);
	if (ret == -ENOENT) {
		status = open_sw_verified(options, &cd, &fd);
		goto out;
	}
	if (ret) {
		complain_header(options->device, ret);
		goto out;
	}
	if (!volume.size && disk.bytes > volume.offset)
		volume.size = (disk.bytes - volume.offset) & -(uint64_t)APPLE_SEP_ANS_SECTOR_SIZE;
	if (!volume.size || volume.offset > disk.bytes ||
	    volume.size > disk.bytes - volume.offset) {
		complain("%s: smaller than the volume it holds", options->device);
		goto out;
	}
	if (!check_disk(options->device, &disk) || check_driver())
		goto out;
	if (!options->test) {
		ret = map_get(options->name, &map);
		if (ret || map.exists) {
			complain("%s: %s", options->name, ret ? strerror(-ret) : "already exists");
			goto out;
		}
	}
	ret = get_volume_key_opts(cd, options->key_file, options->pin_file,
				  true, options->no_fallback, options->no_prompt,
				  load->key.secret, &secret_len, NULL);
	if (ret || secret_len != APPLE_SEP_ANS_SECRET_SIZE) {
		complain("%s: nothing opens it", options->device);
		status = options->no_fallback ? EXIT_ENCLAVE : EXIT_PASSPHRASE;
		goto out;
	}
	if (options->test) {
		ret = ask_enclave(ENCLAVE_VERIFY, &load->key);
		if (ret)
			complain("%s: cannot open the volume: %s", options->device, why(ret));
		status = ret ? exit_for(ret) : EXIT_SUCCESS;
		goto out;
	}
	snprintf(uuid, sizeof(uuid), UUID_PREFIX "%s", crypt_get_uuid(cd));
	load->data_major = disk.major;
	load->data_minor = disk.minor;
	load->start = volume.offset / 512;
	load->sectors = volume.size / 512;
	load->flags = (options->readonly ? APPLE_SEP_ANS_READONLY : 0) |
		      (options->discards ? APPLE_SEP_ANS_ALLOW_DISCARDS : 0);
	/*
	 * The mapping claims the disk itself; it cannot while this does. Keep it
	 * open without a claim, or its number could become another disk's.
	 */
	held = open(fd_path(fd).text, O_RDONLY | O_CLOEXEC);
	if (held < 0) {
		complain("%s: %s", options->device, strerror(errno));
		goto out;
	}
	close(fd);
	fd = -1;
	status = map_volume(options, uuid, load);
out:
	crypt_free(cd);
	crypt_safe_free(load);
	if (held >= 0)
		close(held);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ---------------------------------------------------------- close and status */

static bool is_ours(const struct mapping *map)
{
	return map->exists && !strncmp(map->uuid, UUID_PREFIX, strlen(UUID_PREFIX));
}

static int cmd_close(const char *name)
{
	struct mapping map;
	int ret = map_get(name, &map);

	if (ret || !is_ours(&map)) {
		complain("%s: %s", name, ret ? strerror(-ret) :
			 map.exists ? "not a Secure Enclave volume" : "no such mapping");
		return EXIT_FAILURE;
	}
	ret = map_remove(name);
	if (ret)
		complain("%s: %s", name, ret == -EBUSY ? "in use" : strerror(-ret));
	return ret ? EXIT_FAILURE : EXIT_SUCCESS;
}

static int status_volume(const char *device)
{
	struct apple_sep_ans_key *key = calloc(1, sizeof(*key));
	const struct apple_sep_ans_record *record = key ? (void *)key->record : NULL;
	struct crypt_device *cd = NULL;
	struct volume volume;
	struct sw_volume sw_vol;
	int ret, slots = 0, policy_tokens = 0, status = EXIT_FAILURE;

	if (!key || crypt_init(&cd, device) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", device);
		goto out;
	}
	policy_tokens = policy_token_count(cd);
	ret = header_read(cd, &volume, key);
	if (ret == -ENOENT && policy_tokens > 0 && !header_read_sw(cd, &sw_vol)) {
		for (int i = 0; i < crypt_keyslot_max(CRYPT_LUKS2); i++)
			slots += crypt_keyslot_status(cd, i) >= CRYPT_SLOT_ACTIVE;
		printf("volume:    %s\n", crypt_get_uuid(cd));
		printf("cipher:    %s, %u-byte sectors, software dm-crypt\n",
		       sw_vol.cipher, sw_vol.sector_size);
		printf("data at:   %" PRIu64 "\n", sw_vol.offset);
		printf("keyslots:  %d\n", slots);
		printf("verified:  %d SEP policy token(s)\n", policy_tokens);
		status = EXIT_SUCCESS;
		goto out;
	}
	if (ret) {
		complain_header(device, ret);
		goto out;
	}
	for (int i = 0; i < crypt_keyslot_max(CRYPT_LUKS2); i++)
		slots += crypt_keyslot_status(cd, i) >= CRYPT_SLOT_ACTIVE;
	printf("volume:    %s\n", crypt_get_uuid(cd));
	printf("cipher:    " HEADER_CIPHER ", %d-byte sectors, by the storage controller\n",
	       APPLE_SEP_ANS_SECTOR_SIZE);
	printf("data at:   %" PRIu64 "\n", volume.offset);
	printf("keyslots:  %d\n", slots);
	printf("record:    version %u, %u + %u bytes\n", le16toh(record->version),
	       le16toh(record->kek_len), le16toh(record->vek_len));
	if (policy_tokens > 0)
		printf("verified:  %d SEP policy token(s)\n", policy_tokens);
	status = EXIT_SUCCESS;
out:
	crypt_free(cd);
	free(key);
	return status;
}

static int status_mapping(const char *name)
{
	struct mapping map;
	int ret = map_get(name, &map);

	if (ret || !is_ours(&map)) {
		complain("%s: %s", name, ret ? strerror(-ret) :
			 map.exists ? "not a Secure Enclave volume" : "not open");
		return EXIT_FAILURE;
	}
	printf("mapping:   /dev/mapper/%s, %s\n", name, map.live ? "active" : "without a table");
	printf("volume:    %s\n", map.uuid + strlen(UUID_PREFIX));
	printf("in use:    %s\n", map.users ? "yes" : "no");
	return EXIT_SUCCESS;
}

static int cmd_status(const char *what)
{
	struct apple_sep_ans_info info;
	int ret;

	if (what)
		return strchr(what, '/') ? status_volume(what) : status_mapping(what);
	ret = ans_info(&info);
	if (ret) {
		printf("driver:    none: %s\n", why(ret));
		return EXIT_FAILURE;
	}
	printf("driver:    version %u, records up to version %u\n", info.version,
	       info.record_version);
	return EXIT_SUCCESS;
}

/* -------------------------------------------------------------------- probe */

/*
 * For trying the enclave of a Mac nobody has tried: does it make and open
 * these keys, does it still open one after a restart, does it refuse wrong
 * input? Nothing here touches a disk, but making a key has the enclave write
 * to its own storage.
 */
static int probe_create(const char *path)
{
	struct apple_sep_ans_key *key = crypt_safe_alloc(sizeof(*key));
	const struct apple_sep_ans_record *record;
	int fd, ret, status = EXIT_FAILURE;

	if (!key || !new_secret(key) || check_driver())
		goto out;
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		complain("%s: %s", path, strerror(errno));
		goto out;
	}
	/* Room for it before the enclave makes the key. */
	if (!write_all(fd, (void *)key, sizeof(*key), 0) || fsync(fd)) {
		complain("%s: %s", path, strerror(errno));
		goto out_file;
	}
	ret = new_record(key);
	if (ret) {
		printf("FAIL create: %s\n", why_no_key(ret));
		status = exit_for(ret);
	} else if (!write_all(fd, (void *)key, sizeof(*key), 0) || fsync(fd)) {
		complain("%s: %s", path, strerror(errno));
	} else {
		record = (void *)key->record;
		printf("PASS create: %u + %u byte records, opened once\n",
		       le16toh(record->kek_len), le16toh(record->vek_len));
		status = EXIT_SUCCESS;
	}
out_file:
	close(fd);
	if (status)
		unlink(path);
out:
	crypt_safe_free(key);
	return status;
}

static struct apple_sep_ans_key *probe_read(const char *path)
{
	struct apple_sep_ans_key *key = crypt_safe_alloc(sizeof(*key));
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (key && fd >= 0 && read(fd, key, sizeof(*key)) == sizeof(*key) && record_mac_good(key)) {
		close(fd);
		return key;
	}
	complain("%s: not a file of probe create", path);
	if (fd >= 0)
		close(fd);
	crypt_safe_free(key);
	return NULL;
}

static bool probe_expect(const char *what, const struct apple_sep_ans_key *key, int want)
{
	int ret = ask_enclave(ENCLAVE_VERIFY, (void *)key);
	bool good = ret == want;

	printf("%s %s: %s", good ? "PASS" : "FAIL", what, ret ? strerror(-ret) : "opened");
	if (!good)
		printf(", expected %s", want ? strerror(-want) : "opened");
	putchar('\n');
	fflush(stdout);
	return good;
}

static int probe_check(const char *path)
{
	struct apple_sep_ans_key *key = probe_read(path);
	bool good = key && !check_driver() && probe_expect("open", key, 0);

	crypt_safe_free(key);
	return good ? EXIT_SUCCESS : EXIT_FAILURE;
}

static const char *const probe_parts[] = { "kek-middle", "kek-end", "vek-middle", "vek-end" };

/*
 * Have the enclave refuse a wrong secret, or with @part a record changed there.
 *
 * It may count what it refuses and lock up after too much of it. So a run has
 * it refuse one thing at most, and stops at the first answer that is not the
 * expected one: if the good pair does not open, the enclave sees no bad one.
 */
static int probe_refuse(const char *path, const char *part)
{
	struct apple_sep_ans_key *key = probe_read(path);
	struct apple_sep_ans_key *bad = crypt_safe_alloc(sizeof(*bad));
	const struct apple_sep_ans_record *record;
	size_t kek, vek;
	bool good = false;

	if (!key || !bad || check_driver())
		goto out;
	*bad = *key;
	record = (const void *)key->record;
	kek = le16toh(record->kek_len);
	vek = le16toh(record->vek_len);
	if (!part)
		bad->secret[0] ^= 1;
	else if (!strcmp(part, "kek-middle"))
		bad->record[sizeof(*record) + kek / 2] ^= 1;
	else if (!strcmp(part, "kek-end"))
		bad->record[sizeof(*record) + kek - 1] ^= 1;
	else if (!strcmp(part, "vek-middle"))
		bad->record[sizeof(*record) + kek + vek / 2] ^= 1;
	else
		bad->record[sizeof(*record) + kek + vek - 1] ^= 1;

	good = probe_expect("open", key, 0) &&
	       /* Its HMAC is wrong now, so this does not get to the enclave. */
	       probe_expect("stopped by the kernel", bad, -EBADMSG) &&
	       /* Signed again, it does. */
	       record_sign(bad) &&
	       probe_expect(part ? "altered record" : "wrong secret", bad, -EKEYREJECTED) &&
	       probe_expect("open again", key, 0);
out:
	crypt_safe_free(bad);
	crypt_safe_free(key);
	return good ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* --------------------------------------------------------------------- main */

bool parse_iterations(const char *text, uint32_t *value)
{
	unsigned long parsed;
	char *end;

	errno = 0;
	parsed = strtoul(text, &end, 10);
	*value = parsed;
	return !errno && *text >= '0' && *text <= '9' && !*end && parsed >= 1000 &&
	       parsed <= UINT32_MAX;
}

/* A mapping's name is a file name, and dmsetup must be able to say it. */
bool good_name(const char *name)
{
	return *name && *name != '.' && strlen(name) < 128 &&
	       strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
	       strlen(name);
}

static int main_format(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "experimental", no_argument, NULL, 'e' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "wipe", no_argument, NULL, 'w' },
		{ "yes", no_argument, NULL, 'y' },
		{ "pbkdf2-iterations", required_argument, NULL, 'i' },
		{}
	};
	struct format_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'k')
			options.key_file = optarg;
		else if (c == 'e')
			options.experimental = true;
		else if (c == 'w')
			options.wipe = true;
		else if (c == 'y')
			options.yes = true;
		else if (c != 'i' || !parse_iterations(optarg, &options.pbkdf2_iterations))
			return usage();
	}
	if (argc - optind != 1)
		return usage();
	/* The confirmation and the passphrase cannot both come from stdin. */
	if (options.key_file && !strcmp(options.key_file, "-") && !options.yes) {
		complain("--key-file - needs --yes");
		return EXIT_USAGE;
	}
	if (!options.experimental) {
		complain("format needs --experimental: only J700 is verified across reboot");
		return EXIT_USAGE;
	}
	options.device = argv[optind];
	return cmd_format(&options);
}

static int main_open(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "key-file", required_argument, NULL, 'k' },
		{ "pin-file", required_argument, NULL, 'p' },
		{ "no-fallback", no_argument, NULL, 'F' },
		{ "no-prompt", no_argument, NULL, 'N' },
		{ "readonly", no_argument, NULL, 'r' },
		{ "allow-discards", no_argument, NULL, 'd' },
		{ "test", no_argument, NULL, 't' },
		{}
	};
	struct open_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'k')
			options.key_file = optarg;
		else if (c == 'p')
			options.pin_file = optarg;
		else if (c == 'F')
			options.no_fallback = true;
		else if (c == 'N')
			options.no_prompt = true;
		else if (c == 'r')
			options.readonly = true;
		else if (c == 'd')
			options.discards = true;
		else if (c == 't')
			options.test = true;
		else
			return usage();
	}
	if (argc - optind != (options.test ? 1 : 2))
		return usage();
	options.device = argv[optind];
	options.name = options.test ? NULL : argv[optind + 1];
	if (options.name && !good_name(options.name)) {
		complain("%s: not a good name for a mapping", options.name);
		return EXIT_USAGE;
	}
	return cmd_open(&options);
}

static int main_enroll(int argc, char **argv, bool reseal)
{
	enum {
		OPT_PRED_KERNEL = 256,
		OPT_PRED_INITRAMFS,
		OPT_PRED_DTB,
		OPT_PRED_UKI,
		OPT_PRED_CMDLINE,
		OPT_DROP_PIN,
	};
	static const struct option long_options[] = {
		{ "banks", required_argument, NULL, 'b' },
		{ "pcrs", required_argument, NULL, 'P' },
		{ "require-enforcing", no_argument, NULL, 'E' },
		{ "pin", no_argument, NULL, 'p' },
		{ "drop-pin", no_argument, NULL, OPT_DROP_PIN },
		{ "pin-file", required_argument, NULL, 'f' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "recovery-key", no_argument, NULL, 'R' },
		{ "prune-stale", no_argument, NULL, 'S' },
		{ "pbkdf2-iterations", required_argument, NULL, 'i' },
		{ "predict-kernel", required_argument, NULL, OPT_PRED_KERNEL },
		{ "predict-initramfs", required_argument, NULL, OPT_PRED_INITRAMFS },
		{ "predict-dtb", required_argument, NULL, OPT_PRED_DTB },
		{ "predict-uki", required_argument, NULL, OPT_PRED_UKI },
		{ "predict-cmdline", required_argument, NULL, OPT_PRED_CMDLINE },
		{}
	};
	struct policy_enroll_options options = { .reseal = reseal };
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'b')
			options.banks_spec = optarg;
		else if (c == 'P')
			options.pcrs_spec = optarg;
		else if (c == 'E')
			options.require_enforcing = true;
		else if (c == 'p')
			options.pin_prompt = true;
		else if (c == OPT_DROP_PIN)
			options.drop_pin = true;
		else if (c == 'f')
			options.pin_file = optarg;
		else if (c == 'k')
			options.key_file = optarg;
		else if (c == 'R')
			options.recovery_key = true;
		else if (c == 'S')
			options.prune_stale = true;
		else if (c == OPT_PRED_KERNEL)
			options.predict_kernel = optarg;
		else if (c == OPT_PRED_INITRAMFS)
			options.predict_initramfs = optarg;
		else if (c == OPT_PRED_DTB)
			options.predict_dtb = optarg;
		else if (c == OPT_PRED_UKI)
			options.predict_uki = optarg;
		else if (c == OPT_PRED_CMDLINE)
			options.predict_cmdline = optarg;
		else if (c != 'i' || !parse_iterations(optarg, &options.pbkdf2_iterations))
			return usage();
	}
	if (argc - optind != 1)
		return usage();
	if (options.drop_pin && (!reseal || options.pin_prompt || options.pin_file)) {
		complain("--drop-pin requires reseal and conflicts with --pin and --pin-file");
		return EXIT_USAGE;
	}
	if (options.prune_stale && !reseal) {
		complain("--prune-stale is only valid with reseal");
		return EXIT_USAGE;
	}
	if (options.key_file && !strcmp(options.key_file, "-") &&
	    options.pin_file && !strcmp(options.pin_file, "-")) {
		complain("--key-file - and --pin-file - cannot both read stdin");
		return EXIT_USAGE;
	}
	options.device = argv[optind];
	return cmd_enroll(&options);
}

static int main_unenroll(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "token", required_argument, NULL, 't' },
		{ "all", no_argument, NULL, 'a' },
		{}
	};
	struct policy_unenroll_options options = { .token_id = -1 };
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 't') {
			char *end = NULL;
			long val;

			if (*optarg < '0' || *optarg > '9')
				return usage();
			errno = 0;
			val = strtol(optarg, &end, 10);
			if (errno || *end || val < 0 || val > 1024)
				return usage();
			options.token_id = (int)val;
		} else if (c == 'a') {
			options.all = true;
		} else {
			return usage();
		}
	}
	if (argc - optind != 1 || options.all == (options.token_id >= 0))
		return usage();
	options.device = argv[optind];
	return cmd_unenroll(&options);
}

static int main_recovery_key(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "key-file", required_argument, NULL, 'k' },
		{ "pbkdf2-iterations", required_argument, NULL, 'i' },
		{}
	};
	struct policy_recovery_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'k')
			options.key_file = optarg;
		else if (c != 'i' || !parse_iterations(optarg, &options.pbkdf2_iterations))
			return usage();
	}
	if (argc - optind != 1)
		return usage();
	options.device = argv[optind];
	return cmd_recovery_key(&options);
}

static int main_migrate(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "to-ans", no_argument, NULL, 'a' },
		{ "to-sw", no_argument, NULL, 's' },
		{ "resume", no_argument, NULL, 'r' },
		{ "experimental", no_argument, NULL, 'e' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "header-file", required_argument, NULL, 'H' },
		{ "prepared-header", required_argument, NULL, 'P' },
		{ "yes", no_argument, NULL, 'y' },
		{ "dry-run", no_argument, NULL, 'n' },
		{ "pbkdf2-iterations", required_argument, NULL, 'i' },
		{}
	};
	struct migrate_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'a') {
			if (options.action)
				return usage();
			options.action = MIGRATE_ACTION_TO_ANS;
		} else if (c == 's') {
			if (options.action)
				return usage();
			options.action = MIGRATE_ACTION_TO_SW;
		} else if (c == 'r') {
			if (options.action)
				return usage();
			options.action = MIGRATE_ACTION_RESUME;
		} else if (c == 'e') {
			options.experimental = true;
		} else if (c == 'k') {
			options.key_file = optarg;
		} else if (c == 'H') {
			options.header_file = optarg;
		} else if (c == 'P') {
			options.prepared_header = optarg;
		} else if (c == 'y') {
			options.yes = true;
		} else if (c == 'n') {
			options.dry_run = true;
		} else if (c != 'i' || !parse_iterations(optarg, &options.pbkdf2_iterations)) {
			return usage();
		}
	}
	if (!options.action || argc - optind != 1)
		return usage();
	if (options.key_file && !strcmp(options.key_file, "-") && !options.yes && !options.dry_run &&
	    options.action != MIGRATE_ACTION_RESUME) {
		complain("--key-file - needs --yes");
		return EXIT_USAGE;
	}
	options.device = argv[optind];
	return cmd_migrate(&options);
}

static int main_enable_root(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "mode", required_argument, NULL, 'm' },
		{ "name", required_argument, NULL, 'N' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "root-dir", required_argument, NULL, 'R' },
		{ "boot-dir", required_argument, NULL, 'B' },
		{ "prepared-header", required_argument, NULL, 'P' },
		{ "experimental", no_argument, NULL, 'e' },
		{ "offline", no_argument, NULL, 'o' },
		{ "stage", no_argument, NULL, 'S' },
		{ "no-initramfs", no_argument, NULL, 'I' },
		{ "dry-run", no_argument, NULL, 'n' },
		{ "yes", no_argument, NULL, 'y' },
		{ "pbkdf2-iterations", required_argument, NULL, 'i' },
		{}
	};
	struct root_options options = { .mode = ROOT_MODE_ANS };
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'm') {
			if (!strcmp(optarg, "ans"))
				options.mode = ROOT_MODE_ANS;
			else if (!strcmp(optarg, "sw"))
				options.mode = ROOT_MODE_SW;
			else
				return usage();
		} else if (c == 'N') {
			options.name = optarg;
		} else if (c == 'k') {
			options.key_file = optarg;
		} else if (c == 'R') {
			options.root_dir = optarg;
		} else if (c == 'B') {
			options.boot_dir = optarg;
		} else if (c == 'P') {
			options.prepared_header = optarg;
		} else if (c == 'e') {
			options.experimental = true;
		} else if (c == 'o') {
			options.offline = true;
		} else if (c == 'S') {
			options.stage_only = true;
		} else if (c == 'I') {
			options.no_initramfs = true;
		} else if (c == 'n') {
			options.dry_run = true;
		} else if (c == 'y') {
			options.yes = true;
		} else if (c != 'i' || !parse_iterations(optarg, &options.pbkdf2_iterations)) {
			return usage();
		}
	}
	if (argc - optind != 1)
		return usage();
	if (options.offline && options.stage_only) {
		complain("--offline and --stage cannot be used together");
		return EXIT_USAGE;
	}
	if (options.name && !good_name(options.name)) {
		complain("%s: not a good name for a mapping", options.name);
		return EXIT_USAGE;
	}
	if (options.key_file && !strcmp(options.key_file, "-") && !options.yes && !options.dry_run) {
		complain("--key-file - needs --yes");
		return EXIT_USAGE;
	}
	options.device = argv[optind];
	return cmd_enable_root(&options);
}

static int main_disable_root(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "name", required_argument, NULL, 'N' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "header-file", required_argument, NULL, 'H' },
		{ "root-dir", required_argument, NULL, 'R' },
		{ "boot-dir", required_argument, NULL, 'B' },
		{ "offline", no_argument, NULL, 'o' },
		{ "stage", no_argument, NULL, 'S' },
		{ "no-initramfs", no_argument, NULL, 'I' },
		{ "dry-run", no_argument, NULL, 'n' },
		{ "yes", no_argument, NULL, 'y' },
		{}
	};
	struct root_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'N')
			options.name = optarg;
		else if (c == 'k')
			options.key_file = optarg;
		else if (c == 'H')
			options.header_file = optarg;
		else if (c == 'R')
			options.root_dir = optarg;
		else if (c == 'B')
			options.boot_dir = optarg;
		else if (c == 'o')
			options.offline = true;
		else if (c == 'S')
			options.stage_only = true;
		else if (c == 'I')
			options.no_initramfs = true;
		else if (c == 'n')
			options.dry_run = true;
		else if (c == 'y')
			options.yes = true;
		else
			return usage();
	}
	if (argc - optind != 1)
		return usage();
	if (options.offline && options.stage_only) {
		complain("--offline and --stage cannot be used together");
		return EXIT_USAGE;
	}
	if (options.name && !good_name(options.name)) {
		complain("%s: not a good name for a mapping", options.name);
		return EXIT_USAGE;
	}
	if (options.key_file && !strcmp(options.key_file, "-") && !options.yes && !options.dry_run) {
		complain("--key-file - needs --yes");
		return EXIT_USAGE;
	}
	options.device = argv[optind];
	return cmd_disable_root(&options);
}

static int main_stage_exec(int argc, char **argv)
{
	static const struct option long_options[] = {
		{ "boot-dir", required_argument, NULL, 'B' },
		{ "root-dir", required_argument, NULL, 'R' },
		{ "key-file", required_argument, NULL, 'k' },
		{ "no-initramfs", no_argument, NULL, 'I' },
		{}
	};
	struct stage_options options = {};
	int c;

	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		if (c == 'B')
			options.boot_dir = optarg;
		else if (c == 'R')
			options.root_dir = optarg;
		else if (c == 'k')
			options.key_file = optarg;
		else if (c == 'I')
			options.no_initramfs = true;
		else
			return usage();
	}
	if (argc != optind)
		return usage();
	return cmd_stage_exec(&options);
}

int main(int argc, char **argv)
{
	const char *command = argc > 1 ? argv[1] : "";

	/* No core dump, and no debugger of the same user, gets the secret. */
	prctl(PR_SET_DUMPABLE, 0);
	if (!strcmp(command, "format"))
		return main_format(argc - 1, argv + 1);
	if (!strcmp(command, "open"))
		return main_open(argc - 1, argv + 1);
	if (!strcmp(command, "close") && argc == 3)
		return cmd_close(argv[2]);
	if (!strcmp(command, "status") && argc <= 3)
		return cmd_status(argv[2]);
	if (!strcmp(command, "enroll"))
		return main_enroll(argc - 1, argv + 1, false);
	if (!strcmp(command, "reseal"))
		return main_enroll(argc - 1, argv + 1, true);
	if (!strcmp(command, "unenroll"))
		return main_unenroll(argc - 1, argv + 1);
	if (!strcmp(command, "recovery-key"))
		return main_recovery_key(argc - 1, argv + 1);
	if (!strcmp(command, "policy-status") && argc <= 3)
		return cmd_policy_status(argc == 3 ? argv[2] : NULL);
	if (!strcmp(command, "lock-unseal") && argc == 2)
		return cmd_lock_unseal();
	if (!strcmp(command, "migrate"))
		return main_migrate(argc - 1, argv + 1);
	if (!strcmp(command, "enable-root"))
		return main_enable_root(argc - 1, argv + 1);
	if (!strcmp(command, "disable-root"))
		return main_disable_root(argc - 1, argv + 1);
	if (!strcmp(command, "stage-exec"))
		return main_stage_exec(argc - 1, argv + 1);
	if (!strcmp(command, "probe") && argc == 4) {
		if (!strcmp(argv[2], "create"))
			return probe_create(argv[3]);
		if (!strcmp(argv[2], "check"))
			return probe_check(argv[3]);
		if (!strcmp(argv[2], "refuse"))
			return probe_refuse(argv[3], NULL);
	}
	if (!strcmp(command, "probe") && argc == 5 && !strcmp(argv[2], "altered"))
		for (size_t i = 0; i < sizeof(probe_parts) / sizeof(*probe_parts); i++)
			if (!strcmp(argv[4], probe_parts[i]))
				return probe_refuse(argv[3], probe_parts[i]);
	if (argc == 2 && (!strcmp(command, "--help") || !strcmp(command, "help"))) {
		fputs(usage_text, stdout);
		return EXIT_SUCCESS;
	}
	return usage();
}
