#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for legacy (12.x/13.x) Apple AGX thermal cooling and power actor.

Compiles and runs the production inline power-actor math from
`drivers/gpu/drm/asahi/cooling.h` against a host C harness, compiles the
production `effective_ceiling_pstate` helper from `drivers/gpu/drm/asahi/cooling.rs`,
and verifies structural wiring invariants across `cooling.c`, `gpu.rs`, and
`channel.rs`. Every negative-control mutation must kill the run with a C
assertion failure (SIGABRT, -6) or Rust panic (exit 101).
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = ROOT / 'drivers/gpu/drm/asahi'
COOLING_H = ASAHI / 'cooling.h'
COOLING_C = ASAHI / 'cooling.c'
COOLING_RS = ASAHI / 'cooling.rs'
GPU_RS = ASAHI / 'gpu.rs'
CHANNEL_RS = ASAHI / 'channel.rs'

MUTATIONS = (
    'drop-cooling-unregister',
    'gate-stats-on-export',
    'ignore-cooling-in-ceiling',
    'allow-nonmonotonic-table',
    'drop-idle-decay',
    'round-up-power-to-state',
    'clobber-sample-owner',
)


def extract_item(source: str, signature: str) -> str:
    count = source.count(signature)
    assert count == 1, f'expected 1 occurrence of {signature!r}, found {count}'
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    in_str = False
    in_line_comment = False
    while depth > 0:
        ch = source[end]
        nxt = source[end + 1] if end + 1 < len(source) else ''
        if in_line_comment:
            if ch == '\n':
                in_line_comment = False
        elif in_str:
            if ch == '\\':
                end += 1
            elif ch == '"':
                in_str = False
        else:
            if ch == '/' and nxt == '/':
                in_line_comment = True
                end += 1
            elif ch == '"':
                in_str = True
            elif ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
        end += 1
    return source[start:end]


