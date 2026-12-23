/* SPDX-License-Identifier: GPL-2.0-only */
/* The record a volume keeps (struct apple_sep_ans_record), and its text form. */
#ifndef AURORA_SEP_LUKS_RECORD_H
#define AURORA_SEP_LUKS_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <linux/apple-sep-ans.h>

/* Whether the lengths, magic and version fit together; not the HMAC. */
bool record_valid(const struct apple_sep_ans_key *key);

/* As long as a record can be, for the secret in @key, and good for nothing. */
bool record_placeholder(struct apple_sep_ans_key *key);

/* Recompute the HMAC. For the probe, which shows the enclave wrong input. */
bool record_sign(struct apple_sep_ans_key *key);
bool record_mac_good(const struct apple_sep_ans_key *key);

/* Base64 without line breaks; free() the result. */
char *record_encode(const struct apple_sep_ans_key *key);
bool record_decode(const char *text, struct apple_sep_ans_key *key);

#endif
