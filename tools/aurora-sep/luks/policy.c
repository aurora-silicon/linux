// SPDX-License-Identifier: GPL-2.0-only
/*
 * Native SEP measured-boot policy sealing, safe non-quote TPM2 PCR aliases,
 * recovery keys, and LUKS2 verified-boot token unlock for aurora-sep-luks.
 *
 * Copyright 2026 Dj
 */

#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>
#include <json-c/json.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "common.h"
#include "header.h"
#include "kernel.h"
#include "policy.h"

#define POLICY_WAIT_STEPS	120
#define POLICY_WAIT_STEP_MS	500
#define POLICY_PIN_SALT_LEN	16U
#define RECOVERY_KEY_STR_LEN	71U	/* 8 x 8 hex + 7 hyphens */

struct bank_desc {
	uint32_t bit;
	const char *name;
	const char *alias;
	const char *pcr;
};

static const struct bank_desc bank_table[] = {
	{ SEP_POLICY_BANK_CSR_FINAL,      "csr",          "csr-final",      "-"  },
	{ SEP_POLICY_BANK_STAGE1_INFO,    "stage1",       NULL,             "0"  },
	{ SEP_POLICY_BANK_STAGE2,         "stage2",       NULL,             "0"  },
	{ SEP_POLICY_BANK_UBOOT,          "uboot",        "u-boot",         "2"  },
	{ SEP_POLICY_BANK_DTB,            "dtb",          NULL,             "9"  },
	{ SEP_POLICY_BANK_KERNEL,         "kernel",       NULL,             "4"  },
	{ SEP_POLICY_BANK_INITRAMFS,      "initramfs",    "initrd",         "9"  },
	{ SEP_POLICY_BANK_CMDLINE,        "cmdline",      NULL,             "12" },
	{ SEP_POLICY_BANK_SECBOOT_POLICY, "secboot",      "secboot-policy", "7"  },
	{ SEP_POLICY_BANK_UKI,            "uki",          NULL,             "4"  },
	{ SEP_POLICY_BANK_LOCAL_POLICY,   "local-policy", "pnon",           "7"  },
	{ SEP_POLICY_BANK_OS_UUID,        "os-uuid",      NULL,             "-"  },
};

struct parsed_policy_token {
	int token_id;
	int keyslot;
	uint64_t generation;
	uint32_t bank_mask;
	uint32_t pin_iterations;
	bool require_enforcing;
	bool has_pin;
	bool legacy_pin;
	uint8_t pin_salt[POLICY_PIN_SALT_LEN];
	uint8_t policy_digest[SEP_POLICY_DIGEST_LEN];
	bool has_digest;
	uint8_t sealed[SEP_POLICY_BLOB_MAX];
	size_t sealed_len;
};

/* ----------------------------------------------------- diagnostics & retry */

const char *policy_why(int error)
{
	switch (error) {
	case -ENODATA:
		return "no Aura SEP measured-boot handoff (or pnon digest) available";
	case -EACCES:
		return "SEP policy denied (CSR unlocked, non-enforcing boot, or wrong PIN)";
	case -EXDEV:
		return "sealed for a different OS installation UUID";
	case -ENOKEY:
		return "OS installation UUID unavailable from SEP";
	case -EKEYREJECTED:
		return "boot measurement mismatch or sealed on another Mac";
	case -EKEYREVOKED:
		return "SEP policy unseal is latched locked until reboot";
	case -ENOANO:
		return "SEP policy PIN required";
	case -EBADMSG:
		return "corrupt SEP policy record";
	case -ENOTTY:
		return "kernel /dev/sep-attest does not support measured-boot policy sealing";
	case -ENODEV:
	case -ENOENT:
		return "no /dev/sep-attest device; needs the apple_sep module";
	case -EAGAIN:
		return "the Secure Enclave is still starting";
	case -EPERM:
		return "not allowed; needs root";
	default:
		return strerror(-error);
	}
}

static int ask_policy_info(struct sep_attest_policy_info *info)
{
	int ret = -EAGAIN;

	for (int i = 0; i < POLICY_WAIT_STEPS && ret == -EAGAIN; i++) {
		if (i == 1)
			fputs("Waiting for the Secure Enclave...\n", stderr);
		if (i)
			nanosleep(&(struct timespec){
				.tv_nsec = POLICY_WAIT_STEP_MS * 1000000L }, NULL);
		ret = sep_policy_info(info);
	}
	return ret;
}

static int ask_policy_seal(struct sep_attest_policy_seal *req)
{
	int ret = -EAGAIN;

	for (int i = 0; i < POLICY_WAIT_STEPS && ret == -EAGAIN; i++) {
		if (i == 1)
			fputs("Waiting for the Secure Enclave...\n", stderr);
		if (i)
			nanosleep(&(struct timespec){
				.tv_nsec = POLICY_WAIT_STEP_MS * 1000000L }, NULL);
		ret = sep_policy_seal(req);
	}
	return ret;
}

static int ask_policy_unseal(struct sep_attest_policy_unseal *req)
{
	int ret = -EAGAIN;

	for (int i = 0; i < POLICY_WAIT_STEPS && ret == -EAGAIN; i++) {
		if (i == 1)
			fputs("Waiting for the Secure Enclave...\n", stderr);
		if (i)
			nanosleep(&(struct timespec){
				.tv_nsec = POLICY_WAIT_STEP_MS * 1000000L }, NULL);
		ret = sep_policy_unseal(req);
	}
	return ret;
}

/* ------------------------------------------- MBL & canonical policy digest */

static int mbl_event_hash(const uint8_t *entry, uint32_t seq,
			  uint32_t *type_out, uint8_t out[SEP_POLICY_DIGEST_LEN])
{
	const uint8_t *name = entry + 64;
	uint8_t msg[14 + 8 + 64 + 48];
	uint32_t entry_seq, ev_type;
	unsigned int dlen = 0;
	size_t end = 0, at;

	memcpy(&entry_seq, entry, 4);
	memcpy(&ev_type, entry + 4, 4);
	entry_seq = le32toh(entry_seq);
	ev_type = le32toh(ev_type);
	if (entry_seq != seq || ev_type < 1 || ev_type > 9)
		return -EINVAL;
	while (end < 64 && name[end] != 0) {
		if (name[end] >= 0x80)
			return -EINVAL;
		end++;
	}
	if (end == 0 || end == 64)
		return -EINVAL;
	for (size_t i = end; i < 64; i++) {
		if (name[i] != 0)
			return -EINVAL;
	}
	memcpy(msg, "AURORA-MBL-V1", 14);
	memcpy(msg + 14, entry + 4, 8);
	at = 22 + end + 1;
	memcpy(msg + 22, name, end + 1);
	memcpy(msg + at, entry + 16, 48);
	if (!EVP_Digest(msg, at + 48, out, &dlen, EVP_sha384(), NULL) ||
	    dlen != SEP_POLICY_DIGEST_LEN)
		return -EIO;
	if (type_out)
		*type_out = ev_type;
	return 0;
}

int policy_mbl_recompute_csr(const uint8_t *mbl, size_t mbl_len,
			     uint8_t out_csr[SEP_POLICY_DIGEST_LEN])
{
	uint32_t ver, count, total;
	EVP_MD_CTX *ctx;
	unsigned int dlen = 0;
	size_t n;
	int ret = -EINVAL;

	if (!mbl || mbl_len < MBL_HEADER_LEN ||
	    (mbl_len - MBL_HEADER_LEN) % MBL_ENTRY_LEN != 0 ||
	    memcmp(mbl, "AURMBL01", 8))
		return -EINVAL;
	memcpy(&ver, mbl + 8, 4);
	memcpy(&count, mbl + 12, 4);
	memcpy(&total, mbl + 20, 4);
	ver = le32toh(ver);
	count = le32toh(count);
	total = le32toh(total);
	n = (mbl_len - MBL_HEADER_LEN) / MBL_ENTRY_LEN;
	if (ver != 1 || count == 0 || count != n || total != mbl_len)
		return -EINVAL;

	ctx = EVP_MD_CTX_new();
	if (!ctx)
		return -ENOMEM;
	if (EVP_DigestInit_ex(ctx, EVP_sha384(), NULL) != 1) {
		ret = -EIO;
		goto out;
	}
	for (size_t i = 0; i < n; i++) {
		uint8_t ev[SEP_POLICY_DIGEST_LEN];

		ret = mbl_event_hash(mbl + MBL_HEADER_LEN + i * MBL_ENTRY_LEN,
				     (uint32_t)i, NULL, ev);
		if (ret)
			goto out;
		if (EVP_DigestUpdate(ctx, ev, sizeof(ev)) != 1) {
			ret = -EIO;
			goto out;
		}
	}
	if (EVP_DigestFinal_ex(ctx, out_csr, &dlen) != 1 ||
	    dlen != SEP_POLICY_DIGEST_LEN) {
		ret = -EIO;
		goto out;
	}
	ret = 0;
out:
	EVP_MD_CTX_free(ctx);
	return ret;
}

