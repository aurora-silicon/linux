/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Crash-safe in-place migration between Software LUKS2 and FileVault SEP ANS,
 * plus one-pass crash-safe plaintext <-> SEP ANS encryption and decryption.
 *
 * Copyright 2026 Dj
 */
#ifndef AURORA_SEP_LUKS_MIGRATE_H
#define AURORA_SEP_LUKS_MIGRATE_H

#include <stdbool.h>
#include <stdint.h>

enum migrate_action {
	MIGRATE_ACTION_NONE = 0,
	MIGRATE_ACTION_TO_ANS,
	MIGRATE_ACTION_TO_SW,
	MIGRATE_ACTION_RESUME,
};

struct migrate_options {
	enum migrate_action action;
	const char *device;
	const char *key_file;
	const char *header_file;	/* detached header for ANS->plain resume */
	const char *prepared_header;	/* pre-minted ANS header (for initramfs) */
	bool keep_header;	/* stage-exec owns cleanup after stage.conf removal */
	bool experimental;
	bool yes;
	bool dry_run;
	uint32_t pbkdf2_iterations;
};

int cmd_migrate(const struct migrate_options *options);

/*
 * Pre-mint a passphrase-protected ANS LUKS2 header (calling APPLE_SEP_ANS_CREATE
 * while on the running OS where xART is writable) and save it to @out_path
 * (mode 0600) so initramfs can execute enable-root/migrate offline.
 */
int migrate_prepare_ans_header(const char *device, uint64_t data_offset,
			       const char *uuid, uint32_t pbkdf2_iterations,
			       const char *key_file, const char *out_path,
			       char uuid_out[static 40]);

/*
 * One-pass crash-safe plaintext (already reduced by >= 32 MiB) -> SEP ANS LUKS2.
 * Uses @prepared_header if non-NULL (required inside initramfs where xART is RO).
 */
int migrate_plain_to_ans(const char *device, const char *key_file,
			 const char *prepared_header, uint32_t pbkdf2_iterations,
			 bool experimental, bool yes, char uuid_out[static 40]);

/*
 * One-pass crash-safe SEP ANS LUKS2 -> plaintext, using persistent @header_file
 * for power-cut recovery.
 */
int migrate_ans_to_plain(const char *device, const char *key_file,
			 const char *header_file, bool yes);

/*
 * One-pass crash-safe Software LUKS2 -> plaintext, using persistent
 * @header_file for power-cut recovery.
 */
int migrate_sw_to_plain(const char *device, const char *key_file,
			const char *header_file, bool yes);

/* Return true if @device (or detached @header_file) has an incomplete migration journal. */
bool migrate_has_pending_journal(const char *device, const char *header_file);

#endif
