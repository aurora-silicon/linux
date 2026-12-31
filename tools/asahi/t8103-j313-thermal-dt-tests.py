#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T8103 SoC die limits, CPU cooling cells, and J313 passive thermal zone."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ALL_BOARDS = ("t8103-j313", "t8103-j274", "t8103-j293", "t8103-j456", "t8103-j457")
OTHER_BOARDS = ("t8103-j274", "t8103-j293", "t8103-j456", "t8103-j457")
E_CPUS = ("cpu_e0", "cpu_e1", "cpu_e2", "cpu_e3")
P_CPUS = ("cpu_p0", "cpu_p1", "cpu_p2", "cpu_p3")
SOC_DIE_KEYS = ("Te3b", "Tp2b", "Tp3b", "Tp4b", "Tp5b", "Tp7b", "Tp8b", "Tp9b")
SOC_DIE_PASSIVE_MC = 94000
SOC_DIE_HOT_MC = 111000
THERMAL_NO_LIMIT = 0xFFFFFFFF


def fdtget(dtb, node, prop, kind="s"):
    result = subprocess.run(["fdtget", "-t", kind, str(dtb), node, prop],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}/{prop}: {result.stderr.strip()}")
    return result.stdout.split()


def list_children(dtb, node):
    result = subprocess.run(["fdtget", "-l", str(dtb), node],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: list {node}: {result.stderr.strip()}")
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def has_prop(dtb, node, prop):
    result = subprocess.run(["fdtget", "-p", str(dtb), node],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}: {result.stderr.strip()}")
    return prop in result.stdout.splitlines()


def has_node(dtb, node):
    result = subprocess.run(["fdtget", "-l", str(dtb), node],
                            capture_output=True, text=True)
    return result.returncode == 0


def symbol(dtb, name):
    path, = fdtget(dtb, "/__symbols__", name)
    return path


def phandle(dtb, node):
    val, = fdtget(dtb, node, "phandle", "u")
    return int(val)


def compile_dtb(tree, output, dtc, board, mutation):
    source = tree / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation == "drop-cooling-cells":
        text += "\n&cpu_p0 { /delete-property/ #cooling-cells; };\n"
    elif mutation == "drop-gpu-cooling-cells":
        text += "\n&gpu { /delete-property/ #cooling-cells; };\n"
    elif mutation == "drop-gpu-map" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { cooling-maps { /delete-node/ map2; }; }; }; };\n"
    elif mutation == "wrong-gpu-weight" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { cooling-maps { map2 { contribution = <512>; }; }; }; }; };\n"
    elif mutation == "drop-sensor-cells" and board == "t8103-j313":
        text += "\n&smc_hwmon { /delete-property/ #thermal-sensor-cells; };\n"
    elif mutation == "wrong-sensor-index" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { thermal-sensors = <&smc_hwmon 5>; }; }; };\n"
    elif mutation == "drop-sustainable-power" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { /delete-property/ sustainable-power; }; }; };\n"
    elif mutation == "drop-integral-tc" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { /delete-property/ integral-time-constant-ms; }; }; };\n"
    elif mutation == "wrong-polling-delay" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { polling-delay = <500>; }; }; };\n"
    elif mutation == "wrong-polling-delay-passive" and board == "t8103-j313":
        text += "\n/ { thermal-zones { soc-die-thermal { polling-delay-passive = <5000>; }; }; };\n"
    elif mutation == "wrong-e-cap" and board == "t8103-j313":
        text += (
            "\n/ { thermal-zones { soc-die-thermal { cooling-maps { map1 { "
            "cooling-device = <&cpu_e0 0xffffffff 4>, <&cpu_e1 0xffffffff 4>, "
            "<&cpu_e2 0xffffffff 4>, <&cpu_e3 0xffffffff 4>; "
            "}; }; }; }; };\n"
        )
    elif mutation == "spill-other-board" and board == "t8103-j293":
        text += "\n&smc_hwmon { #thermal-sensor-cells = <1>; };\n"
    elif mutation == "drop-soc-die-passive" and board == "t8103-j313":
        text += "\n&smc_hwmon { /delete-property/ apple,soc-die-passive-millicelsius; };\n"
    elif mutation == "drop-soc-die-hot" and board == "t8103-j274":
        text += "\n&smc_hwmon { /delete-property/ apple,soc-die-hot-millicelsius; };\n"
    elif mutation == "wrong-soc-die-limits" and board == "t8103-j293":
        text += (
            "\n&smc_hwmon { apple,soc-die-passive-millicelsius = <100000>; "
            "apple,soc-die-hot-millicelsius = <110000>; };\n"
        )
    elif mutation == "inverted-soc-die-limits" and board == "t8103-j456":
        text += (
            "\n&smc_hwmon { apple,soc-die-passive-millicelsius = <111000>; "
            "apple,soc-die-hot-millicelsius = <94000>; };\n"
        )

    subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text.encode("utf-8"), check=True)
    return dtb