int policy_compute_digest(uint32_t bank_mask,
			  const uint8_t csr[SEP_POLICY_DIGEST_LEN],
			  const uint8_t *mbl, size_t mbl_len,
			  const uint8_t *pnon_digest,
			  const uint8_t *os_uuid,
			  uint8_t out_digest[SEP_POLICY_DIGEST_LEN])
{
	struct parsed_ev {
		uint32_t type;
		uint8_t digest[SEP_POLICY_DIGEST_LEN];
	} *parsed = NULL;
	EVP_MD_CTX *ctx = NULL;
	unsigned int dlen = 0;
	uint32_t le;
	size_t n;
	int ret = -EINVAL;

	if (!bank_mask || (bank_mask & ~SEP_POLICY_BANK_ALL))
		return -EINVAL;
	if (!mbl || mbl_len < MBL_HEADER_LEN ||
	    (mbl_len - MBL_HEADER_LEN) % MBL_ENTRY_LEN != 0)
		return -EINVAL;
	if ((bank_mask & SEP_POLICY_BANK_LOCAL_POLICY) && !pnon_digest)
		return -ENODATA;
	if ((bank_mask & SEP_POLICY_BANK_OS_UUID) && !os_uuid)
		return -ENOKEY;

	n = (mbl_len - MBL_HEADER_LEN) / MBL_ENTRY_LEN;
	if (n) {
		parsed = calloc(n, sizeof(*parsed));
		if (!parsed)
			return -ENOMEM;
		for (size_t i = 0; i < n; i++) {
			ret = mbl_event_hash(mbl + MBL_HEADER_LEN + i * MBL_ENTRY_LEN,
					     (uint32_t)i, &parsed[i].type,
					     parsed[i].digest);
			if (ret)
				goto out;
		}
	}

	ctx = EVP_MD_CTX_new();
	if (!ctx) {
		ret = -ENOMEM;
		goto out;
	}
	le = htole32(bank_mask);
	if (EVP_DigestInit_ex(ctx, EVP_sha384(), NULL) != 1 ||
	    EVP_DigestUpdate(ctx, "AURORA-SEP-POLICY-V1", 21) != 1 ||
	    EVP_DigestUpdate(ctx, &le, 4) != 1) {
		ret = -EIO;
		goto out;
	}
	for (uint32_t bit = 0; bit < 12; bit++) {
		if (!(bank_mask & (1U << bit)))
			continue;
		le = htole32(bit);
		if (EVP_DigestUpdate(ctx, &le, 4) != 1) {
			ret = -EIO;
			goto out;
		}
		if (bit == 0) {
			if (!csr) {
				ret = -EINVAL;
				goto out;
			}
			le = htole32(SEP_POLICY_DIGEST_LEN);
			if (EVP_DigestUpdate(ctx, &le, 4) != 1 ||
			    EVP_DigestUpdate(ctx, csr, SEP_POLICY_DIGEST_LEN) != 1) {
				ret = -EIO;
				goto out;
			}
		} else if (bit >= 1 && bit <= 9) {
			uint32_t count = 0;

			for (size_t i = 0; i < n; i++) {
				if (parsed[i].type == bit)
					count++;
			}
			if (!count) {
				ret = -EINVAL;
				goto out;
			}
			le = htole32(count);
			if (EVP_DigestUpdate(ctx, &le, 4) != 1) {
				ret = -EIO;
				goto out;
			}
			for (size_t i = 0; i < n; i++) {
				if (parsed[i].type == bit &&
				    EVP_DigestUpdate(ctx, parsed[i].digest,
						     SEP_POLICY_DIGEST_LEN) != 1) {
					ret = -EIO;
					goto out;
				}
			}
		} else if (bit == 10) {
			le = htole32(SEP_POLICY_DIGEST_LEN);
			if (EVP_DigestUpdate(ctx, &le, 4) != 1 ||
			    EVP_DigestUpdate(ctx, pnon_digest,
					     SEP_POLICY_DIGEST_LEN) != 1) {
				ret = -EIO;
				goto out;
			}
		} else if (bit == 11) {
			le = htole32(16);
			if (EVP_DigestUpdate(ctx, &le, 4) != 1 ||
			    EVP_DigestUpdate(ctx, os_uuid, 16) != 1) {
				ret = -EIO;
				goto out;
			}
		}
	}
	if (EVP_DigestFinal_ex(ctx, out_digest, &dlen) != 1 ||
	    dlen != SEP_POLICY_DIGEST_LEN) {
		ret = -EIO;
		goto out;
	}
	ret = 0;
out:
	EVP_MD_CTX_free(ctx);
	free(parsed);
	return ret;
}

/* ------------------------------------------- base64, hex, PIN, bank parser */

static char *b64_encode(const uint8_t *in, size_t len)
{
	char *text = malloc(4 * ((len + 2) / 3) + 1);

	if (text)
		EVP_EncodeBlock((unsigned char *)text, in, (int)len);
	return text;
}

