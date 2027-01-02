#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise runtime brcmfmac.awdl gating of BRCMF_VNDR_CMDS_AWDL."""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER = Path("drivers/net/wireless/broadcom/brcm80211/brcmfmac")

PREFIX = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
#define READ_ONCE(x) (*(const volatile typeof(x) *)&(x))

enum brcmf_vndr_cmds {
	BRCMF_VNDR_CMDS_UNSPEC,
	BRCMF_VNDR_CMDS_DCMD,
	BRCMF_VNDR_CMDS_AWDL,
	BRCMF_VNDR_CMDS_LAST
};

enum brcmf_vndr_awdl_op {
	BRCMF_VNDR_AWDL_OP_CREATE,
	BRCMF_VNDR_AWDL_OP_DESTROY,
};

struct wiphy_vendor_command {
	int dummy;
};

static const struct wiphy_vendor_command brcmf_vendor_cmds[2];

struct wiphy {
	int id;
	const struct wiphy_vendor_command *vendor_commands;
	int n_vendor_commands;
};

struct wireless_dev {
	struct wiphy *wiphy;
};

struct net_device {
	char name[16];
	struct wireless_dev *ieee80211_ptr;
	int refcnt;
};

struct net {
	int dummy;
};

struct brcmf_mp_device {
	bool awdl_enable;
};

struct brcmf_pub {
	struct brcmf_mp_device *settings;
};

struct brcmf_if {
	struct brcmf_pub *drvr;
};

static struct net fake_net;
static struct net_device *registered_awdl;
static int brcmf_awdl_enable;
static int add_calls;
static int del_calls;
static int add_ret;
static int del_ret;
static char last_add_name[16];

/* The real one takes the address of the variable, so it is used even without the gate. */
#define module_param_named(name, var, type, perm) \
	static const unsigned int awdl_param_perm = (perm); \
	static type *const awdl_param_var __attribute__((unused)) = &(var)

static struct net *wiphy_net(struct wiphy *wiphy)
{
	(void)wiphy;
	return &fake_net;
}

static struct net_device *dev_get_by_name(struct net *net, const char *name)
{
	(void)net;
	if (registered_awdl && strcmp(registered_awdl->name, name) == 0) {
		registered_awdl->refcnt++;
		return registered_awdl;
	}
	return NULL;
}

static void dev_put(struct net_device *dev)
{
	assert(dev->refcnt > 0);
	dev->refcnt--;
}

static int brcmf_awdl_add_vif(struct wiphy *wiphy, const char *name)
{
	(void)wiphy;
	add_calls++;
	snprintf(last_add_name, sizeof(last_add_name), "%s", name);
	return add_ret;
}

static int brcmf_awdl_del_vif(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	(void)wiphy;
	(void)wdev;
	del_calls++;
	return del_ret;
}
"""

MAIN = r"""
static void reset_state(void)
{
	registered_awdl = NULL;
	add_calls = 0;
	del_calls = 0;
	add_ret = 0;
	del_ret = 0;
	memset(last_add_name, 0, sizeof(last_add_name));
}