def check_cpu_cooling_cells(dtb):
    for label in E_CPUS + P_CPUS + ("gpu",):
        node = symbol(dtb, label)
        cells = tuple(int(v) for v in fdtget(dtb, node, "#cooling-cells", "u"))
        if cells != (2,):
            raise AssertionError(f"{dtb.name}: {node}/#cooling-cells={cells}, expected (2,)")


def check_soc_die_limits(dtb):
    smc_hwmon = symbol(dtb, "smc_hwmon")
    keys = tuple(fdtget(dtb, smc_hwmon, "apple,soc-die-keys", "s"))
    if keys != SOC_DIE_KEYS:
        raise AssertionError(
            f"{dtb.name}: {smc_hwmon}/apple,soc-die-keys={keys}, expected {SOC_DIE_KEYS}"
        )

    passive = tuple(
        int(v) for v in fdtget(dtb, smc_hwmon, "apple,soc-die-passive-millicelsius", "u")
    )
    if passive != (SOC_DIE_PASSIVE_MC,):
        raise AssertionError(
            f"{dtb.name}: {smc_hwmon}/apple,soc-die-passive-millicelsius={passive}, "
            f"expected ({SOC_DIE_PASSIVE_MC},)"
        )

    hot = tuple(
        int(v) for v in fdtget(dtb, smc_hwmon, "apple,soc-die-hot-millicelsius", "u")
    )
    if hot != (SOC_DIE_HOT_MC,):
        raise AssertionError(
            f"{dtb.name}: {smc_hwmon}/apple,soc-die-hot-millicelsius={hot}, "
            f"expected ({SOC_DIE_HOT_MC},)"
        )

    if not (0 < passive[0] < hot[0] <= 150000):
        raise AssertionError(
            f"{dtb.name}: invalid SoC die limits passive={passive[0]} hot={hot[0]}"
        )


