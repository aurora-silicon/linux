#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify H16 preload profile matching only logs digest mismatches when no profile matches."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BACKEND = ROOT / "drivers/accel/ane/ane_h16_backend.c"

MOCK = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define SHA256_DIGEST_SIZE 32

struct ane_h16_build { int id; };

struct ane_h16_preload_rule {
	int digest_ret;
	u8 computed[SHA256_DIGEST_SIZE];
	u8 digest[SHA256_DIGEST_SIZE];
};

struct ane_h16_profile {
	const char *identity;
	const struct ane_h16_preload_rule *preload;
	const struct ane_h16_build *build;
	bool require_dart_unlocked;
};

struct ane_fw_platform {
	const struct ane_h16_profile *h16_profiles;
	unsigned int h16_profile_count;
	size_t preload_size[2];
};

struct ane_h16_boot {
	const struct ane_fw_platform *soc;
	const struct ane_h16_build *build;
	bool require_dart_unlocked;
};

struct ane_h16_device {
	struct ane_h16_boot boot;
	void *dev;
};

static unsigned int info_count;
static unsigned int err_count;
static const char *info_ids[8];
static u8 info_digests[8][SHA256_DIGEST_SIZE];

__attribute__((unused))
static void record_info(void *dev, const char *fmt, const char *id,
			int len, const u8 *digest)
{
	(void)dev;
	(void)fmt;
	assert(len == SHA256_DIGEST_SIZE);
	assert(info_count < ARRAY_SIZE(info_ids));
	info_ids[info_count] = id;
	memcpy(info_digests[info_count], digest, SHA256_DIGEST_SIZE);
	info_count++;
}

static void record_err(void *dev, const char *fmt, unsigned int count, int err)
{
	(void)dev;
	(void)fmt;
	(void)count;
	(void)err;
	err_count++;
}

#define dev_info(dev, fmt, id, len, dig) record_info(dev, fmt, id, len, dig)
#define dev_err(dev, fmt, count, err) record_err(dev, fmt, count, err)

static int ane_h16_preload_digest(const struct ane_h16_preload_rule *rule,
				  const void *text, size_t text_size,
				  const void *data, size_t data_size,
				  u8 digest[SHA256_DIGEST_SIZE])
{
	assert(text && data && text_size == 0xc0000 && data_size == 0x2ac000);
	if (rule->digest_ret)
		return rule->digest_ret;
	memcpy(digest, rule->computed, SHA256_DIGEST_SIZE);
	return 0;
}

static int ane_h16_preload_validate(const struct ane_h16_preload_rule *rule,
				    const void *text, size_t text_size,
				    const void *data, size_t data_size)
{
	u8 digest[SHA256_DIGEST_SIZE];
	int ret;

	ret = ane_h16_preload_digest(rule, text, text_size, data, data_size, digest);
	if (ret)
		return ret;
	return memcmp(digest, rule->digest, sizeof(digest)) ? -ENOEXEC : 0;
}
"""

CASES = r"""
static void reset_logs(void)
{
	info_count = 0;
	err_count = 0;
	memset(info_ids, 0, sizeof(info_ids));
	memset(info_digests, 0, sizeof(info_digests));
}

