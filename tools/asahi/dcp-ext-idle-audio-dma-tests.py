#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the real dcp_audio_dma_busy() against a mock DT graph.

The firmware-27 idle power-off of an external DCP cuts its display island
with direct PMGR writes. The DP audio ADMAC and its DART sit in that island;
if either is unbound (its probe and IOMMU link will resume it) or not yet
runtime-suspended (the DART saves its registers when it suspends), the cut
turns that later register access into an SError. dcp_ext_idle_off_work()
must defer while dcp_audio_dma_busy() says so, before it touches Type-C
state or the firmware. Shared SIO and its DART may stay active outside
the display island.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCP_C = ROOT / "drivers/gpu/drm/apple/dcp.c"

MUTATIONS: dict[str, tuple[str, str]] = {
    "skip-dart": (
        "\t\t\tbusy |= dcp_island_dev_busy(dart);\n",
        "\t\t\t/* mutation: DART not checked */\n",
    ),
    "skip-admac": (
        "\t\t\tbusy |= dcp_island_dev_busy(&pdev->dev);\n",
        "\t\t\t/* mutation: ADMAC not checked */\n",
    ),
    "skip-bound": (
        "\treturn !device_is_bound(dev) || !pm_runtime_status_suspended(dev);\n",
        "\treturn !pm_runtime_status_suspended(dev);\n",
    ),
    "ignore-sio-domain": (
        "return dcp_pd_is_or_has_parent(sio_pd, dart_pd, 4);",
        "return sio_pd && dart_pd;",
    ),
    "wait-for-shared-sio": (
        "if (dcp_audio_dma_on_sio(dma)) {",
        "if (false) {",
    ),
    "leak-ep": (
        "\t\tif (busy) {\n\t\t\tof_node_put(ep);\n",
        "\t\tif (busy) {\n",
    ),
}

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define FAIL_IF(c) do { if (c) { printf("FAIL line %%d\n", __LINE__); return 1; } } while (0)

struct device_node;
struct of_phandle_args { struct device_node *np; };
struct device { bool bound, suspended; int refs; struct device_node *of_node; };
struct platform_device { struct device dev; };
struct device_node {
	const char *compat;
	struct device_node *remote, *dmas, *iommus, *power_domain;
	struct device_node *parent_pds[4];
	int power_cells;
	struct platform_device *pdev;
	int refs;
};
struct apple_dcp { struct device *dev; };

static struct device_node *eps[4];
static int n_eps;

static struct device_node *of_node_get(struct device_node *np) { if (np) np->refs++; return np; }
static void of_node_put(struct device_node *np) { if (np) np->refs--; }
static void free_device_node(struct device_node **np) { of_node_put(*np); }
#define __free(type) __attribute__((cleanup(free_##type)))
static struct device_node *next_ep(struct device_node *prev)
{
	int i = 0;

	if (prev) {
		while (eps[i] != prev)
			i++;
		of_node_put(prev);
		i++;
	}
	return i < n_eps ? of_node_get(eps[i]) : NULL;
}
#define for_each_endpoint_of_node(parent, child) \
	for ((void)(parent), child = next_ep(NULL); child; child = next_ep(child))
static struct device_node *of_graph_get_remote_port_parent(struct device_node *ep)
{
	return of_node_get(ep->remote);
}
static bool of_device_is_compatible(struct device_node *np, const char *c)
{
	return np->compat && !strcmp(np->compat, c);
}
static struct device_node *of_parse_phandle(struct device_node *np, const char *prop, int i)
{
	assert(i == 0);
	if (!strcmp(prop, "dmas"))
		return of_node_get(np->dmas);
	if (!strcmp(prop, "iommus"))
		return of_node_get(np->iommus);
	assert(!strcmp(prop, "power-domains"));
	return of_node_get(np->power_domain);
}
static int of_parse_phandle_with_args(struct device_node *np, const char *prop,
				      const char *cells_name, int index,
				      struct of_phandle_args *out)
{
	assert(!strcmp(prop, "power-domains"));
	assert(!strcmp(cells_name, "#power-domain-cells"));
	if (index < 0 || index >= 4 || !np->parent_pds[index])
		return -1;
	out->np = of_node_get(np->parent_pds[index]);
	return 0;
}
static int of_property_count_u32_elems(struct device_node *np, const char *prop)
{
	assert(!strcmp(prop, "power-domains"));
	return np->power_cells;
}
static struct platform_device *of_find_device_by_node(struct device_node *np)
{
	if (np->pdev)
		np->pdev->dev.refs++;
	return np->pdev;
}
static void put_device(struct device *dev) { dev->refs--; }
static bool device_is_bound(struct device *dev) { return dev->bound; }
static bool pm_runtime_status_suspended(struct device *dev) { return dev->suspended; }

%s

static struct platform_device admac_pdev, dart_pdev;
static struct device_node audio = { .compat = "apple,dpaudio" };
static struct device_node other = { .compat = "apple,dp-phy" };
static struct device_node admac, dart, ep_audio, ep_other, sio_pd, other_pd, display_pd;
static struct device_node sio_cpu_pd = {
	.parent_pds = { &other_pd, &sio_pd },
};
static struct device_node sio = {
	.compat = "apple,sio", .iommus = &dart, .pdev = &admac_pdev,
	.power_domain = &sio_pd, .power_cells = 1,
};

static int balanced(void)
{
	return !audio.refs && !other.refs && !admac.refs && !dart.refs &&
	       !ep_audio.refs && !ep_other.refs &&
	       !sio.refs && !sio_pd.refs && !sio_cpu_pd.refs &&
	       !other_pd.refs && !display_pd.refs &&
	       !admac_pdev.dev.refs && !dart_pdev.dev.refs;
}