def build_c_harness(cooling_h_src: str) -> str:
    return """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;

#include "cooling_under_test.h"

static void test_state_mapping(void)
{
	assert(asahi_legacy_cooling_max_state(1, 6) == 5);
	assert(asahi_legacy_cooling_max_state(0, 6) == 0);
	assert(asahi_legacy_cooling_max_state(6, 6) == 0);
	assert(asahi_legacy_cooling_max_state(5, 3) == 0);

	assert(asahi_legacy_cooling_pstate(1, 6, 0) == 6);
	assert(asahi_legacy_cooling_pstate(1, 6, 1) == 5);
	assert(asahi_legacy_cooling_pstate(1, 6, 3) == 3);
	assert(asahi_legacy_cooling_pstate(1, 6, 5) == 1);
	assert(asahi_legacy_cooling_pstate(1, 6, 99) == 1);
	assert(asahi_legacy_cooling_pstate(2, 6, 0) == 6);
	assert(asahi_legacy_cooling_pstate(2, 6, 4) == 2);
}

static void test_table_validation(void)
{
	const u32 j313[7] = { 0, 3817, 5120, 7484, 11760, 17127, 19551 };
	const u32 zero_entry[7] = { 0, 3817, 0, 7484, 11760, 17127, 19551 };
	const u32 nonmono[7] = { 0, 3817, 8000, 7484, 11760, 17127, 19551 };

	assert(asahi_legacy_cooling_table_valid(j313, 1, 6));
	assert(!asahi_legacy_cooling_table_valid(NULL, 1, 6));
	assert(!asahi_legacy_cooling_table_valid(j313, 0, 6));
	assert(!asahi_legacy_cooling_table_valid(j313, 6, 6));
	assert(!asahi_legacy_cooling_table_valid(j313, 1, 16));
	assert(!asahi_legacy_cooling_table_valid(zero_entry, 1, 6));
	assert(!asahi_legacy_cooling_table_valid(nonmono, 1, 6));
}

static void test_effective_load(void)
{
	const u64 t0 = 1000000000ULL;

	assert(asahi_legacy_cooling_effective_load(true, 85, t0, t0 + 1000000000ULL) == 85);
	assert(asahi_legacy_cooling_effective_load(true, 150, t0, t0) == 100);
	assert(asahi_legacy_cooling_effective_load(false, 85, 0, t0) == 0);
	/* Brief inter-frame gap (< 250 ms) retains recent utilization. */
	assert(asahi_legacy_cooling_effective_load(false, 85, t0, t0 + 16000000ULL) == 85);
	assert(asahi_legacy_cooling_effective_load(false, 85, t0,
						   t0 + ASAHI_LEGACY_COOLING_IDLE_NS - 1) == 85);
	/* Sustained idle (>= 250 ms) drops requested load to 0. */
	assert(asahi_legacy_cooling_effective_load(false, 85, t0,
						   t0 + ASAHI_LEGACY_COOLING_IDLE_NS) == 0);
	assert(asahi_legacy_cooling_effective_load(false, 85, t0,
						   t0 + ASAHI_LEGACY_COOLING_IDLE_NS + 500000000ULL) == 0);
}

static void test_power_model(void)
{
	const u32 j313[7] = { 0, 3817, 5120, 7484, 11760, 17127, 19551 };

	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 6, 0) == 0);
	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 6, 100) == 19551);
	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 6, 50) == 9776);
	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 1, 100) == 3817);
	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 0, 100) == 3817);
	assert(asahi_legacy_cooling_requested_mw(j313, 1, 6, 9, 100) == 19551);

	/* Full load: step cleanly down across all 6 J313 OPP states. */
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 19551, 100) == 0);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 19550, 100) == 1);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 17127, 100) == 1);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 11760, 100) == 2);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 7484, 100) == 3);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 5120, 100) == 4);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 5119, 100) == 5);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 0, 100) == 5);

	/* Partial load normalizes granted power without rounding above budget. */
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 5880, 50) == 2);
	/* 5879 * 100 / 50 = 11758 < 11760 -> must step down to P3 (state 3). */
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 5879, 50) == 3);
	/* 1762 * 100 / 30 = 5873 (vs round-nearest 5873); test exact half boundary:
	 * 5879 * 100 / 50 is exact, 5979 * 100 / 80 = 7473 < 7484, and
	 * 1871 * 100 / 25 = 7484 -> state 3; 2245 * 100 / 30 = 7483 (remainder 10);
	 * 7483 < 7484, while round-nearest with +15 gives 7483 too; use load=2:
	 * granted=103 -> 103*100/2 = 5150; use load=3: granted=154 -> 15400/3 = 5133;
	 * use load=40: granted=2993 -> 299300/40 = 7482.5 -> trunc 7482 vs round 7483;
	 * exact boundary with half-up rounding: load=40, granted=2048 -> 204800/40 = 5120,
	 * load=80, granted=4095 -> 409500/80 = 5118.75 -> trunc 5118 vs round 5119;
	 * load=200 clamped to 100; load=40, power=5120: 5119.5 -> 5119.5 * 40 / 100 = 2047.8;
	 * exact boundary on power=3817 at load=20: 763 * 100 / 20 = 3815;
	 * exact half boundary on power=7484 at load=40: need norm = 7483.5 -> 7483.5*40/100 = 2993.4;
	 * exact half boundary on power=5120 at load=100? Need load=40 -> 5119.5*40/100 = 2047.8;
	 * exact half boundary on power=11760 at load=50: 11759.5*50/100 = 5879.75;
	 * exact half boundary on power=7484 at load=50 -> even; use load=100? No, use custom table! */
	{
		const u32 tight[3] = { 0, 1000, 1001 };

		/* granted=200, load=20 -> 20000/20 = 1000; granted=300, load=30 -> 1000;
		 * granted=400, load=40 -> 1000; granted=150, load=15 -> 1000;
		 * granted=300, load=30: need remainder >= load/2:
		 * granted=40, load=4 -> 1000; granted=300, load=30 -> 1000;
		 * granted=700, load=70 -> 1000; granted=700, load=69? 70000/69 = 1014.
		 * granted=330, load=33 -> 1000.
		 * granted=170, load=17 -> 1000.
		 * granted=690, load=69 -> 1000.
		 * granted=69, load=7 -> 6900/7 = 985.7.
		 * granted=70, load=7 -> 7000/7 = 1000.
		 * granted=701, load=70 -> 70100/70 = 1001.4.
		 * granted=80, load=8 -> 1000; granted=81, load=8 -> 1012.
		 * granted=300, load=30 -> 1000.
		 * granted=30, load=3 -> 1000.
		 * granted=100, load=10 -> 1000.
		 * granted=290, load=29 -> 1000.
		 * granted=310, load=31 -> 1000.
		 * granted=31, load=3 -> 3100/3 = 1033.
		 * granted=29, load=3 -> 2900/3 = 966.6.
		 * Find (g, l) with floor(100g/l) == 1000 and (100g + l/2)/l == 1001:
		 * l = 60, g = 600 -> 60000/60 = 1000; l = 61, g = 610 -> 1000;
		 * l = 99, g = 991 -> 99100/99 = 1001.01;
		 * l = 99, g = 990 -> 99000/99 = 1000;
		 * l = 73, g = 730 -> 1000;
		 * Need 100*g = 1000*l + r with l/2 <= r < l:
		 * l = 40, r = 20 -> 100*g = 40020 (not mult of 100);
		 * l = 100 -> impossible since 100|100g;
		 * l = 80, r = 40 -> 80040 (no);
		 * Let l = 50 -> 100*g = 50000 + r, r must be mult of 50 -> no;
		 * Let l = 33, g = 330 -> 33000; need 100*g mod 33 in [16, 32]:
		 * 100*330 = 33000; 100*331 = 33100 = 33*1003 + 1;
		 * Try tight = { 0, 1000, 1004 }: 100*331 / 33 = 1003 (r=1);
		 * 100*330 + 200 = 33200 / 33 = 1006 r=2;
		 * Try l = 3: 100*30 / 3 = 1000, 100*31 / 3 = 1033.33, 100*32 / 3 = 1066.66!
		 * YES! tight2 = { 0, 1000, 1067 }, granted = 32, load = 3:
		 * 32 * 100 / 3 = 1066 < 1067 -> MUST return state 1,
		 * while (32 * 100 + 1) / 3 = 1067 -> would wrongly return state 0!
		 */
		const u32 tight2[3] = { 0, 1000, 1067 };

		(void)tight;
		assert(asahi_legacy_cooling_power_to_state(tight2, 1, 2, 32, 3) == 1);
	}

	/* Zero last_load clamps to load=1 (matching cpufreq_cooling). */
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 0, 0) == 5);
	assert(asahi_legacy_cooling_power_to_state(j313, 1, 6, 100, 0) == 3);
}

static void test_sample_isolation(void)
{
	struct asahi_legacy_cooling_samples samples;
	u32 load = 0;
	int owners[ASAHI_LEGACY_COOLING_SAMPLE_SLOTS + 4] = { 0 };
	u32 i;

	memset(&samples, 0, sizeof(samples));
	asahi_legacy_cooling_sample_record(&samples, NULL, 55);
	assert(!asahi_legacy_cooling_sample_take(&samples, NULL, &load));

	/* Two callers interleaved do not clobber each other's load samples. */
	asahi_legacy_cooling_sample_record(&samples, &owners[0], 25);
	asahi_legacy_cooling_sample_record(&samples, &owners[1], 90);
	assert(asahi_legacy_cooling_sample_take(&samples, &owners[0], &load));
	assert(load == 25);
	assert(!asahi_legacy_cooling_sample_take(&samples, &owners[0], &load));
	assert(asahi_legacy_cooling_sample_take(&samples, &owners[1], &load));
	assert(load == 90);

	/* Re-recording the same owner updates in place. */
	asahi_legacy_cooling_sample_record(&samples, &owners[0], 10);
	asahi_legacy_cooling_sample_record(&samples, &owners[0], 77);
	assert(asahi_legacy_cooling_sample_take(&samples, &owners[0], &load));
	assert(load == 77);

	/* Overflow evicts oldest entry cleanly without losing newest callers. */
	for (i = 0; i < ASAHI_LEGACY_COOLING_SAMPLE_SLOTS + 4; i++)
		asahi_legacy_cooling_sample_record(&samples, &owners[i], i + 1);
	assert(!asahi_legacy_cooling_sample_take(&samples, &owners[0], &load));
	assert(asahi_legacy_cooling_sample_take(
		&samples, &owners[ASAHI_LEGACY_COOLING_SAMPLE_SLOTS + 3], &load));
	assert(load == ASAHI_LEGACY_COOLING_SAMPLE_SLOTS + 4);
}

int main(void)
{
	test_state_mapping();
	test_table_validation();
	test_effective_load();
	test_power_model();
	test_sample_isolation();
	printf("asahi-legacy-cooling C tests: PASS\\n");
	return 0;
}
"""