int main(void)
{
	struct wiphy wiphy = { .id = 1 };
	struct wiphy other_wiphy = { .id = 2 };
	struct wireless_dev primary_wdev = { .wiphy = &wiphy };
	struct wireless_dev awdl_wdev = { .wiphy = &wiphy };
	struct wireless_dev foreign_wdev = { .wiphy = &other_wiphy };
	struct net_device awdl_dev = {
		.name = "awdl0",
		.ieee80211_ptr = &awdl_wdev,
		.refcnt = 0,
	};
	u32 op;
	unsigned int controls = 0;

	/* 1. Module parameter must be runtime-writable (0644). */
	assert(awdl_param_perm == 0644);
	controls++;

	/* 2. wiphy always registers BRCMF_VNDR_CMDS_AWDL even with awdl=0. */
	setup_vendor_cmds(&wiphy, false);
	assert(wiphy.vendor_commands == brcmf_vendor_cmds);
	assert(wiphy.n_vendor_commands == BRCMF_VNDR_CMDS_LAST - 1);
	setup_vendor_cmds(&wiphy, true);
	assert(wiphy.n_vendor_commands == BRCMF_VNDR_CMDS_LAST - 1);
	controls++;

	/* 3. Booted with awdl=0: CREATE fails with -EOPNOTSUPP, zero VIF calls. */
	reset_state();
	brcmf_awdl_enable = 0;
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -EOPNOTSUPP);
	assert(add_calls == 0);
	controls++;

	/* 4. Even if awdl0 already exists, CREATE with awdl=0 returns -EOPNOTSUPP. */
	reset_state();
	brcmf_awdl_enable = 0;
	registered_awdl = &awdl_dev;
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -EOPNOTSUPP);
	assert(add_calls == 0 && awdl_dev.refcnt == 0);
	controls++;

	/* 5. Runtime toggle 0 -> 1: CREATE succeeds and creates awdl0. */
	reset_state();
	brcmf_awdl_enable = 1;
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == 0);
	assert(add_calls == 1 && strcmp(last_add_name, "awdl0") == 0);
	controls++;

	/* 6. With awdl=1 and awdl0 already present: CREATE returns -EEXIST. */
	reset_state();
	brcmf_awdl_enable = 1;
	registered_awdl = &awdl_dev;
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -EEXIST);
	assert(add_calls == 0 && awdl_dev.refcnt == 0);
	controls++;

	/* 7. Runtime toggle 1 -> 0 while awdl0 exists: DESTROY still succeeds. */
	reset_state();
	brcmf_awdl_enable = 0;
	registered_awdl = &awdl_dev;
	op = BRCMF_VNDR_AWDL_OP_DESTROY;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == 0);
	assert(del_calls == 1 && awdl_dev.refcnt == 0);
	controls++;

	/* 8. DESTROY rejects absent or foreign-wiphy awdl0 with -ENODEV. */
	reset_state();
	brcmf_awdl_enable = 0;
	op = BRCMF_VNDR_AWDL_OP_DESTROY;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -ENODEV);
	awdl_dev.ieee80211_ptr = &foreign_wdev;
	registered_awdl = &awdl_dev;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -ENODEV);
	assert(del_calls == 0 && awdl_dev.refcnt == 0);
	awdl_dev.ieee80211_ptr = &awdl_wdev;
	controls++;

	/* 9. Short payload and invalid op return -EINVAL. */
	reset_state();
	brcmf_awdl_enable = 1;
	op = BRCMF_VNDR_AWDL_OP_CREATE;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op) - 1) == -EINVAL);
	op = 99;
	assert(brcmf_cfg80211_vndr_cmds_awdl_handler(&wiphy, &primary_wdev,
						     &op, sizeof(op)) == -EINVAL);
	assert(add_calls == 0 && del_calls == 0);
	controls++;

	printf("%u AWDL runtime toggle controls passed\n", controls);
	return 0;
}
"""

MUTATIONS = {
    "drop-create-gate": (
        "vendor.c",
        "\t\tif (!READ_ONCE(brcmf_awdl_enable))\n\t\t\treturn -EOPNOTSUPP;\n",
        "",
    ),
    "gate-destroy": (
        "vendor.c",
        "\tcase BRCMF_VNDR_AWDL_OP_DESTROY:\n",
        "\tcase BRCMF_VNDR_AWDL_OP_DESTROY:\n\t\tif (!READ_ONCE(brcmf_awdl_enable))\n\t\t\treturn -EOPNOTSUPP;\n",
    ),
    "readonly-param": (
        "common.c",
        "module_param_named(awdl, brcmf_awdl_enable, int, 0644);",
        "module_param_named(awdl, brcmf_awdl_enable, int, 0444);",
    ),
    "boot-hide-cmd": (
        "cfg80211.c",
        "wiphy->n_vendor_commands = BRCMF_VNDR_CMDS_LAST - 1;",
        "wiphy->n_vendor_commands = ifp->drvr->settings->awdl_enable ? BRCMF_VNDR_CMDS_LAST - 1 : BRCMF_VNDR_CMDS_AWDL - 1;",
    ),
}


def extract_awdl_param(common_src):
    match = re.search(r"^module_param_named\(awdl,[^;]+;", common_src, re.M)
    if not match:
        raise ValueError("module_param_named(awdl, ...) not found")
    return match.group(0) + "\n"


def extract_vendor_setup(cfg_src):
    match = re.search(
        r"wiphy->vendor_commands\s*=\s*brcmf_vendor_cmds;\s*\n\s*wiphy->n_vendor_commands\s*=[^;]+;",
        cfg_src,
        re.S,
    )
    if not match:
        raise ValueError("wiphy->vendor_commands setup not found")
    return (
        "static void setup_vendor_cmds(struct wiphy *wiphy, bool awdl_boot)\n"
        "{\n"
        "\tstruct brcmf_mp_device settings = { .awdl_enable = awdl_boot };\n"
        "\tstruct brcmf_pub drvr = { .settings = &settings };\n"
        "\tstruct brcmf_if ifp_storage = { .drvr = &drvr };\n"
        "\tstruct brcmf_if *ifp = &ifp_storage;\n"
        "\t(void)ifp;\n"
        "\t" + match.group(0) + "\n"
        "}\n"
    )


def extract_awdl_handler(source):
    match = re.search(
        r"^#define BRCMF_AWDL_IFNAME\b.*?^static int brcmf_cfg80211_vndr_cmds_awdl_handler\(",
        source,
        re.M | re.S,
    )
    if not match:
        raise ValueError("brcmf_cfg80211_vndr_cmds_awdl_handler not found")
    opening = source.index("{", match.end())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start() : end] + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--out", type=Path, help="retain executable and results")
    parser.add_argument("--cc", default=os.environ.get("CC", "clang"))
    parser.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = parser.parse_args()

    sources = {
        name: (args.root / DRIVER / name).read_text()
        for name in ("vendor.c", "common.c", "cfg80211.c")
    }
    if args.mutation:
        fname, old, new = MUTATIONS[args.mutation]
        if old not in sources[fname]:
            raise RuntimeError(f"mutation {args.mutation!r} target missing in {fname}")
        sources[fname] = sources[fname].replace(old, new, 1)

    param_decl = extract_awdl_param(sources["common.c"])
    vendor_setup = extract_vendor_setup(sources["cfg80211.c"])
    handler = extract_awdl_handler(sources["vendor.c"])
    code = PREFIX + param_decl + vendor_setup + handler + MAIN

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src, exe = out / "controls.c", out / "controls"
        src.write_text(code)
        subprocess.run(
            [
                args.cc,
                "-std=gnu11",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Wno-sign-compare",
                "-Wno-unused-parameter",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all",
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        result = subprocess.run([str(exe)], capture_output=True, text=True, cwd=out)
        receipt = {
            "exit": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
            "limits": "AWDL vendor handler runs with host stubs; no firmware or radio.",
        }
        (out / "results.json").write_text(json.dumps(receipt, indent=2) + "\n")
        sys.stdout.write(result.stdout or result.stderr)
        return result.returncode != 0

    if args.out:
        return run(args.out.resolve())
    with tempfile.TemporaryDirectory(prefix="brcmf-awdl-toggle-") as out:
        return run(Path(out))


if __name__ == "__main__":
    raise SystemExit(main())