static bool b64_decode(const char *text, uint8_t *out, size_t cap, size_t *out_len)
{
	uint8_t *raw;
	size_t len = strlen(text), pad = 0;
	int got;

	if (!len || len % 4 || (len / 4) * 3 > cap + 3)
		return false;
	while (pad < 2 && text[len - 1 - pad] == '=')
		pad++;
	if (strspn(text, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/") !=
	    len - pad)
		return false;
	raw = malloc((len / 4) * 3 + 3);
	if (!raw)
		return false;
	got = EVP_DecodeBlock(raw, (const unsigned char *)text, (int)len);
	if (got < 0 || (size_t)got < pad || (size_t)got - pad > cap) {
		free(raw);
		return false;
	}
	*out_len = (size_t)got - pad;
	memcpy(out, raw, *out_len);
	OPENSSL_cleanse(raw, (len / 4) * 3 + 3);
	free(raw);
	return true;
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out)
{
	static const char hex[] = "0123456789abcdef";

	for (size_t i = 0; i < len; i++) {
		out[i * 2] = hex[in[i] >> 4];
		out[i * 2 + 1] = hex[in[i] & 0xf];
	}
	out[len * 2] = '\0';
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool hex_to_bytes(const char *text, uint8_t *out, size_t expected_bytes)
{
	if (!text || strlen(text) != expected_bytes * 2)
		return false;
	for (size_t i = 0; i < expected_bytes; i++) {
		int hi = hex_nibble(text[i * 2]);
		int lo = hex_nibble(text[i * 2 + 1]);

		if (hi < 0 || lo < 0)
			return false;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

static void format_uuid(const uint8_t u[16], char out[37])
{
	snprintf(out, 37,
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
		 u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static void format_bank_mask(uint32_t mask, char *buf, size_t cap)
{
	size_t pos = 0;

	if (!cap)
		return;
	buf[0] = '\0';
	for (size_t i = 0; i < sizeof(bank_table) / sizeof(*bank_table); i++) {
		if (!(mask & bank_table[i].bit))
			continue;
		pos += (size_t)snprintf(buf + pos, pos < cap ? cap - pos : 0, "%s%s",
					pos ? "," : "", bank_table[i].name);
	}
	if (!pos)
		snprintf(buf, cap, "(none)");
}

static bool parse_bank_list(const char *spec, uint32_t *mask_out, uint32_t *defaults)
{
	char *copy, *tok, *save = NULL;
	uint32_t mask = 0;

	if (!spec || !*spec) {
		complain("empty --banks list");
		return false;
	}
	copy = strdup(spec);
	if (!copy)
		return false;
	for (tok = strtok_r(copy, ",+", &save); tok; tok = strtok_r(NULL, ",+", &save)) {
		bool matched = false;

		if (!strcmp(tok, "default")) {
			*defaults |= SEP_POLICY_BANK_DEFAULT;
			matched = true;
		} else if (!strcmp(tok, "boot") || !strcmp(tok, "boot-chain")) {
			mask |= SEP_POLICY_BANK_BOOT_CHAIN;
			matched = true;
		} else if (!strcmp(tok, "all")) {
			mask |= SEP_POLICY_BANK_ALL;
			matched = true;
		} else if (!strcmp(tok, "quote") || !strcmp(tok, "certify") ||
			   !strcmp(tok, "ek") || !strcmp(tok, "aik")) {
			complain("'%s' is unsupported: TPM2_Quote/Certify are excluded; use /dev/sep-attest ATTEST_OSKA_DAK_CMD + ATTEST_MBL_READ_CMD",
				 tok);
			free(copy);
			return false;
		}
		if (!matched) {
			for (size_t i = 0; i < sizeof(bank_table) / sizeof(*bank_table); i++) {
				if (!strcmp(tok, bank_table[i].name) ||
				    (bank_table[i].alias && !strcmp(tok, bank_table[i].alias))) {
					mask |= bank_table[i].bit;
					matched = true;
					break;
				}
			}
		}
		if (!matched) {
			complain("unknown SEP policy bank '%s'", tok);
			free(copy);
			return false;
		}
	}
	free(copy);
	if (!mask && !*defaults) {
		complain("empty --banks list");
		return false;
	}
	*mask_out = mask;
	return true;
}

/*
 * Safe non-quote TPM2 PCR alias translator:
 * Maps only the TPM2 PCR indices whose exact boot measurements are genuinely
 * captured by Aura's native SEP CSR measured-boot log and SEP LocalPolicy.
 * Any unsupported PCR (and all quote/attestation primitives) is rejected.
 */
static bool parse_pcr_list(const char *spec, bool has_pnon, uint32_t *mask_out)
{
	char *copy, *tok, *save = NULL;
	char bank_str[256];
	uint32_t mask = 0;

	if (!spec || !*spec) {
		complain("empty --pcrs list");
		return false;
	}
	copy = strdup(spec);
	if (!copy)
		return false;
	for (tok = strtok_r(copy, ",+", &save); tok; tok = strtok_r(NULL, ",+", &save)) {
		char *end = NULL;
		unsigned long pcr;

		if (*tok < '0' || *tok > '9') {
			complain("invalid PCR '%s' (supported safe non-quote PCRs: 0,2,4,7,9,12)",
				 tok);
			free(copy);
			return false;
		}
		errno = 0;
		pcr = strtoul(tok, &end, 10);
		if (errno || *end) {
			complain("invalid PCR '%s'", tok);
			free(copy);
			return false;
		}
		switch (pcr) {
		case 0:
			mask |= SEP_POLICY_BANK_STAGE1_INFO | SEP_POLICY_BANK_STAGE2;
			break;
		case 2:
			mask |= SEP_POLICY_BANK_UBOOT;
			break;
		case 4:
			mask |= SEP_POLICY_BANK_KERNEL | SEP_POLICY_BANK_UKI;
			break;
		case 7:
			mask |= SEP_POLICY_BANK_SECBOOT_POLICY;
			if (has_pnon)
				mask |= SEP_POLICY_BANK_LOCAL_POLICY;
			break;
		case 9:
			mask |= SEP_POLICY_BANK_DTB | SEP_POLICY_BANK_INITRAMFS;
			break;
		case 12:
			mask |= SEP_POLICY_BANK_CMDLINE;
			break;
		default:
			complain("TPM2 PCR %lu has no faithful native SEP equivalent (supported safe non-quote PCRs: 0,2,4,7,9,12; use --banks for native SEP banks)",
				 pcr);
			free(copy);
			return false;
		}
	}
	free(copy);
	if (!mask) {
		complain("empty --pcrs list");
		return false;
	}
	format_bank_mask(mask, bank_str, sizeof(bank_str));
	fprintf(stderr,
		"aurora-sep-luks: translated safe non-quote TPM2 PCRs \"%s\" -> SEP banks \"%s\"\n",
		spec, bank_str);
	*mask_out = mask;
	return true;
}

static bool read_pin_file(const char *path, struct passphrase *out)
{
	int fd;
	char buf[PIN_MAX + 3];
	ssize_t n;
	size_t total = 0;

	*out = (struct passphrase){};
	fd = !strcmp(path, "-") ? STDIN_FILENO : open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		complain("cannot open PIN file %s: %s", path, strerror(errno));
		return false;
	}
	while (total < sizeof(buf)) {
		n = read(fd, buf + total, sizeof(buf) - total);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			complain("cannot read PIN file %s: %s", path, strerror(errno));
			if (fd != STDIN_FILENO)
				close(fd);
			OPENSSL_cleanse(buf, sizeof(buf));
			return false;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	if (fd != STDIN_FILENO)
		close(fd);
	if (total && buf[total - 1] == '\n') {
		total--;
		if (total && buf[total - 1] == '\r')
			total--;
	}
	if (!total || total > PIN_MAX) {
		complain("PIN from %s must be 1..%u bytes", path, PIN_MAX);
		OPENSSL_cleanse(buf, sizeof(buf));
		return false;
	}
	out->bytes = crypt_safe_alloc(total + 1);
	if (!out->bytes) {
		OPENSSL_cleanse(buf, sizeof(buf));
		return false;
	}
	memcpy(out->bytes, buf, total);
	out->bytes[total] = '\0';
	out->len = total;
	OPENSSL_cleanse(buf, sizeof(buf));
	return true;
}

/* Keep the keyslot key out of the ioctl. Only send a separate PIN authenticator. */
static bool derive_pin_keys(const struct passphrase *pin, const uint8_t *salt,
			    uint32_t iterations, uint8_t *pin_key, uint8_t *auth)
{
	static const uint8_t domain[] = "AURORA-SEP-LUKS-PIN-AUTH-V2";

	if (!pin || !pin->bytes || !pin->len || iterations < 1000 || iterations > INT_MAX)
		return false;
	if (PKCS5_PBKDF2_HMAC(pin->bytes, (int)pin->len, salt, POLICY_PIN_SALT_LEN,
			      (int)iterations, EVP_sha256(), SEP_POLICY_PIN_AUTH_LEN,
			      pin_key) != 1)
		return false;
	return HMAC(EVP_sha256(), pin_key, SEP_POLICY_PIN_AUTH_LEN,
		    domain, sizeof(domain), auth, NULL) != NULL;
}

/* Both enrollment and unlock use this exact passphrase construction. */
static char *slot_passphrase(const uint8_t *secret, const uint8_t *pin_key)
{
	static const uint8_t domain[] = "AURORA-SEP-LUKS-KEYSLOT-V2";
	uint8_t msg[sizeof(domain) + POLICY_SECRET_BYTES];
	uint8_t derived[POLICY_SECRET_BYTES];
	char *hex = crypt_safe_alloc(POLICY_SECRET_BYTES * 2 + 1);

	if (!hex)
		return NULL;
	if (!pin_key) {
		bytes_to_hex(secret, POLICY_SECRET_BYTES, hex);
		return hex;
	}
	memcpy(msg, domain, sizeof(domain));
	memcpy(msg + sizeof(domain), secret, POLICY_SECRET_BYTES);
	if (HMAC(EVP_sha256(), pin_key, SEP_POLICY_PIN_AUTH_LEN,
		 msg, sizeof(msg), derived, NULL)) {
		bytes_to_hex(derived, sizeof(derived), hex);
	} else {
		crypt_safe_free(hex);
		hex = NULL;
	}
	OPENSSL_cleanse(derived, sizeof(derived));
	OPENSSL_cleanse(msg, sizeof(msg));
	return hex;
}

/* ----------------------------------------------------- JSON token helpers */

static struct json_object *jmember(struct json_object *parent, const char *name,
				   enum json_type type)
{
	struct json_object *found;

	if (!parent || !json_object_object_get_ex(parent, name, &found) ||
	    !json_object_is_type(found, type))
		return NULL;
	return found;
}

static bool parse_first_keyslot(struct json_object *root, int *slot_out)
{
	struct json_object *ks = jmember(root, "keyslots", json_type_array);
	struct json_object *item;
	const char *text;
	char *end = NULL;
	long val;

	if (!ks || json_object_array_length(ks) != 1)
		return false;
	item = json_object_array_get_idx(ks, 0);
	if (!item || !json_object_is_type(item, json_type_string))
		return false;
	text = json_object_get_string(item);
	if (!text || *text < '0' || *text > '9')
		return false;
	errno = 0;
	val = strtol(text, &end, 10);
	if (errno || *end || val < 0 || val > 64)
		return false;
	*slot_out = (int)val;
	return true;
}

static bool parse_verified_token_json(int token_id, const char *json_str,
				      struct parsed_policy_token *out)
{
	struct json_object *root, *jtype, *jver, *jmask, *jsealed, *jflag, *jdig;
	const char *s;

	memset(out, 0, sizeof(*out));
	out->token_id = token_id;
	root = json_tokener_parse(json_str);
	if (!root)
		return false;
	jtype = jmember(root, "type", json_type_string);
	if (!jtype || strcmp(json_object_get_string(jtype), POLICY_TOKEN))
		goto fail;
	jver = jmember(root, "version", json_type_int);
	jmask = jmember(root, "bank_mask", json_type_int);
	jsealed = jmember(root, "sealed", json_type_string);
	if (!jver || !jmask || !jsealed || !parse_first_keyslot(root, &out->keyslot))
		goto fail;
	out->bank_mask = (uint32_t)json_object_get_int64(jmask);
	if (!out->bank_mask || (out->bank_mask & ~SEP_POLICY_BANK_ALL))
		goto fail;
	if (!b64_decode(json_object_get_string(jsealed), out->sealed,
			sizeof(out->sealed), &out->sealed_len) ||
	    !out->sealed_len)
		goto fail;

	jflag = jmember(root, "require_enforcing", json_type_boolean);
	out->require_enforcing = jflag && json_object_get_boolean(jflag);

	jflag = jmember(root, "pin", json_type_boolean);
	if (!jflag)
		goto fail;
	out->has_pin = json_object_get_boolean(jflag);
	if (json_object_get_int(jver) == POLICY_TOKEN_VERSION)
		out->legacy_pin = out->has_pin;
	else if (json_object_get_int(jver) != POLICY_PIN_VERSION || !out->has_pin)
		goto fail;
	if (out->has_pin) {
		struct json_object *jsalt = jmember(root, "pin_salt", json_type_string);
		struct json_object *jiter = jmember(root, "pin_iterations", json_type_int);
		size_t slen = 0;

		if (!jsalt || !jiter ||
		    !b64_decode(json_object_get_string(jsalt), out->pin_salt,
				sizeof(out->pin_salt), &slen) ||
		    slen != POLICY_PIN_SALT_LEN)
			goto fail;
		if (json_object_get_int64(jiter) < 1000 || json_object_get_int64(jiter) > INT_MAX)
			goto fail;
		out->pin_iterations = (uint32_t)json_object_get_int64(jiter);
	}

	jdig = jmember(root, "policy_digest", json_type_string);
	if (jdig) {
		s = json_object_get_string(jdig);
		if (hex_to_bytes(s, out->policy_digest, SEP_POLICY_DIGEST_LEN))
			out->has_digest = true;
	}
	{
		struct json_object *jgen = NULL;

		if (json_object_object_get_ex(root, "generation", &jgen)) {
			int64_t gen;

			if (!json_object_is_type(jgen, json_type_int))
				goto fail;
			gen = json_object_get_int64(jgen);
			if (gen < 0)
				goto fail;
			out->generation = (uint64_t)gen;
		}
	}
	json_object_put(root);
	return true;
fail:
	json_object_put(root);
	return false;
}

int policy_token_count(struct crypt_device *cd)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);
	int count = 0;

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct parsed_policy_token tok;

		if (crypt_token_json_get(cd, id, &json) < 0 || !json)
			continue;
		if (parse_verified_token_json(id, json, &tok))
			count++;
	}
	return count;
}

bool policy_has_verified_tokens(struct crypt_device *cd)
{
	return policy_token_count(cd) > 0;
}

static int active_keyslot_count(struct crypt_device *cd)
{
	int max_slots = crypt_keyslot_max(CRYPT_LUKS2);
	int count = 0;

	for (int i = 0; i < max_slots; i++) {
		if (crypt_keyslot_status(cd, i) >= CRYPT_SLOT_ACTIVE)
			count++;
	}
	return count;
}

static bool keyslot_referenced_by_other_token(struct crypt_device *cd,
					      int slot, int ignore_token_id)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct json_object *root, *ks;

		if (id == ignore_token_id)
			continue;
		if (crypt_token_json_get(cd, id, &json) < 0 || !json)
			continue;
		root = json_tokener_parse(json);
		if (!root)
			continue;
		ks = jmember(root, "keyslots", json_type_array);
		if (ks) {
			for (size_t i = 0; i < json_object_array_length(ks); i++) {
				struct json_object *it = json_object_array_get_idx(ks, i);

				if (it && json_object_is_type(it, json_type_string) &&
				    atoi(json_object_get_string(it)) == slot) {
					json_object_put(root);
					return true;
				}
			}
		}
		json_object_put(root);
	}
	return false;
}

/* ------------------------------------------- verified-boot token unlock */

static int unlock_policy_token(struct crypt_device *cd, const struct parsed_policy_token *tok,
			       const struct passphrase *pin, uint8_t *vk, size_t *vk_len)
{
	struct sep_attest_policy_unseal *req;
	struct crypt_keyslot_context *ctx = NULL;
	uint8_t pin_key[SEP_POLICY_PIN_AUTH_LEN] = {};
	char *hex = NULL;
	int ret = -EIO;

	if (tok->legacy_pin) {
		complain("old PIN token %d needs reenrollment with a recovery key or passphrase",
			 tok->token_id);
		return -EOPNOTSUPP;
	}
	req = crypt_safe_alloc(sizeof(*req));
	if (!req)
		return -ENOMEM;
	memset(req, 0, sizeof(*req));
	req->sealed_len = (uint32_t)tok->sealed_len;
	memcpy(req->sealed, tok->sealed, tok->sealed_len);
	if (tok->has_pin && pin) {
		req->flags = SEP_POLICY_FLAG_PIN_AUTH;
		if (!derive_pin_keys(pin, tok->pin_salt, tok->pin_iterations,
				     pin_key, req->pin_auth))
			goto out;
	}
	ret = ask_policy_unseal(req);
	if (ret)
		goto out;
	if (req->secret_len != POLICY_SECRET_BYTES || req->bank_mask != tok->bank_mask ||
	    !!(req->policy_flags & SEP_POLICY_FLAG_REQUIRE_ENFORCING) != tok->require_enforcing ||
	    !!(req->policy_flags & SEP_POLICY_FLAG_PIN_AUTH) != tok->has_pin) {
		ret = -EBADMSG;
		goto out;
	}
	if (tok->has_pin && !pin) {
		ret = -ENOANO;
		goto out;
	}
	hex = slot_passphrase(req->secret, tok->has_pin ? pin_key : NULL);
	if (!hex) {
		ret = -EIO;
		goto out;
	}
	ret = crypt_keyslot_context_init_by_passphrase(cd, hex, POLICY_SECRET_BYTES * 2, &ctx);
	if (!ret) {
		ret = crypt_volume_key_get_by_keyslot_context(cd, tok->keyslot, (char *)vk,
							      vk_len, ctx);
		crypt_keyslot_context_free(ctx);
		if (ret >= 0)
			ret = 0;
	}
out:
	OPENSSL_cleanse(pin_key, sizeof(pin_key));
	crypt_safe_free(hex);
	crypt_safe_free(req);
	return ret;
}

int policy_try_unlock_volume_key(struct crypt_device *cd, const char *pin_file,
				 bool no_prompt, uint8_t *vk, size_t *vk_len)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);
	struct passphrase pin = {};
	size_t cap = *vk_len;
	int ret = -ENOENT;
	bool saw_pin_required = false;

	if (pin_file && !read_pin_file(pin_file, &pin))
		return -EACCES;

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct parsed_policy_token tok;

		if (crypt_token_json_get(cd, id, &json) < 0 || !json ||
		    !parse_verified_token_json(id, json, &tok) ||
		    crypt_keyslot_status(cd, tok.keyslot) < CRYPT_SLOT_ACTIVE)
			continue;
		*vk_len = cap;
		ret = unlock_policy_token(cd, &tok, pin_file ? &pin : NULL, vk, vk_len);
		/* Only prompt after the kernel has checked the boot policy. */
		if (ret == -ENOANO && tok.has_pin && !pin_file && !no_prompt) {
			for (int tries = 0; tries < 3; tries++) {
				struct passphrase entered = {};

				if (!prompt_passphrase("SEP Policy PIN: ", PIN_MAX, &entered)) {
					crypt_safe_free(entered.bytes);
					break;
				}
				*vk_len = cap;
				ret = unlock_policy_token(cd, &tok, &entered, vk, vk_len);
				crypt_safe_free(entered.bytes);
				if (ret != -EACCES)
					break;
				complain("wrong SEP policy PIN");
			}
		}
		if (ret == -ENOANO)
			saw_pin_required = true;
		if (!ret || ret == -EKEYREVOKED)
			break;
	}
	/* Preserve PIN-required if a matching PIN token preceded stale tokens. */
	if (ret && ret != -EKEYREVOKED && saw_pin_required)
		ret = -ENOANO;
	crypt_safe_free(pin.bytes);
	if (ret)
		complain("SEP verified-boot policy unlock refused: %s", policy_why(ret));
	return ret;
}