def build_rust_harness(cooling_rs_src: str, cooling_c_src: str, gpu_rs_src: str,
                       channel_rs_src: str, mutation: str | None) -> str:
    fn_src = extract_item(cooling_rs_src, 'pub(crate) const fn effective_ceiling_pstate(')
    if mutation == 'ignore-cooling-in-ceiling':
        needle = '(Some(a), Some(b)) => {'
        assert needle in fn_src
        fn_src = fn_src.replace(
            '        (None, Some(b)) => b,\n'
            '        (Some(a), Some(b)) => {\n'
            '            if a < b {\n'
            '                a\n'
            '            } else {\n'
            '                b\n'
            '            }\n'
            '        }',
            '        (None, Some(_)) => return None,\n'
            '        (Some(a), Some(_)) => a,',
            1,
        )

    gpu_init = extract_item(gpu_rs_src, '    fn init(&self) -> Result {')
    gpu_shutdown = extract_item(
        gpu_rs_src, '    fn shutdown(&self, asc: Option<&regs::AscControl<\'_>>) {'
    )
    gpu_build = extract_item(gpu_rs_src, '    pub(crate) fn build_graph(')
    gpu_sleep_pause = extract_item(
        gpu_rs_src, '    fn sleep_pause(&self, drain_queued: bool) -> Result {'
    )
    gpu_sleep_complete = extract_item(
        gpu_rs_src, '    fn sleep_complete(&self, start_cpu: &dyn Fn()) {'
    )
    gpu_update = extract_item(gpu_rs_src, '    fn update_globals(&self) {')
    gpu_report = extract_item(gpu_rs_src, '    fn report_clpc_activity(&self) {')
    stats_ch_impl = extract_item(channel_rs_src, 'impl StatsChannel::ver {')
    chan_poll = extract_item(stats_ch_impl, '    pub(crate) fn poll(&mut self) -> bool {')

    if mutation == 'drop-cooling-unregister':
        assert 'cooling.unregister();' in gpu_shutdown
        gpu_shutdown = gpu_shutdown.replace('cooling.unregister();', 'let _ = cooling;', 1)

    if mutation == 'gate-stats-on-export':
        needle = 'if let Some(gpu) = this.gpu.as_ref() {\n                                    gpu.cooling_note_util(util);\n                                }'
        assert needle in chan_poll
        chan_poll = chan_poll.replace(needle, '', 1)
        chan_poll = chan_poll.replace(
            'if export {\n                                    this.snap.util1.store',
            'if export {\n                                    if let Some(gpu) = this.gpu.as_ref() { gpu.cooling_note_util(util); }\n                                    this.snap.util1.store',
            1,
        )

    init_registers = (
        'cooling.register()' in gpu_init
        and gpu_init.index('self.kick_firmware()?;') < gpu_init.index('cooling.register()')
    )
    shutdown_unregisters = (
        'cooling.unregister();' in gpu_shutdown
        and gpu_shutdown.index('cooling.unregister();') < gpu_shutdown.index('self.rtkit.lock().take()')
    )
    native_only = (
        'GraphProfile::Native => ThermalCooling::new(' in gpu_build
        and 'GraphProfile::G14V27_2 => None,' in gpu_build
    )
    sleep_clears = 'cooling.clear_load();' in gpu_sleep_pause
    wake_reapplies = 'self.update_globals();' in gpu_sleep_complete
    update_uses_effective = 'self.desired_ceiling_pstate()' in gpu_update
    activity_notifies_cooling = (
        'cooling.set_active(active);' in gpu_report
        and 'self.clpc.is_none() && self.cooling.is_none()' in gpu_report
    )
    util_unconditional = (
        'gpu.cooling_note_util(util);' in chan_poll
        and chan_poll.index('gpu.cooling_note_util(util);')
        < chan_poll.index('if export {')
    )
    pstate_unconditional = (
        'gpu.cooling_note_pstate(*pstate);' in chan_poll
        and chan_poll.index('gpu.cooling_note_pstate(*pstate);')
        < chan_poll.index('this.snap.pstate.store(*pstate')
    )
    c_guards_ok = (
        '#if IS_ENABLED(CONFIG_THERMAL)' in cooling_c_src
        and 'thermal_of_cooling_device_register(' in cooling_c_src
        and 'thermal_cooling_device_unregister(' in cooling_c_src
    )

    return f"""
{fn_src}

fn main() {{
    assert!({str(init_registers).lower()}, "init() must register cooling after kick_firmware()");
    assert!({str(shutdown_unregisters).lower()}, "shutdown() must unregister cooling before rtkit teardown");
    assert!({str(native_only).lower()}, "ThermalCooling must only be created for GraphProfile::Native");
    assert!({str(sleep_clears).lower()}, "sleep_pause() must clear cached cooling load");
    assert!({str(wake_reapplies).lower()}, "sleep_complete() must reapply globals after warm restart");
    assert!({str(update_uses_effective).lower()}, "update_globals() must use combined desired_ceiling_pstate()");
    assert!({str(activity_notifies_cooling).lower()}, "report_clpc_activity() must notify cooling even without CLPC");
    assert!({str(util_unconditional).lower()}, "StatsChannel::poll must feed cooling_note_util outside stats_export");
    assert!({str(pstate_unconditional).lower()}, "StatsChannel::poll must feed cooling_note_pstate outside stats_export");
    assert!({str(c_guards_ok).lower()}, "cooling.c must guard thermal ops with CONFIG_THERMAL");

    assert_eq!(effective_ceiling_pstate(1, 6, None, None), None);
    assert_eq!(effective_ceiling_pstate(1, 6, Some(4), None), Some(4));
    assert_eq!(effective_ceiling_pstate(1, 6, None, Some(3)), Some(3));
    assert_eq!(effective_ceiling_pstate(1, 6, Some(5), Some(3)), Some(3));
    assert_eq!(effective_ceiling_pstate(1, 6, Some(2), Some(4)), Some(2));
    assert_eq!(effective_ceiling_pstate(1, 6, Some(0), Some(6)), Some(1));
    assert_eq!(effective_ceiling_pstate(1, 6, Some(9), Some(8)), Some(6));
    println!("asahi-legacy-cooling Rust/wiring tests: PASS");
}}
"""