def check_j313(dtb):
    smc_hwmon = symbol(dtb, "smc_hwmon")
    sensor_cells = tuple(int(v) for v in fdtget(dtb, smc_hwmon, "#thermal-sensor-cells", "u"))
    if sensor_cells != (1,):
        raise AssertionError(f"{dtb.name}: {smc_hwmon}/#thermal-sensor-cells={sensor_cells}, expected (1,)")

    tz = "/thermal-zones/soc-die-thermal"
    if not has_node(dtb, tz):
        raise AssertionError(f"{dtb.name}: missing {tz}")

    ts = tuple(int(v) for v in fdtget(dtb, tz, "thermal-sensors", "u"))
    hwmon_ph = phandle(dtb, smc_hwmon)
    if len(ts) != 2 or ts[0] != hwmon_ph:
        raise AssertionError(f"{dtb.name}: {tz}/thermal-sensors={ts}, expected phandle {hwmon_ph}")
    sensor_idx = ts[1]

    temp_children = [c for c in list_children(dtb, smc_hwmon) if c.startswith("temperature-")]
    if sensor_idx >= len(temp_children):
        raise AssertionError(f"{dtb.name}: sensor index {sensor_idx} out of range ({len(temp_children)} temperature-* nodes)")
    target_node = temp_children[sensor_idx]
    key_id, = fdtget(dtb, f"{smc_hwmon}/{target_node}", "apple,key-id", "s")
    if target_node != "temperature-TCMb" or key_id != "TCMb":
        raise AssertionError(
            f"{dtb.name}: {tz} index {sensor_idx} resolves to {target_node} ({key_id}), expected temperature-TCMb (TCMb)"
        )

    for prop, expected in (
        ("polling-delay", (5000,)),
        ("polling-delay-passive", (500,)),
        ("integral-time-constant-ms", (20000,)),
        ("sustainable-power", (10000,)),
    ):
        val = tuple(int(v) for v in fdtget(dtb, tz, prop, "u"))
        if val != expected:
            raise AssertionError(f"{dtb.name}: {tz}/{prop}={val}, expected {expected}")

    trips = list_children(dtb, f"{tz}/trips")
    if trips != ["trip-switch-on", "trip-control"]:
        raise AssertionError(f"{dtb.name}: unexpected trips {trips}")

    for name, temp, hyst in (("trip-switch-on", 65000, 2000), ("trip-control", 95000, 2000)):
        node = f"{tz}/trips/{name}"
        if tuple(int(v) for v in fdtget(dtb, node, "temperature", "u")) != (temp,):
            raise AssertionError(f"{dtb.name}: {node}/temperature != {temp}")
        if tuple(int(v) for v in fdtget(dtb, node, "hysteresis", "u")) != (hyst,):
            raise AssertionError(f"{dtb.name}: {node}/hysteresis != {hyst}")
        if tuple(fdtget(dtb, node, "type", "s")) != ("passive",):
            raise AssertionError(f"{dtb.name}: {node}/type != passive")

    ctrl_ph = phandle(dtb, f"{tz}/trips/trip-control")

    def check_map(map_name, cpus, max_state, weight):
        node = f"{tz}/cooling-maps/{map_name}"
        if tuple(int(v) for v in fdtget(dtb, node, "trip", "u")) != (ctrl_ph,):
            raise AssertionError(f"{dtb.name}: {node}/trip does not reference trip-control")
        if tuple(int(v) for v in fdtget(dtb, node, "contribution", "u")) != (weight,):
            raise AssertionError(f"{dtb.name}: {node}/contribution != {weight}")
        expected = []
        for label in cpus:
            expected.extend([phandle(dtb, symbol(dtb, label)), THERMAL_NO_LIMIT, max_state])
        actual = [int(v) for v in fdtget(dtb, node, "cooling-device", "u")]
        if actual != expected:
            raise AssertionError(f"{dtb.name}: {node}/cooling-device={actual}, expected {expected}")

    check_map("map0", P_CPUS, THERMAL_NO_LIMIT, 1024)
    check_map("map1", E_CPUS, 3, 3072)
    check_map("map2", ("gpu",), THERMAL_NO_LIMIT, 1024)


def check_other_board(dtb):
    smc_hwmon = symbol(dtb, "smc_hwmon")
    if has_prop(dtb, smc_hwmon, "#thermal-sensor-cells"):
        raise AssertionError(f"{dtb.name}: unexpected #thermal-sensor-cells on {smc_hwmon}")
    if has_node(dtb, "/thermal-zones"):
        raise AssertionError(f"{dtb.name}: unexpected /thermal-zones node")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--mutation",
        choices=(
            "drop-cooling-cells",
            "drop-gpu-cooling-cells",
            "drop-gpu-map",
            "wrong-gpu-weight",
            "drop-sensor-cells",
            "wrong-sensor-index",
            "drop-sustainable-power",
            "drop-integral-tc",
            "wrong-polling-delay",
            "wrong-polling-delay-passive",
            "wrong-e-cap",
            "spill-other-board",
            "drop-soc-die-passive",
            "drop-soc-die-hot",
            "wrong-soc-die-limits",
            "inverted-soc-die-limits",
        ),
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = args.tree.resolve()

    try:
        for board in ALL_BOARDS:
            dtb = compile_dtb(tree, args.output, args.dtc, board, args.mutation)
            check_cpu_cooling_cells(dtb)
            check_soc_die_limits(dtb)
            if board == "t8103-j313":
                check_j313(dtb)
            elif board in OTHER_BOARDS:
                check_other_board(dtb)
            print(f"{board}: thermal DT checks PASS", flush=True)
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
