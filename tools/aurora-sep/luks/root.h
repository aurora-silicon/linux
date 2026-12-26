/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Root filesystem encryption enable/disable and initramfs staged execution
 * for Btrfs roots (both FileVault SEP ANS and Software LUKS2).
 *
 * Copyright 2026 Dj
 */
#ifndef AURORA_SEP_LUKS_ROOT_H
#define AURORA_SEP_LUKS_ROOT_H

#include <stdbool.h>
#include <stdint.h>

enum root_mode {
	ROOT_MODE_ANS = 1,
	ROOT_MODE_SW = 2,
};

struct root_options {
	enum root_mode mode;
	const char *device;
	const char *name;
	const char *key_file;
	const char *header_file;	/* persistent detached header for disable-root */
	const char *prepared_header;	/* pre-minted ANS header (for initramfs) */
	const char *root_dir;		/* target root fs prefix for /etc updates (default "/") */
	const char *boot_dir;		/* persistent /boot dir for staging & detached hdrs */
	bool experimental;
	bool offline;
	bool stage_only;
	bool keep_header;	/* stage-exec owns cleanup after stage.conf removal */
	bool no_initramfs;
	bool dry_run;
	bool yes;
	uint32_t pbkdf2_iterations;
};

struct stage_options {
	const char *boot_dir;
	const char *root_dir;
	const char *key_file;
	bool no_initramfs;
};

int cmd_enable_root(const struct root_options *options);
int cmd_disable_root(const struct root_options *options);
int cmd_stage_exec(const struct stage_options *options);

#endif
