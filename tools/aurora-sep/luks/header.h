/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The two things that make a LUKS2 header ours: a segment with a cipher that
 * only we know, and a token that holds the record.
 */
#ifndef AURORA_SEP_LUKS_HEADER_H
#define AURORA_SEP_LUKS_HEADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <libcryptsetup.h>
#include <linux/apple-sep-ans.h>

#define HEADER_TOKEN		"aurora-sep-ans"
#define HEADER_REQ_MIGRATING	"aurora-migrate-in-progress"

/*
 * AES-256-XTS by the storage controller, under a key only the enclave opens.
 * dm-crypt has no such cipher, and that is what stops cryptsetup from mapping
 * the volume. The segment must stay of type "crypt" for that: cryptsetup 2.7
 * and later make a linear mapping of every type they do not know, and what is
 * written to it reaches the disk in the clear.
 */
#define HEADER_CIPHER		"aurora_sep_ans-xts-plain64"
/* What libcryptsetup is asked to make first. */
#define HEADER_CIPHER_AT_FIRST	"aes-xts-plain64"

struct volume {
	uint64_t offset;	/* bytes, of the encrypted area */
	uint64_t size;		/* bytes, or 0 for the rest of the device */
};

struct sw_volume {
	uint64_t offset;	/* bytes, of the encrypted area */
	uint64_t size;		/* bytes, or 0 for the rest of the device */
	uint64_t iv_tweak;	/* initial 512-byte IV sector tweak */
	uint64_t hdr_size;	/* size of one binary+JSON header copy */
	uint64_t keyslots_end;	/* highest byte offset occupied by active keyslots */
	uint32_t sector_size;	/* 512 or 4096 */
	uint32_t key_size;	/* 32 (AES-128-XTS) or 64 (AES-256-XTS) */
	char cipher[64];
	char uuid[40];
};

/* Set the token, which holds the record, in a header just made. 0 or -errno. */
int header_set_record(struct crypt_device *cd, const struct apple_sep_ans_key *key);

/*
 * Change the cipher of the only segment, in both copies of the header held in
 * @image. false if that is not a sound LUKS2 header with one crypt segment.
 */
bool header_set_segment(uint8_t *image, size_t size);

/*
 * Add or remove the mandatory "aurora-migrate-in-progress" LUKS2 requirement
 * in both copies of the header held in @image.
 */
bool header_set_migrating(uint8_t *image, size_t size, bool mark);

/* Whether @cd carries the mandatory "aurora-migrate-in-progress" requirement. */
bool header_is_migrating(struct crypt_device *cd);

/*
 * Read segment and record. -ENOENT for a LUKS2 header that is not ours,
 * -EPROTONOSUPPORT for one from a newer tool, -EUCLEAN for one that cryptsetup
 * began to reencrypt, -EINPROGRESS for an interrupted aurora migration,
 * -EBADMSG for a broken one.
 */
int header_read(struct crypt_device *cd, struct volume *volume,
		struct apple_sep_ans_key *key);

/*
 * Read a standard software LUKS2 header (aes-xts-plain64).
 * -ENOENT if the volume is already an ANS volume, -EINPROGRESS if an aurora
 * migration is in progress, -EUCLEAN if cryptsetup reencrypt is in progress,
 * -EPROTONOSUPPORT if cipher/integrity/sector_size is unsupported.
 */
int header_read_sw(struct crypt_device *cd, struct sw_volume *vol);

/*
 * Read the single-header size and the highest byte offset occupied by active
 * keyslots in @cd. Used to place the migration journal safely in free slack.
 */
int header_keyslots_bounds(struct crypt_device *cd, uint64_t *hdr_size_out,
			   uint64_t *keyslots_end_out);

#endif