/* ------------------------------------------- MBL prediction for reseal */

static bool sha384_file_or_hex(const char *arg, bool is_string,
			       uint8_t out[SEP_POLICY_DIGEST_LEN])
{
	EVP_MD_CTX *ctx;
	unsigned int dlen = 0;
	uint8_t buf[16384];
	int fd;
	ssize_t n;

	if (!strncmp(arg, "sha384:", 7)) {
		if (!hex_to_bytes(arg + 7, out, SEP_POLICY_DIGEST_LEN)) {
			complain("invalid sha384 hex digest '%s'", arg);
			return false;
		}
		return true;
	}
	if (is_string) {
		if (!EVP_Digest(arg, strlen(arg), out, &dlen, EVP_sha384(), NULL) ||
		    dlen != SEP_POLICY_DIGEST_LEN) {
			complain("SHA-384 failed");
			return false;
		}
		return true;
	}
	fd = open(arg, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		complain("cannot open %s: %s", arg, strerror(errno));
		return false;
	}
	ctx = EVP_MD_CTX_new();
	if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha384(), NULL) != 1) {
		EVP_MD_CTX_free(ctx);
		close(fd);
		complain("SHA-384 init failed");
		return false;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		if (EVP_DigestUpdate(ctx, buf, (size_t)n) != 1) {
			EVP_MD_CTX_free(ctx);
			close(fd);
			complain("SHA-384 update failed");
			return false;
		}
	}
	close(fd);
	if (n < 0 || EVP_DigestFinal_ex(ctx, out, &dlen) != 1 ||
	    dlen != SEP_POLICY_DIGEST_LEN) {
		EVP_MD_CTX_free(ctx);
		complain("cannot hash %s", arg);
		return false;
	}
	EVP_MD_CTX_free(ctx);
	return true;
}

/* Stage 2 can call a payload "kernel" even when that payload is U-Boot. */
static bool measured_linux(const uint8_t *mbl, size_t len)
{
	bool found = false;

	for (size_t off = MBL_HEADER_LEN; off + MBL_ENTRY_LEN <= len; off += MBL_ENTRY_LEN) {
		const char *name = (const char *)mbl + off + 64;
		uint32_t type;

		memcpy(&type, mbl + off + 4, sizeof(type));
		if (le32toh(type) != 5)
			continue;
		if (found || (strncmp(name, "esp-kernel", 64) && strncmp(name, "linux", 64) &&
			      strncmp(name, "vmlinuz", 64) && strncmp(name, "vmlinuz-", 8)))
			return false;
		found = true;
	}
	return found;
}

static int predict_policy(const struct policy_enroll_options *options,
			  const struct sep_attest_policy_info *info,
			  const uint8_t *mbl, size_t mbl_len,
			  struct sep_attest_policy_seal *seal)
{
	const struct {
		const char *arg;
		uint32_t type;
		const char *name;
	} overrides[] = {
		{ options->predict_dtb,       4, "dtb" },
		{ options->predict_kernel,    5, "kernel" },
		{ options->predict_initramfs, 6, "initramfs" },
		{ options->predict_cmdline,   7, "cmdline" },
		{ options->predict_uki,       9, "uki" },
	};
	uint8_t csr[SEP_POLICY_DIGEST_LEN];
	uint8_t *pred = malloc(mbl_len);
	int ret = -EINVAL;

