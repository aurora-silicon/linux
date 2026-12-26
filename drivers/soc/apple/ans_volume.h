/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef APPLE_SEP_ANS_VOLUME_H
#define APPLE_SEP_ANS_VOLUME_H

#include <linux/types.h>
#include <uapi/linux/apple-sep-ans.h>

/* As sep_ans_logon_load() takes it. */
typedef int (*sep_ans_loader)(void *data, const char *key_arg);

int sep_ans_volume_create(struct apple_sep_ans_key *key);
int sep_ans_volume_verify(const struct apple_sep_ans_key *key);
int sep_ans_volume_load(const struct apple_sep_ans_key *key,
			sep_ans_loader loader, void *data);
int sep_ans_volume_check_load(const struct apple_sep_ans_load *load);
int sep_ans_volume_load_table(void *data, const char *key_arg);
void sep_ans_volume_mac(const u8 secret[APPLE_SEP_ANS_SECRET_SIZE],
			const void *record, size_t len,
			u8 mac[APPLE_SEP_ANS_MAC_SIZE]);

#endif