int main(void)
{
	static const struct ane_h16_build b0 = { .id = 1 };
	static const struct ane_h16_build b1 = { .id = 2 };
	static const u8 text_buf[16] = { 1 };
	static const u8 data_buf[16] = { 2 };

	/* Case 1: profile 0 shares the layout (wrong digest), profile 1 matches. */
	{
		static const struct ane_h16_preload_rule r0 = {
			.computed = { 0x7f, 0x9e },
			.digest = { 0xaa, 0xbb },
		};
		static const struct ane_h16_preload_rule r1 = {
			.computed = { 0xc7, 0x38 },
			.digest = { 0xc7, 0x38 },
		};
		static const struct ane_h16_profile profiles[] = {
			{ "27.0 26A428", &r0, &b0, false },
			{ "27.2 26B123", &r1, &b1, true },
		};
		static const struct ane_fw_platform soc = {
			.h16_profiles = profiles,
			.h16_profile_count = ARRAY_SIZE(profiles),
			.preload_size = { 0xc0000, 0x2ac000 },
		};
		struct ane_h16_device h = { .boot = { .soc = &soc }, .dev = &h };
		const char *identity = NULL;

		reset_logs();
		assert(ane_h16_preload_match(&h, text_buf, data_buf, &identity) == 0);
		assert(h.boot.build == &b1);
		assert(h.boot.require_dart_unlocked);
		assert(identity && strcmp(identity, "27.2 26B123") == 0);
		assert(info_count == 0);
		assert(err_count == 0);
	}

	/* Case 2: profile 0 matches directly; no diagnostics logged. */
	{
		static const struct ane_h16_preload_rule r0 = {
			.computed = { 0x11, 0x22 },
			.digest = { 0x11, 0x22 },
		};
		static const struct ane_h16_profile profiles[] = {
			{ "27.0 26A428", &r0, &b0, false },
		};
		static const struct ane_fw_platform soc = {
			.h16_profiles = profiles,
			.h16_profile_count = ARRAY_SIZE(profiles),
			.preload_size = { 0xc0000, 0x2ac000 },
		};
		struct ane_h16_device h = { .boot = { .soc = &soc }, .dev = &h };
		const char *identity = NULL;

		reset_logs();
		assert(ane_h16_preload_match(&h, text_buf, data_buf, &identity) == 0);
		assert(h.boot.build == &b0);
		assert(!h.boot.require_dart_unlocked);
		assert(identity && strcmp(identity, "27.0 26A428") == 0);
		assert(info_count == 0);
		assert(err_count == 0);
	}

	/* Case 3: no profile matches; layout-matched profiles are logged before dev_err. */
	{
		static const struct ane_h16_preload_rule r0 = {
			.computed = { 0xde, 0xad },
			.digest = { 0x01, 0x02 },
		};
		static const struct ane_h16_preload_rule r1 = {
			.digest_ret = -ENOEXEC,
		};
		static const struct ane_h16_preload_rule r2 = {
			.computed = { 0xbe, 0xef },
			.digest = { 0x03, 0x04 },
		};
		static const struct ane_h16_profile profiles[] = {
			{ "layout-a", &r0, &b0, false },
			{ "layout-b", &r1, &b0, false },
			{ "layout-c", &r2, &b1, true },
		};
		static const struct ane_fw_platform soc = {
			.h16_profiles = profiles,
			.h16_profile_count = ARRAY_SIZE(profiles),
			.preload_size = { 0xc0000, 0x2ac000 },
		};
		struct ane_h16_device h = { .boot = { .soc = &soc }, .dev = &h };
		const char *identity = NULL;

		reset_logs();
		assert(ane_h16_preload_match(&h, text_buf, data_buf, &identity) == -ENOEXEC);
		assert(!h.boot.build);
		assert(!identity);
		assert(info_count == 2);
		assert(strcmp(info_ids[0], "layout-a") == 0);
		assert(info_digests[0][0] == 0xde && info_digests[0][1] == 0xad);
		assert(strcmp(info_ids[1], "layout-c") == 0);
		assert(info_digests[1][0] == 0xbe && info_digests[1][1] == 0xef);
		assert(err_count == 1);
	}

	/* Case 4: -EINVAL rule error stops matching and reports error without false layout log. */
	{
		static const struct ane_h16_preload_rule r0 = {
			.digest_ret = -EINVAL,
		};
		static const struct ane_h16_profile profiles[] = {
			{ "bad-rule", &r0, &b0, false },
		};
		static const struct ane_fw_platform soc = {
			.h16_profiles = profiles,
			.h16_profile_count = ARRAY_SIZE(profiles),
			.preload_size = { 0xc0000, 0x2ac000 },
		};
		struct ane_h16_device h = { .boot = { .soc = &soc }, .dev = &h };
		const char *identity = NULL;

		reset_logs();
		assert(ane_h16_preload_match(&h, text_buf, data_buf, &identity) == -EINVAL);
		assert(info_count == 0);
		assert(err_count == 1);
	}

	puts("PASS: H16 preload match suppresses false mismatch logs and diagnoses unknown builds");
	return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=("log-on-first-mismatch", "skip-failure-diag"))
    mutation = parser.parse_args().mutation
    src = BACKEND.read_text()
    begin = src.index("static int ane_h16_preload_match(")
    end = src.index("\n}", begin) + 2
    unit = src[begin:end]
    if mutation == "log-on-first-mismatch":
        old = "\t\tif (ret)\n\t\t\tcontinue;"
        new = (
            "\t\tif (ret) {\n"
            "\t\t\tu8 d[SHA256_DIGEST_SIZE];\n"
            "\t\t\tif (!ane_h16_preload_digest(p->preload, text, b->soc->preload_size[0],\n"
            "\t\t\t\t\t\t    data, b->soc->preload_size[1], d))\n"
            "\t\t\t\tdev_info(h->dev, \"mismatch\", p->identity, (int)sizeof(d), d);\n"
            "\t\t\tcontinue;\n"
            "\t\t}"
        )
        assert unit.count(old) == 1
        unit = unit.replace(old, new)
    elif mutation == "skip-failure-diag":
        old = "\t/* No profile matched; name any layout-matched image so a new build can be pinned. */"
        idx = unit.index(old)
        err_idx = unit.index("\tdev_err(", idx)
        unit = unit[:idx] + unit[err_idx:]
    with tempfile.TemporaryDirectory() as tmp:
        host = Path(tmp) / "preload_match.c"
        exe = host.with_suffix("")
        host.write_text(MOCK + unit + CASES)
        subprocess.run(
            shlex.split(os.environ.get("CC", "cc"))
            + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
               str(host), "-o", str(exe)],
            check=True,
        )
        os.execv(exe, [str(exe)])


if __name__ == "__main__":
    main()