	if (!pred)
		return -ENOMEM;
	memcpy(pred, mbl, mbl_len);
	for (size_t i = 0; i < sizeof(overrides) / sizeof(*overrides); i++) {
		uint32_t bit = 1U << overrides[i].type;
		const char *name = overrides[i].name;
		uint8_t *entry = NULL;

		if (!overrides[i].arg)
			continue;
		if (!(info->available_banks & bit)) {
			complain("--predict-%s: this boot did not measure %s", name, name);
			goto out;
		}
		if (!(seal->bank_mask & (bit | SEP_POLICY_BANK_CSR_FINAL))) {
			complain("--predict-%s: policy does not cover %s", name, name);
			goto out;
		}
		if ((info->available_banks & SEP_POLICY_BANK_KERNEL) &&
		    !measured_linux(mbl, mbl_len) && bit != SEP_POLICY_BANK_UKI) {
			complain("--predict-%s: cannot identify Linux, payload may be U-Boot",
				 name);
			goto out;
		}
		/* A prediction replaces exactly one measured digest, never adds an event. */
		for (size_t off = MBL_HEADER_LEN; off + MBL_ENTRY_LEN <= mbl_len;
		     off += MBL_ENTRY_LEN) {
			uint32_t type;

			memcpy(&type, pred + off + 4, sizeof(type));
			if (le32toh(type) != overrides[i].type)
				continue;
			if (entry) {
				complain("--predict-%s: multiple matching events", name);
				goto out;
			}
			entry = pred + off;
		}
		if (!entry || !sha384_file_or_hex(overrides[i].arg, bit == SEP_POLICY_BANK_CMDLINE,
						  entry + 16))
			goto out;
	}
	ret = policy_mbl_recompute_csr(pred, mbl_len, csr);
	if (!ret)
		ret = policy_compute_digest(seal->bank_mask, csr, pred, mbl_len,
					    info->has_pnon_digest ? info->pnon_digest : NULL,
					    info->has_os_uuid ? info->os_uuid : NULL,
					    seal->policy_digest);
out:
	free(pred);
	return ret;
}

static bool has_predictions(const struct policy_enroll_options *o)
{
	return o->predict_kernel || o->predict_initramfs || o->predict_dtb ||
	       o->predict_uki || o->predict_cmdline;
}

/* ------------------------------------------- LUKS2 volume open/detect */

static int open_luks_device(const char *device, int mode, int *fd_out,
			    struct crypt_device **cd_out, bool *is_ans_out,
			    size_t *vk_size_out)
{
	struct apple_sep_ans_key *ans_key = calloc(1, sizeof(*ans_key));
	struct crypt_device *cd = NULL;
	struct volume ans_vol;
	struct sw_volume sw_vol;
	struct disk disk;
	int fd = -1, ret = -ENOMEM;

	*fd_out = -1;
	*cd_out = NULL;
	*is_ans_out = false;
	*vk_size_out = 0;

	if (!ans_key)
		return -ENOMEM;
	fd = open_disk_shared(device, mode, &disk);
	if (fd < 0) {
		ret = -EIO;
		goto out;
	}
	if (crypt_init(&cd, fd_path(fd).text) || crypt_load(cd, CRYPT_LUKS2, NULL)) {
		complain("%s: not a LUKS2 volume", device);
		ret = -EINVAL;
		goto out;
	}
	ret = header_read(cd, &ans_vol, ans_key);
	if (!ret) {
		*is_ans_out = true;
		*vk_size_out = APPLE_SEP_ANS_SECRET_SIZE;
	} else if (ret == -ENOENT) {
		ret = header_read_sw(cd, &sw_vol);
		if (ret) {
			complain_header(device, ret);
			goto out;
		}
		*is_ans_out = false;
		*vk_size_out = sw_vol.key_size;
	} else {
		complain_header(device, ret);
		goto out;
	}
	*fd_out = fd;
	*cd_out = cd;
	fd = -1;
	cd = NULL;
	ret = 0;
out:
	free(ans_key);
	crypt_free(cd);
	if (fd >= 0)
		close(fd);
	return ret;
}

/* ------------------------------------------- recovery key helper */

static int add_recovery_key_slot(struct crypt_device *cd, const uint8_t *vk,
				 size_t vk_len, uint32_t pbkdf2_iterations,
				 int *slot_out, int *token_out,
				 char key_str_out[RECOVERY_KEY_STR_LEN + 1])
{
	uint8_t raw[32];
	char hex[65];
	struct json_object *token = NULL, *ks = NULL;
	char slot_buf[16];
	const char *json;
	int slot, tid, ret = -EIO;

	if (getrandom(raw, sizeof(raw), 0) != sizeof(raw)) {
		complain("no random numbers: %s", strerror(errno));
		return -EIO;
	}
	bytes_to_hex(raw, sizeof(raw), hex);
	OPENSSL_cleanse(raw, sizeof(raw));

	for (int g = 0; g < 8; g++) {
		memcpy(key_str_out + g * 9, hex + g * 8, 8);
		if (g < 7)
			key_str_out[g * 9 + 8] = '-';
	}
	key_str_out[RECOVERY_KEY_STR_LEN] = '\0';
	OPENSSL_cleanse(hex, sizeof(hex));

	if (pbkdf2_iterations) {
		const struct crypt_pbkdf_type pbkdf2 = {
			.type = CRYPT_KDF_PBKDF2,
			.hash = "sha256",
			.iterations = pbkdf2_iterations,
			.flags = CRYPT_PBKDF_NO_BENCHMARK,
		};

		if (crypt_set_pbkdf_type(cd, &pbkdf2)) {
			complain("cannot set PBKDF2 parameters for recovery keyslot");
			goto out;
		}
	}

	slot = crypt_keyslot_add_by_volume_key(cd, CRYPT_ANY_SLOT, (const char *)vk,
					       vk_len, key_str_out, RECOVERY_KEY_STR_LEN);
	if (slot < 0) {
		complain("cannot add recovery keyslot: %s", strerror(-slot));
		ret = slot;
		goto out;
	}
	token = json_object_new_object();
	ks = json_object_new_array();
	if (!token || !ks) {
		crypt_keyslot_destroy(cd, slot);
		ret = -ENOMEM;
		goto out;
	}
	snprintf(slot_buf, sizeof(slot_buf), "%d", slot);
	json_object_array_add(ks, json_object_new_string(slot_buf));
	json_object_object_add(token, "type", json_object_new_string(RECOVERY_TOKEN));
	json_object_object_add(token, "keyslots", ks);
	ks = NULL;
	json_object_object_add(token, "version", json_object_new_int(POLICY_TOKEN_VERSION));
	json = json_object_to_json_string_ext(token, JSON_C_TO_STRING_PLAIN |
					      JSON_C_TO_STRING_NOSLASHESCAPE);
	tid = crypt_token_json_set(cd, CRYPT_ANY_TOKEN, json);
	if (tid < 0) {
		crypt_keyslot_destroy(cd, slot);
		complain("cannot store recovery token: %s", strerror(-tid));
		ret = tid;
		goto out;
	}
	*slot_out = slot;
	*token_out = tid;
	ret = 0;
out:
	json_object_put(ks);
	json_object_put(token);
	return ret;
}

/* ------------------------------------------- enroll / reseal */

static bool find_latest_policy(struct crypt_device *cd, struct parsed_policy_token *latest)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);
	bool found = false;

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct parsed_policy_token tok;

		if (crypt_token_json_get(cd, id, &json) < 0 || !json ||
		    !parse_verified_token_json(id, json, &tok))
			continue;
		if (!found || tok.generation > latest->generation ||
		    (tok.generation == latest->generation && tok.token_id > latest->token_id)) {
			*latest = tok;
			found = true;
		}
	}
	return found;
}

static uint64_t next_policy_generation(struct crypt_device *cd)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);
	uint64_t best = 0;

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct parsed_policy_token tok;

		if (crypt_token_json_get(cd, id, &json) < 0 || !json)
			continue;
		if (parse_verified_token_json(id, json, &tok) && tok.generation > best)
			best = tok.generation;
	}
	return best < (uint64_t)INT64_MAX ? best + 1 : (uint64_t)INT64_MAX;
}

static bool token_matches_live(const struct parsed_policy_token *tok,
			       const struct sep_attest_policy_info *info,
			       const uint8_t *mbl, size_t mbl_len,
			       char *reason, size_t reason_cap)
{
	uint8_t live_digest[SEP_POLICY_DIGEST_LEN];
	int ret;

	if (!info->handoff_locked) {
		snprintf(reason, reason_cap, "CSR unlocked or handoff inactive");
		return false;
	}
	if (tok->legacy_pin) {
		snprintf(reason, reason_cap, "old PIN token needs reenrollment");
		return false;
	}
	if (tok->bank_mask & ~info->available_banks) {
		snprintf(reason, reason_cap, "required banks not measured by this boot");
		return false;
	}
	if (tok->require_enforcing && !info->enforcing_chain) {
		snprintf(reason, reason_cap, "boot chain is not enforcing");
		return false;
	}
	if (!tok->has_digest) {
		snprintf(reason, reason_cap, "missing policy_digest metadata");
		return false;
	}
	ret = policy_compute_digest(tok->bank_mask, info->csr_digest, mbl, mbl_len,
				    info->has_pnon_digest ? info->pnon_digest : NULL,
				    info->has_os_uuid ? info->os_uuid : NULL,
				    live_digest);
	if (ret) {
		snprintf(reason, reason_cap, "%s", policy_why(ret));
		return false;
	}
	if (CRYPTO_memcmp(live_digest, tok->policy_digest, SEP_POLICY_DIGEST_LEN)) {
		snprintf(reason, reason_cap, "policy digest mismatch");
		return false;
	}
	snprintf(reason, reason_cap, "matches live boot");
	return true;
}

