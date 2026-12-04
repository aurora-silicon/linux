#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inject PMGR timeouts into the SIO engine-reset power sequence."""

import os
import re
import resource
import subprocess
import tempfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[2] / "drivers/soc/apple/sleep.c"

HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((UINT32_MAX >> (31 - (h))) & (UINT32_MAX << (l)))
#define FIELD_GET(mask, val) (((val) & (mask)) >> __builtin_ctz(mask))
#define FIELD_MAX(mask) FIELD_GET(mask, mask)
#define FIELD_PREP(mask, val) (((val) << __builtin_ctz(mask)) & (mask))

/* Registers in leaf-to-root order, as passed by the power-domain list. */
static u32 regs[3];
static unsigned int polls, fail_poll, writes_after_failure, restored[3];

struct device { unsigned int rollback_errors; };

#define dev_err(dev, ...) ((dev)->rollback_errors++)
#define usleep_range(min, max) ((void)0)
#define readl(reg) (*(u32 *)(reg))
#define readl_poll_timeout_atomic(reg, val, cond, delay, timeout) ({ \
	(val) = readl(reg); \
	(++polls == fail_poll || !(cond)) ? -ETIMEDOUT : 0; \
})

/* DEFINES */

static void writel(u32 value, u32 *reg)
{
	if (value != PS_ENGINE_RESET_4 && value != PS_ENGINE_RESET_0)
		assert(!(value & (PS_FLAGS | PS_BUSY | PS_ACTUAL)));
	if (fail_poll && polls >= fail_poll) {
		assert(writes_after_failure < 3);
		restored[writes_after_failure++] = reg - regs;
	}
	*reg = (value & ~(PS_FLAGS | PS_ACTUAL)) | (*reg & PS_FLAGS & ~value);
	if (!(value & PS_AUTO_ENABLE))
		*reg |= FIELD_PREP(PS_ACTUAL, FIELD_GET(PS_TARGET, value));
}

/* FUNCTIONS */

int main(void)
{
	const u32 initial[] = { PS_TARGET | PS_ACTUAL, PS_TARGET | PS_ACTUAL,
				PS_TARGET | PS_AUTO_ENABLE };
	void *domains[] = { &regs[0], &regs[1], &regs[2] };

	for (fail_poll = 0; fail_poll <= 9; fail_poll++) {
		unsigned int touched = fail_poll <= 6 ? (fail_poll + 1) / 2 : 3;
		struct device dev = {};
		int ret;

		polls = writes_after_failure = 0;
		for (unsigned int i = 0; i < 3; i++)
			regs[i] = initial[i] | PS_FLAGS;
		ret = sleep_engine_reset_power(&dev, domains, 3);
		assert(ret == (fail_poll ? -ETIMEDOUT : 0));
		assert(!dev.rollback_errors);
		assert(writes_after_failure == touched);
		for (unsigned int i = 0; i < touched; i++)
			assert(restored[i] == touched - i - 1);
		for (unsigned int i = 0; i < 3; i++) {
			u32 mask = PS_RESET | PS_BUSY | PS_AUTO_ENABLE | PS_TARGET;

			assert((regs[i] & mask) == (initial[i] & mask));
			if (fail_poll && i >= touched)
				assert(regs[i] == (initial[i] | PS_FLAGS));
		}
	}
	puts("SIO engine reset: success and all 9 timeout points passed");
	return 0;
}
"""


def main():
    source = SOURCE.read_text()
    names = ("PS_(?:FLAGS|ACTUAL|TARGET|BUSY|RESET|AUTO_ENABLE|ENGINE_RESET_[40])"
             "|ENGINE_RESET_PS")
    defines = re.findall(rf"^#define (?:{names})\s+[^\n]+", source, re.M)
    start = source.index("static int sleep_engine_reset_wait(")
    end = source.index("/* A domain of the PMGR block", start)
    code = HARNESS.replace("/* DEFINES */", "\n".join(defines))
    code = code.replace("/* FUNCTIONS */", source[start:end])

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tempfile.TemporaryDirectory(prefix="sio-engine-reset-") as output:
        program = Path(output) / "engine-reset.c"
        binary = program.with_suffix("")
        program.write_text(code)
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", str(program), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
