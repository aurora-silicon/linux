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

#define HEADER_TOKEN	"aurora-sep-ans"

/*
 * AES-256-XTS by the storage controller, under a key only the enclave opens.
 * dm-crypt has no such cipher, and that is what stops cryptsetup from mapping
 * the volume. The segment must stay of type "crypt" for that: cryptsetup 2.7
 * and later make a linear mapping of every type they do not know, and what is
 * written to it reaches the disk in the clear.
 */
#define HEADER_CIPHER	"aurora_sep_ans-xts-plain64"
/* What libcryptsetup is asked to make first. */
#define HEADER_CIPHER_AT_FIRST	"aes-xts-plain64"

struct volume {
	uint64_t offset;	/* bytes, of the encrypted area */
	uint64_t size;		/* bytes, or 0 for the rest of the device */
};

/* Set the token, which holds the record, in a header just made. 0 or -errno. */
int header_set_record(struct crypt_device *cd, const struct apple_sep_ans_key *key);

/*
 * Change the cipher of the only segment, in both copies of the header held in
 * @image. false if that is not a sound LUKS2 header with one crypt segment.
 */
bool header_set_segment(uint8_t *image, size_t size);

/*
 * Read segment and record. -ENOENT for a LUKS2 header that is not ours,
 * -EPROTONOSUPPORT for one from a newer tool, -EUCLEAN for one that cryptsetup
 * began to reencrypt, -EBADMSG for a broken one.
 */
int header_read(struct crypt_device *cd, struct volume *volume,
		struct apple_sep_ans_key *key);

#endif