static int prune_stale_tokens(struct crypt_device *cd, int keep_token_id,
			      const struct sep_attest_policy_info *info,
			      const uint8_t *mbl, size_t mbl_len)
{
	int max_tok = crypt_token_max(CRYPT_LUKS2);
	int pruned = 0;

	for (int id = 0; id < max_tok; id++) {
		const char *json = NULL;
		struct parsed_policy_token tok;
		char reason[128];

		if (id == keep_token_id)
			continue;
		if (crypt_token_json_get(cd, id, &json) < 0 || !json)
			continue;
		if (!parse_verified_token_json(id, json, &tok))
			continue;
		if (token_matches_live(&tok, info, mbl, mbl_len, reason, sizeof(reason)))
			continue;
		if (!keyslot_referenced_by_other_token(cd, tok.keyslot, id) &&
		    crypt_keyslot_status(cd, tok.keyslot) >= CRYPT_SLOT_ACTIVE &&
		    active_keyslot_count(cd) <= 1) {
			complain("keeping stale token %d (last active keyslot)", id);
			continue;
		}
		if (crypt_token_json_set(cd, id, NULL) < 0)
			continue;
		if (!keyslot_referenced_by_other_token(cd, tok.keyslot, id) &&
		    crypt_keyslot_status(cd, tok.keyslot) >= CRYPT_SLOT_ACTIVE)
			crypt_keyslot_destroy(cd, tok.keyslot);
		pruned++;
	}
	return pruned;
}

static int build_and_store_verified_token(struct crypt_device *cd, int slot,
					  const struct sep_attest_policy_seal *seal,
					  bool require_enforcing, bool has_pin,
					  const uint8_t pin_salt[POLICY_PIN_SALT_LEN],
					  int *token_id_out)
{
	struct json_object *token = json_object_new_object();
	struct json_object *ks = json_object_new_array();
	struct json_object *banks = json_object_new_array();
	char *sealed_b64 = b64_encode(seal->sealed, seal->sealed_len);
	char *salt_b64 = has_pin ? b64_encode(pin_salt, POLICY_PIN_SALT_LEN) : NULL;
	uint64_t generation = next_policy_generation(cd);
	int version = has_pin ? POLICY_PIN_VERSION : POLICY_TOKEN_VERSION;
	char digest_hex[SEP_POLICY_DIGEST_LEN * 2 + 1];
	char slot_buf[16];
	const char *json;
	int tid = -ENOMEM;

	if (!token || !ks || !banks || !sealed_b64 || (has_pin && !salt_b64))
		goto out;
	snprintf(slot_buf, sizeof(slot_buf), "%d", slot);
	json_object_array_add(ks, json_object_new_string(slot_buf));
	for (size_t i = 0; i < sizeof(bank_table) / sizeof(*bank_table); i++) {
		if (seal->bank_mask & bank_table[i].bit)
			json_object_array_add(banks, json_object_new_string(bank_table[i].name));
	}
	bytes_to_hex(seal->policy_digest, SEP_POLICY_DIGEST_LEN, digest_hex);

	json_object_object_add(token, "type", json_object_new_string(POLICY_TOKEN));
	json_object_object_add(token, "keyslots", ks);
	ks = NULL;
	json_object_object_add(token, "version", json_object_new_int(version));
	json_object_object_add(token, "generation", json_object_new_int64((int64_t)generation));
	json_object_object_add(token, "bank_mask", json_object_new_int64(seal->bank_mask));
	json_object_object_add(token, "banks", banks);
	banks = NULL;
	json_object_object_add(token, "require_enforcing",
			       json_object_new_boolean(require_enforcing));
	json_object_object_add(token, "pin", json_object_new_boolean(has_pin));
	if (has_pin) {
		json_object_object_add(token, "pin_salt", json_object_new_string(salt_b64));
		json_object_object_add(token, "pin_iterations",
				       json_object_new_int64(POLICY_PIN_ITERATIONS));
	}
	json_object_object_add(token, "policy_digest", json_object_new_string(digest_hex));
	json_object_object_add(token, "sealed", json_object_new_string(sealed_b64));

	json = json_object_to_json_string_ext(token, JSON_C_TO_STRING_PLAIN |
					      JSON_C_TO_STRING_NOSLASHESCAPE);
	tid = crypt_token_json_set(cd, CRYPT_ANY_TOKEN, json);
	if (tid >= 0)
		*token_id_out = tid;
out:
	free(salt_b64);
	free(sealed_b64);
	json_object_put(banks);
	json_object_put(ks);
	json_object_put(token);
	return tid < 0 ? tid : 0;
}