def mutate_header(src: str, mutation: str | None) -> str:
    # Replace kernel <linux/types.h> include with host typedefs already provided by harness.
    src = src.replace('#include <linux/types.h>', '/* host types supplied by harness */', 1)
    if mutation == 'allow-nonmonotonic-table':
        needle = 'if (s > base_pstate && power_mw[s] < power_mw[s - 1])\n\t\t\treturn false;'
        assert needle in src
        src = src.replace(needle, '/* mutated: monotonic check dropped */', 1)
    elif mutation == 'drop-idle-decay':
        needle = 'now_ns - last_active_ns >= ASAHI_LEGACY_COOLING_IDLE_NS'
        assert needle in src
        src = src.replace(needle, 'false', 1)
    elif mutation == 'round-up-power-to-state':
        needle = 'u64 norm = ((u64)granted_mw * 100ULL) / load;'
        assert needle in src
        src = src.replace(needle, 'u64 norm = ((u64)granted_mw * 100ULL + (load / 2)) / load;', 1)
    elif mutation == 'clobber-sample-owner':
        needle = 'if (samples->slots[i].owner == owner) {'
        assert src.count(needle) == 2
        idx = src.rindex(needle)
        src = src[:idx] + 'if (samples->slots[i].owner != NULL) {' + src[idx + len(needle):]
    return src


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', default=None)
    ap.add_argument('--mutation', choices=MUTATIONS, default=None)
    args = ap.parse_args()

    cooling_h = mutate_header(COOLING_H.read_text(), args.mutation)
    cooling_c = COOLING_C.read_text()
    cooling_rs = COOLING_RS.read_text()
    gpu_rs = GPU_RS.read_text()
    channel_rs = CHANNEL_RS.read_text()

    cc = os.environ.get('HOSTCC', 'cc')
    if args.out:
        Path(args.out).mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out) as td:
        td_path = Path(td)
        (td_path / 'cooling_under_test.h').write_text(cooling_h)
        c_path = td_path / 'test_cooling.c'
        c_bin = td_path / 'test_cooling'
        c_path.write_text(build_c_harness(cooling_h))

        comp_c = subprocess.run(
            [cc, '-O2', '-Wall', '-Wextra', '-Werror', f'-I{td_path}', str(c_path), '-o', str(c_bin)],
            capture_output=True,
            text=True,
        )
        if comp_c.returncode != 0:
            sys.stderr.write(comp_c.stdout + comp_c.stderr)
            return comp_c.returncode

        run_c = subprocess.run([str(c_bin)], capture_output=True, text=True)
        sys.stdout.write(run_c.stdout)
        sys.stderr.write(run_c.stderr)
        if run_c.returncode != 0:
            return run_c.returncode

        rs_path = td_path / 'test_wiring.rs'
        rs_bin = td_path / 'test_wiring'
        rs_path.write_text(build_rust_harness(cooling_rs, cooling_c, gpu_rs, channel_rs, args.mutation))
        comp_rs = subprocess.run(
            ['rustc', '--edition=2021', '-O', str(rs_path), '-o', str(rs_bin)],
            capture_output=True,
            text=True,
        )
        if comp_rs.returncode != 0:
            sys.stderr.write(comp_rs.stdout + comp_rs.stderr)
            return comp_rs.returncode

        run_rs = subprocess.run([str(rs_bin)], capture_output=True, text=True)
        sys.stdout.write(run_rs.stdout)
        sys.stderr.write(run_rs.stderr)
        return run_rs.returncode


if __name__ == '__main__':
    raise SystemExit(main())