static void setup(bool with_audio, bool admac_dev, bool dart_dev)
{
	n_eps = 0;
	ep_other.remote = &other;
	ep_audio.remote = &audio;
	eps[n_eps++] = &ep_other;
	if (with_audio)
		eps[n_eps++] = &ep_audio;
	audio.dmas = &admac;
	admac.iommus = &dart;
	admac.power_domain = dart.power_domain = &display_pd;
	admac.power_cells = dart.power_cells = 1;
	admac.pdev = admac_dev ? &admac_pdev : NULL;
	dart.pdev = dart_dev ? &dart_pdev : NULL;
	admac_pdev.dev = (struct device){ .bound = true, .suspended = true };
	dart_pdev.dev = (struct device){ .bound = true, .suspended = true };
}

int main(void)
{
	struct device ddev = { 0 };
	struct apple_dcp dcp = { .dev = &ddev };

	/* No dpaudio on the DCP's graph: nothing to wait for. */
	setup(false, true, true);
	FAIL_IF(dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* Bound and suspended: the cut may go ahead. */
	setup(true, true, true);
	FAIL_IF(dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* ADMAC still active (its autosuspend delay after probe). */
	setup(true, true, true);
	admac_pdev.dev.suspended = false;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* DART still active: its suspend would save registers after the cut. */
	setup(true, true, true);
	dart_pdev.dev.suspended = false;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* ADMAC not bound yet: its probe would resume both after the cut. */
	setup(true, true, true);
	admac_pdev.dev.bound = false;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* DART not bound yet. */
	setup(true, true, true);
	dart_pdev.dev.bound = false;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* An active SIO and DART on one shared domain do not pin the display. */
	setup(true, true, true);
	audio.dmas = &sio;
	sio.power_domain = &sio_pd;
	dart.power_domain = &sio_pd;
	admac_pdev.dev.suspended = dart_pdev.dev.suspended = false;
	FAIL_IF(dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* A child SIO domain whose parent is the DART domain also skips pinning. */
	sio.power_domain = &sio_cpu_pd;
	dart.power_domain = &sio_pd;
	FAIL_IF(dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* A child SIO domain paired with a display-island DART keeps the guard. */
	dart.power_domain = &display_pd;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());
	sio.power_domain = &sio_pd;

	/* A separate, ambiguous or missing domain keeps the suspend guard. */
	dart.power_domain = &display_pd;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());
	dart.power_domain = &sio_pd;
	dart.power_cells = 2;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());
	dart.power_domain = NULL;
	dart.power_cells = 0;
	FAIL_IF(!dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	/* Disabled ADMAC and DART nodes have no devices: not waited for. */
	setup(true, false, false);
	FAIL_IF(dcp_audio_dma_busy(&dcp));
	FAIL_IF(!balanced());

	return 0;
}
"""


def function(source: str, name: str) -> str:
    match = re.search(
        rf"^(?:static )?[\w\s\*]+?[\s\*]{re.escape(name)}\([^;]*?\)\n\{{",
        source,
        re.M,
    )
    assert match, f"missing function {name}"
    depth = 0
    for idx in range(match.start(), len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : idx + 1]
    raise AssertionError(f"unterminated function {name}")


def check_order(source: str) -> None:
    work = function(source, "dcp_ext_idle_off_work")
    busy = work.find("if (dcp_audio_dma_busy(dcp)) {")
    assert busy >= 0, "FAIL line 0: idle-off does not check the audio DMA"
    for later in ("scoped_guard(mutex, &dcp->hpd_mutex)", "dcp_drain_for_sleep(dcp);",
                  "dcp_s2r_ext_domains_off(dcp);"):
        pos = work.find(later)
        assert pos > busy, f"FAIL line 0: audio DMA check is not before {later}"
    branch = work[busy : work.find("return;", busy)]
    assert "mod_delayed_work(system_dfl_wq, &dcp->ext_idle_wq" in branch, \
        "FAIL line 0: a busy audio DMA does not re-arm idle-off"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=sorted(MUTATIONS), help="inject a broken mutation")
    args = parser.parse_args()

    source = DCP_C.read_text()
    check_order(source)
    extracted = "\n\n".join(
        function(source, name)
        for name in ("dcp_s2r_find_dart", "dcp_island_dev_busy",
                     "dcp_pd_is_or_has_parent", "dcp_audio_dma_on_sio",
                     "dcp_audio_dma_busy")
    )
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert old in extracted, f"mutation target missing for {args.mutation}"
        extracted = extracted.replace(old, new, 1)

    with tempfile.TemporaryDirectory(prefix="dcp-ext-idle-audio-dma-") as directory:
        c_path = Path(directory) / "audio_dma.c"
        bin_path = Path(directory) / "audio_dma"
        c_path.write_text(HARNESS % extracted)
        cc_cmd = ["cc", "-Wall", "-Wextra", "-Werror", "-O2"]
        if args.mutation:
            cc_cmd.append("-Wno-unused-function")
        subprocess.run(cc_cmd + [str(c_path), "-o", str(bin_path)], check=True)
        run = subprocess.run([str(bin_path)])
        if run.returncode != 0:
            return run.returncode if run.returncode > 0 else 1

    print("PASS dcp_ext_idle audio DMA: idle-off waits for the DP audio ADMAC and DART to be bound "
          "and suspended; shared SIO and disabled nodes skipped; references balanced")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