int cmd_enroll(const struct policy_enroll_options *options)
{
	struct sep_attest_policy_info info;
	struct sep_attest_policy_seal *seal = crypt_safe_alloc(sizeof(*seal));
	struct crypt_device *cd = NULL;
	uint8_t *vk = NULL, *mbl = NULL;
	char *hex_pass = NULL;
	struct passphrase pin = {};
	uint8_t pin_salt[POLICY_PIN_SALT_LEN] = {};
	uint8_t pin_key[SEP_POLICY_PIN_AUTH_LEN] = {};
	struct parsed_policy_token inherited = {};
	size_t vk_size = 0, vk_len = 0, mbl_len = 0;
	uint32_t bank_mask = 0, defaults = 0;
	bool preserve_pin, unseal_locked = false;
	bool is_ans = false, require_enforcing = options->require_enforcing;
	bool want_pin = options->pin_prompt || options->pin_file;
	bool predicted = has_predictions(options);
	int fd = -1, slot = -1, token_id = -1, ret, status = EXIT_FAILURE;
	char bank_str[256], digest_hex[SEP_POLICY_DIGEST_LEN * 2 + 1];

	if (!seal)
		goto out;
	memset(seal, 0, sizeof(*seal));

	ret = ask_policy_info(&info);
	if (ret) {
		complain("cannot query SEP measured-boot policy: %s", policy_why(ret));
		status = EXIT_ENCLAVE;
		goto out;
	}
	if (!info.handoff_locked) {
		complain("cannot seal policy: Aura SEP CSR handoff is missing or unlocked");
		status = EXIT_ENCLAVE;
		goto out;
	}
	if (predicted || options->prune_stale || (info.available_banks & SEP_POLICY_BANK_KERNEL)) {
		mbl = malloc(MBL_MAX_LEN);
		if (!mbl)
			goto out;
		ret = sep_attest_mbl_read(mbl, MBL_MAX_LEN, &mbl_len);
		if (ret) {
			complain("cannot read Aura measured boot log: %s", policy_why(ret));
			status = EXIT_ENCLAVE;
			goto out;
		}
	}

	ret = open_luks_device(options->device, O_RDWR, &fd, &cd, &is_ans, &vk_size);
	if (ret)
		goto out;

	if (options->reseal && !find_latest_policy(cd, &inherited)) {
		complain("no SEP policy to inherit; use enroll");
		goto out;
	}
	require_enforcing |= inherited.require_enforcing;
	preserve_pin = inherited.has_pin && !options->drop_pin;
	want_pin |= preserve_pin;

	if (!options->banks_spec && !options->pcrs_spec) {
		if (options->reseal)
			bank_mask = inherited.bank_mask;
		else
			defaults = SEP_POLICY_BANK_DEFAULT | SEP_POLICY_BANK_LOCAL_POLICY;
	} else {
		uint32_t pcr_mask = 0;

		if (options->banks_spec &&
		    !parse_bank_list(options->banks_spec, &bank_mask, &defaults)) {
			status = EXIT_USAGE;
			goto out;
		}
		if (options->pcrs_spec &&
		    !parse_pcr_list(options->pcrs_spec, info.has_pnon_digest, &pcr_mask)) {
			status = EXIT_USAGE;
			goto out;
		}
		bank_mask |= pcr_mask;
	}

	/* Explicit requests and inherited policies must never be weakened. */
	if (bank_mask & ~info.available_banks) {
		format_bank_mask(bank_mask & ~info.available_banks, bank_str, sizeof(bank_str));
		complain("required banks not measured by this boot: %s", bank_str);
		status = EXIT_ENCLAVE;
		goto out;
	}
	if (defaults & ~info.available_banks) {
		format_bank_mask(defaults & ~info.available_banks, bank_str, sizeof(bank_str));
		complain("warning: not measured by this boot and not protected: %s", bank_str);
	}
	bank_mask |= defaults & info.available_banks;
	if (!bank_mask) {
		complain("no selected policy banks are available");
		status = EXIT_ENCLAVE;
		goto out;
	}
	if ((bank_mask & SEP_POLICY_BANK_KERNEL) && !measured_linux(mbl, mbl_len))
		complain("warning: kernel may measure U-Boot only, leaving Linux unprotected");

	seal->bank_mask = bank_mask;
	seal->secret_len = POLICY_SECRET_BYTES;
	seal->flags = SEP_POLICY_FLAG_GEN_RANDOM;
	if (require_enforcing)
		seal->flags |= SEP_POLICY_FLAG_REQUIRE_ENFORCING;
	if (want_pin)
		seal->flags |= SEP_POLICY_FLAG_PIN_AUTH;
	if (predicted) {
		ret = predict_policy(options, &info, mbl, mbl_len, seal);
		if (ret) {
			complain("cannot compute predicted SEP policy digest: %s", policy_why(ret));
			status = EXIT_ENCLAVE;
			goto out;
		}
		seal->flags |= SEP_POLICY_FLAG_EXPLICIT_DIGEST;
	}

	if (sep_policy_unseal_locked(&unseal_locked))
		unseal_locked = false;

	if (want_pin) {
		if (options->pin_file) {
			if (!read_pin_file(options->pin_file, &pin))
				goto out;
		} else if (preserve_pin && !unseal_locked) {
			if (!prompt_passphrase("SEP Policy PIN: ", PIN_MAX, &pin)) {
				complain("PIN required for reseal, use --pin-file or --drop-pin");
				status = EXIT_ENCLAVE;
				goto out;
			}
		} else {
			struct passphrase again = {};
			bool same;

			if (!prompt_passphrase("New SEP Policy PIN: ", PIN_MAX, &pin)) {
				if (preserve_pin) {
					complain("PIN required for reseal, use --pin-file or --drop-pin");
					status = EXIT_ENCLAVE;
				}
				goto out;
			}
			same = prompt_passphrase("Again: ", PIN_MAX, &again) &&
			       again.len == pin.len &&
			       !memcmp(again.bytes, pin.bytes, pin.len);
			crypt_safe_free(again.bytes);
			if (!same) {
				complain("the PINs differ");
				goto out;
			}
		}
		if (getrandom(pin_salt, sizeof(pin_salt), 0) != sizeof(pin_salt) ||
		    !derive_pin_keys(&pin, pin_salt, POLICY_PIN_ITERATIONS,
				     pin_key, seal->pin_auth)) {
			complain("cannot derive SEP policy PIN key");
			goto out;
		}
	}

	vk = crypt_safe_alloc(vk_size);
	if (!vk)
		goto out;
	vk_len = vk_size;
	/*
	 * While unseal is still open, verify the inherited PIN against the
	 * inherited slot so a recovery key or PIN-less token cannot bypass it.
	 * Once the per-boot unseal latch is engaged on a running system, reseal
	 * requires LUKS passphrase / recovery-key / --key-file authorization.
	 */
	if (preserve_pin && !unseal_locked) {
		ret = unlock_policy_token(cd, &inherited, &pin, vk, &vk_len);
		if (ret == -EKEYREVOKED) {
			unseal_locked = true;
		} else if (ret || vk_len != vk_size) {
			complain("cannot verify inherited PIN policy: %s",
				 policy_why(ret ? ret : -EBADMSG));
			status = EXIT_ENCLAVE;
			goto out;
		}
	}
	if (!preserve_pin || unseal_locked || options->key_file)
		ret = get_volume_key_opts(cd, options->key_file, NULL, !unseal_locked,
					  false, false, vk, &vk_len, NULL);
	if (ret || vk_len != vk_size) {
		complain("%s: cannot unlock volume to add SEP policy keyslot", options->device);
		status = EXIT_PASSPHRASE;
		goto out;
	}

	ret = ask_policy_seal(seal);
	if (ret) {
		complain("cannot seal SEP measured-boot policy: %s", policy_why(ret));
		status = EXIT_ENCLAVE;
		goto out;
	}

	hex_pass = slot_passphrase(seal->secret, want_pin ? pin_key : NULL);
	if (!hex_pass)
		goto out;
	OPENSSL_cleanse(seal->secret, sizeof(seal->secret));

	{
		const struct crypt_pbkdf_type fast_pbkdf2 = {
			.type = CRYPT_KDF_PBKDF2,
			.hash = "sha256",
			.iterations = 1000,
			.flags = CRYPT_PBKDF_NO_BENCHMARK,
		};

		if (crypt_set_pbkdf_type(cd, &fast_pbkdf2)) {
			complain("cannot set PBKDF parameters for SEP policy keyslot");
			goto out;
		}
	}
	slot = crypt_keyslot_add_by_volume_key(cd, CRYPT_ANY_SLOT, (const char *)vk, vk_len,
					       hex_pass, POLICY_SECRET_BYTES * 2);
	crypt_safe_free(hex_pass);
	hex_pass = NULL;
	if (slot < 0) {
		complain("cannot add LUKS2 keyslot for SEP policy: %s", strerror(-slot));
		goto out;
	}
	ret = build_and_store_verified_token(cd, slot, seal, require_enforcing, want_pin,
					     pin_salt, &token_id);
	if (ret) {
		crypt_keyslot_destroy(cd, slot);
		complain("cannot store SEP verified-boot token: %s", strerror(-ret));
		goto out;
	}

	format_bank_mask(seal->bank_mask, bank_str, sizeof(bank_str));
	bytes_to_hex(seal->policy_digest, SEP_POLICY_DIGEST_LEN, digest_hex);
	fprintf(stderr,
		"aurora-sep-luks: %s %s volume token %d (keyslot %d, %s, banks: %s, enforcing=%s, pin=%s, digest=%.16s...)\n",
		options->reseal ? "resealed" : "enrolled",
		is_ans ? "ANS" : "SW LUKS2",
		token_id, slot, predicted ? "predicted" : "live", bank_str,
		require_enforcing ? "required" : "optional",
		want_pin ? "yes" : "no", digest_hex);

	if (options->recovery_key) {
		char rk[RECOVERY_KEY_STR_LEN + 1];
		int rk_slot = -1, rk_tid = -1;

		ret = add_recovery_key_slot(cd, vk, vk_len, options->pbkdf2_iterations,
					    &rk_slot, &rk_tid, rk);
		if (ret) {
			OPENSSL_cleanse(rk, sizeof(rk));
			goto out;
		}
		fputs(rk, stdout);
		if (isatty(STDOUT_FILENO))
			putchar('\n');
		fflush(stdout);
		fprintf(stderr,
			"aurora-sep-luks: enrolled recovery key (token %d, keyslot %d); store it safely offline\n",
			rk_tid, rk_slot);
		OPENSSL_cleanse(rk, sizeof(rk));
	}

	if (options->reseal && options->prune_stale) {
		int pruned = prune_stale_tokens(cd, token_id, &info, mbl, mbl_len);

		fprintf(stderr, "aurora-sep-luks: pruned %d stale SEP policy token(s)\n", pruned);
	}
	status = EXIT_SUCCESS;
out:
	OPENSSL_cleanse(pin_key, sizeof(pin_key));
	free(mbl);
	crypt_safe_free(hex_pass);
	crypt_safe_free(pin.bytes);
	crypt_safe_free(vk);
	crypt_safe_free(seal);
	crypt_free(cd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ------------------------------------------- unenroll */

static bool is_removable_policy_token(const char *json, int *slot_out, bool *is_verified_out)
{
	struct json_object *root, *jtype;
	const char *ty;
	bool ok = false;

	root = json_tokener_parse(json);
	if (!root)
		return false;
	jtype = jmember(root, "type", json_type_string);
	ty = jtype ? json_object_get_string(jtype) : "";
	if ((!strcmp(ty, POLICY_TOKEN) || !strcmp(ty, RECOVERY_TOKEN)) &&
	    parse_first_keyslot(root, slot_out)) {
		*is_verified_out = !strcmp(ty, POLICY_TOKEN);
		ok = true;
	}
	json_object_put(root);
	return ok;
}

int cmd_unenroll(const struct policy_unenroll_options *options)
{
	struct crypt_device *cd = NULL;
	int fd = -1, status = EXIT_FAILURE;
	bool is_ans = false;
	size_t vk_size = 0;
	int targets[64], target_slots[64], n_targets = 0;
	int max_tok, active_slots, slots_to_drop = 0;

	if (open_luks_device(options->device, O_RDWR, &fd, &cd, &is_ans, &vk_size))
		goto out;
	(void)is_ans;
	(void)vk_size;

	max_tok = crypt_token_max(CRYPT_LUKS2);
	if (options->all) {
		for (int id = 0; id < max_tok && n_targets < 64; id++) {
			const char *json = NULL;
			int slot = -1;
			bool is_ver = false;

			if (crypt_token_json_get(cd, id, &json) < 0 || !json)
				continue;
			if (is_removable_policy_token(json, &slot, &is_ver) && is_ver) {
				targets[n_targets] = id;
				target_slots[n_targets] = slot;
				n_targets++;
			}
		}
		if (!n_targets) {
			complain("%s: no SEP verified-boot tokens to remove", options->device);
			goto out;
		}
	} else {
		const char *json = NULL;
		int slot = -1;
		bool is_ver = false;

		if (options->token_id < 0 || options->token_id >= max_tok ||
		    crypt_token_json_get(cd, options->token_id, &json) < 0 || !json ||
		    !is_removable_policy_token(json, &slot, &is_ver)) {
			complain("%s: token %d is not a SEP policy or recovery token",
				 options->device, options->token_id);
			goto out;
		}
		targets[0] = options->token_id;
		target_slots[0] = slot;
		n_targets = 1;
	}

	active_slots = active_keyslot_count(cd);
	for (int i = 0; i < n_targets; i++) {
		bool dup = false;

		for (int j = 0; j < i; j++) {
			if (target_slots[j] == target_slots[i])
				dup = true;
		}
		if (dup || crypt_keyslot_status(cd, target_slots[i]) < CRYPT_SLOT_ACTIVE)
			continue;
		if (!keyslot_referenced_by_other_token(cd, target_slots[i], targets[i]))
			slots_to_drop++;
	}
	if (active_slots - slots_to_drop < 1) {
		complain("%s: refusing to remove the last active keyslot; add a passphrase or recovery key first",
			 options->device);
		goto out;
	}

	for (int i = 0; i < n_targets; i++) {
		int ret = crypt_token_json_set(cd, targets[i], NULL);

		if (ret < 0) {
			complain("cannot remove token %d: %s", targets[i], strerror(-ret));
			goto out;
		}
		if (!keyslot_referenced_by_other_token(cd, target_slots[i], targets[i]) &&
		    crypt_keyslot_status(cd, target_slots[i]) >= CRYPT_SLOT_ACTIVE) {
			ret = crypt_keyslot_destroy(cd, target_slots[i]);
			if (ret < 0) {
				complain("cannot destroy keyslot %d: %s",
					 target_slots[i], strerror(-ret));
				goto out;
			}
		}
	}
	printf("removed %d SEP token(s) from %s\n", n_targets, options->device);
	status = EXIT_SUCCESS;
out:
	crypt_free(cd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ------------------------------------------- recovery-key */

int cmd_recovery_key(const struct policy_recovery_options *options)
{
	struct crypt_device *cd = NULL;
	uint8_t *vk = NULL;
	char rk[RECOVERY_KEY_STR_LEN + 1];
	size_t vk_size = 0, vk_len = 0;
	bool is_ans = false;
	int fd = -1, slot = -1, tid = -1, ret, status = EXIT_FAILURE;

	if (open_luks_device(options->device, O_RDWR, &fd, &cd, &is_ans, &vk_size))
		goto out;
	(void)is_ans;
	vk = crypt_safe_alloc(vk_size);
	if (!vk)
		goto out;
	vk_len = vk_size;
	ret = get_volume_key_opts(cd, options->key_file, NULL, false, false, false,
				  vk, &vk_len, NULL);
	if (ret || vk_len != vk_size) {
		complain("%s: cannot unlock volume to add recovery key", options->device);
		status = EXIT_PASSPHRASE;
		goto out;
	}
	ret = add_recovery_key_slot(cd, vk, vk_len, options->pbkdf2_iterations,
				    &slot, &tid, rk);
	if (ret)
		goto out;
	fputs(rk, stdout);
	if (isatty(STDOUT_FILENO))
		putchar('\n');
	fflush(stdout);
	fprintf(stderr,
		"aurora-sep-luks: enrolled recovery key (token %d, keyslot %d); store it safely offline\n",
		tid, slot);
	status = EXIT_SUCCESS;
out:
	OPENSSL_cleanse(rk, sizeof(rk));
	crypt_safe_free(vk);
	crypt_free(cd);
	if (fd >= 0)
		close(fd);
	return status;
}

/* ------------------------------------------- policy-status */

static const struct bank_desc *bank_for_event_type(uint32_t ty)
{
	for (size_t i = 0; i < sizeof(bank_table) / sizeof(*bank_table); i++) {
		if (bank_table[i].bit == (1U << ty))
			return &bank_table[i];
	}
	return NULL;
}

int cmd_policy_status(const char *device)
{
	struct sep_attest_policy_info info;
	uint8_t *mbl = NULL;
	size_t mbl_len = 0;
	char banks_buf[256], hex[SEP_POLICY_DIGEST_LEN * 2 + 1], uuid_str[37];
	bool unseal_locked = false;
	int ret, latch_ret, status = EXIT_FAILURE;

	ret = ask_policy_info(&info);
	if (ret) {
		complain("cannot query /dev/sep-attest policy info: %s", policy_why(ret));
		return EXIT_ENCLAVE;
	}
	latch_ret = sep_policy_unseal_locked(&unseal_locked);
	format_bank_mask(info.available_banks, banks_buf, sizeof(banks_buf));
	printf("sep-policy:  abi v%u\n", info.version);
	printf("handoff:     %s\n",
	       info.handoff_locked ? "active, CSR locked" : "inactive or unlocked");
	if (!latch_ret)
		printf("unseal:      %s\n",
		       unseal_locked ? "latched locked until reboot" : "open");
	printf("enforcing:   %s\n", info.enforcing_chain ? "yes" : "no");
	printf("sks/refkey:  sks=%s refkey=%s\n",
	       info.sks_ready ? "ready" : "not ready",
	       info.machine_refkey_present ? "present" : "missing");
	if (info.has_os_uuid) {
		format_uuid(info.os_uuid, uuid_str);
		printf("os-uuid:     %s\n", uuid_str);
	} else {
		printf("os-uuid:     unavailable\n");
	}
	if (info.has_pnon_digest) {
		bytes_to_hex(info.pnon_digest, SEP_POLICY_DIGEST_LEN, hex);
		printf("pnon-digest: %.32s...\n", hex);
	} else {
		printf("pnon-digest: unavailable\n");
	}
	if (info.handoff_locked) {
		bytes_to_hex(info.csr_digest, SEP_POLICY_DIGEST_LEN, hex);
		printf("csr-digest:  %.32s...\n", hex);
	}
	printf("banks:       %s\n", banks_buf);
	printf("tpm2-quotes: disabled (native SEP only; use ATTEST_OSKA_DAK_CMD + ATTEST_MBL_READ_CMD)\n");

	mbl = malloc(MBL_MAX_LEN);
	if (mbl && !sep_attest_mbl_read(mbl, MBL_MAX_LEN, &mbl_len) &&
	    mbl_len >= MBL_HEADER_LEN) {
		size_t n = (mbl_len - MBL_HEADER_LEN) / MBL_ENTRY_LEN;

		printf("mbl-events:  %zu\n", n);
		for (size_t i = 0; i < n; i++) {
			const uint8_t *e = mbl + MBL_HEADER_LEN + i * MBL_ENTRY_LEN;
			const struct bank_desc *bd;
			uint32_t ty, verdict;

			memcpy(&ty, e + 4, 4);
			memcpy(&verdict, e + 8, 4);
			ty = le32toh(ty);
			verdict = le32toh(verdict);
			bd = bank_for_event_type(ty);
			bytes_to_hex(e + 16, SEP_POLICY_DIGEST_LEN, hex);
			printf("  [%zu] %-12s (pcr %-2s) v=%u name=%-16.63s sha384=%.16s...\n",
			       i, bd ? bd->name : "unknown", bd ? bd->pcr : "-",
			       verdict, (const char *)(e + 64), hex);
		}
	}

	if (device) {
		struct crypt_device *cd = NULL;
		bool is_ans = false;
		size_t vk_size = 0;
		int fd = -1, max_tok, found = 0;

		if (open_luks_device(device, O_RDONLY, &fd, &cd, &is_ans, &vk_size))
			goto out;
		printf("volume:      %s (%s, %s)\n", device, crypt_get_uuid(cd),
		       is_ans ? "ANS" : "SW LUKS2");
		max_tok = crypt_token_max(CRYPT_LUKS2);
		for (int id = 0; id < max_tok; id++) {
			const char *json = NULL;
			struct parsed_policy_token tok;
			int rk_slot = -1;
			bool is_ver = false;

			if (crypt_token_json_get(cd, id, &json) < 0 || !json)
				continue;
			if (parse_verified_token_json(id, json, &tok)) {
				char reason[128];
				bool match = mbl && mbl_len >= MBL_HEADER_LEN &&
					     token_matches_live(&tok, &info, mbl, mbl_len,
								reason, sizeof(reason));

				format_bank_mask(tok.bank_mask, banks_buf, sizeof(banks_buf));
				bytes_to_hex(tok.policy_digest, SEP_POLICY_DIGEST_LEN, hex);
				printf("  token %d: type=%s keyslot=%d status=%s (%s) enforcing=%s pin=%s banks=%s digest=%.16s...\n",
				       id, POLICY_TOKEN, tok.keyslot,
				       match ? "MATCH" : "MISMATCH",
				       match ? "matches live boot" :
				       (mbl_len >= MBL_HEADER_LEN ? reason : "no MBL"),
				       tok.require_enforcing ? "required" : "optional",
				       tok.has_pin ? "yes" : "no",
				       banks_buf, tok.has_digest ? hex : "-");
				found++;
			} else if (is_removable_policy_token(json, &rk_slot, &is_ver) && !is_ver) {
				printf("  token %d: type=%s keyslot=%d\n",
				       id, RECOVERY_TOKEN, rk_slot);
				found++;
			}
		}
		if (!found)
			printf("  (no SEP verified-boot or recovery tokens enrolled)\n");
		crypt_free(cd);
		if (fd >= 0)
			close(fd);
	}
	status = EXIT_SUCCESS;
out:
	free(mbl);
	return status;
}

int cmd_lock_unseal(void)
{
	int ret = sep_policy_lock_unseal();

	if (ret == -ENOENT &&
	    access("/etc/initrd-release", F_OK) == 0 &&
	    access("/sys/module/apple_sep", F_OK) != 0)
		return EXIT_SUCCESS;
	if (ret) {
		complain("cannot latch SEP policy unseal: %s", policy_why(ret));
		return EXIT_ENCLAVE;
	}
	return EXIT_SUCCESS;
}
