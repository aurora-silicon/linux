# G15C Single-Variable Render UMA Active-Seed Diagnostic

This directory documents the A/B run checklist and arm validator for the
single-variable G15C render UMA active-seed diagnostic on branch
`diag/g16-g15c-render-uma-128m`.

## 1. Experimental Isolation

Both arms run on the same kernel with identical backing, VA placement,
freelist ring, memory charge, and idle-shrink state on base local slots
`0..BASE_PB_SLOTS`:

| Property | Arm A (`8192`, control) | Arm B (`32768`, test) |
|---|---|---|
| `g16_render_uma_diag_seeds` | `8192` | `32768` |
| `g16_vertex_clustering` | `1` (matched) | `1` (matched) |
| Local slot 0 VA (`pool` + `freelist`) | `[0x70d0000000, 0x70d8400000)` | `[0x70d0000000, 0x70d8400000)` |
| Local slot 1 VA (`pool` + `freelist`) | `[0x70e0000000, 0x70e8400000)` | `[0x70e0000000, 0x70e8400000)` |
| Backing / freelist ring | `128 MiB` / `4 MiB` (`+0x1c = 0x80000`) | `128 MiB` / `4 MiB` (`+0x1c = 0x80000`) |
| Idle shrink | Disabled (`shrink=false`) | Disabled (`shrink=false`) |
| Memory charge delta (`object.rs`) | `+199.75 MiB` full / `+247.75 MiB` shrunk | `+199.75 MiB` full / `+247.75 MiB` shrunk |
| **Only variable (`active_seeds`)** | **`8192`** (`+0x24/+0x2c = 8192`, `+0x48 = 128`, 16 rows) | **`32768`** (`+0x24/+0x2c = 32768`, `+0x48 = 512`, 64 rows) |

Unchanged in both arms: `supports_render_scs = false`, extension PB slots
`2..5` (`Placement::Base`), scheduling, tiling settings, barriers, and `CT`.

## 2. Run Procedure (Stop-at-First-Fault)

Stop immediately on the first GPU timeout, recovery, or client error
(`recoveries` or `hang_kills` delta > 0, or non-zero workload exit). Capture
`stats_after.txt` and `dmesg_delta.txt` immediately; do not retry past a fault.

### Preflight (once per boot)

```bash
uname -r
test -r /sys/module/asahi/parameters/g16_render_uma_diag_seeds
test -r /sys/module/asahi/parameters/g16_vertex_clustering
sudo test -r /sys/kernel/debug/aurora-g16/stats
# Invalid values must be rejected with -EINVAL:
echo 16384 | sudo tee /sys/module/asahi/parameters/g16_render_uma_diag_seeds \
  && echo "UNEXPECTED" || echo "EINVAL_OK"
```

### Run One Arm (Arm A with `SEEDS=8192`, then Arm B with `SEEDS=32768`)

Keep the workload invocation identical between Arm A and Arm B:

```bash
ARM="A"            # "A" for 8192, "B" for 32768
SEEDS="8192"       # 8192 (Arm A) or 32768 (Arm B)
OUT="/tmp/g15c-uma-diag-${ARM}-${SEEDS}"
mkdir -p "${OUT}"

# 1. Configure matched clustering + arm seeds and confirm readback
echo 1          | sudo tee /sys/module/asahi/parameters/g16_vertex_clustering >/dev/null
echo "${SEEDS}" | sudo tee /sys/module/asahi/parameters/g16_render_uma_diag_seeds >/dev/null
printf 'vertex_clustering=%s\nrender_uma_diag_seeds=%s\n' \
  "$(cat /sys/module/asahi/parameters/g16_vertex_clustering)" \
  "$(cat /sys/module/asahi/parameters/g16_render_uma_diag_seeds)" | tee "${OUT}/params_before.txt"

# 2. Capture pre-arm debugfs stats and kernel log line count
sudo cat /sys/kernel/debug/aurora-g16/stats > "${OUT}/stats_before.txt"
BEFORE_LINES=$(dmesg | wc -l)

# 3. Launch ONE fresh target process (fresh DRM fd -> fresh VM), stop on first fault
set +e
timeout --signal=TERM 60s \
  vkmark --winsys headless --size 1920x1080 \
    -b vertex:duration=10000 \
    -b shading:duration=10000 \
  > "${OUT}/vkmark.log" 2>&1
RC=$?
set -e
echo "vkmark_rc=${RC}" | tee "${OUT}/rc.txt"

# 4. Capture post-arm debugfs stats, params, and dmesg delta immediately
sudo cat /sys/kernel/debug/aurora-g16/stats > "${OUT}/stats_after.txt"
printf 'vertex_clustering=%s\nrender_uma_diag_seeds=%s\n' \
  "$(cat /sys/module/asahi/parameters/g16_vertex_clustering)" \
  "$(cat /sys/module/asahi/parameters/g16_render_uma_diag_seeds)" > "${OUT}/params_after.txt"
dmesg | tail -n +$((BEFORE_LINES + 1)) > "${OUT}/dmesg_delta.txt"

grep -E '^(render_uma_diag:|render_uma_vm:|recoveries:|hang_kills:|publications:)' "${OUT}/stats_after.txt"
grep 'G16: render UMA diag:' "${OUT}/dmesg_delta.txt" || true
```

### Validate Both Arms

```bash
python3 validate_arms.py \
  /tmp/g15c-uma-diag-A-8192/stats_before.txt \
  /tmp/g15c-uma-diag-A-8192/stats_after.txt \
  --expected-active 8192 \
  --dmesg /tmp/g15c-uma-diag-A-8192/dmesg_delta.txt

# Pass Arm A's accepted vm=<ID> as --other-vm when validating Arm B:
python3 validate_arms.py \
  /tmp/g15c-uma-diag-B-32768/stats_before.txt \
  /tmp/g15c-uma-diag-B-32768/stats_after.txt \
  --expected-active 32768 \
  --other-vm <VM_A_ID> \
  --dmesg /tmp/g15c-uma-diag-B-32768/dmesg_delta.txt
```

### Restore Stock Defaults After Both Arms

```bash
echo 0  | sudo tee /sys/module/asahi/parameters/g16_render_uma_diag_seeds >/dev/null
echo -1 | sudo tee /sys/module/asahi/parameters/g16_vertex_clustering >/dev/null
```

## 3. Mandatory Arm Acceptance Rules

An arm is **ACCEPTED** only if every rule below holds; otherwise mark it
**EXCLUDED** and do not interpret its pass/fail outcome:

1. **Fresh target VM per arm:** Exactly one new `vm <ID>` appears in
   `stats_after.txt` (absent from `stats_before.txt`), and `vm_A != vm_B`.
2. **Same `(vm, seq)` throughout collection:** Every mid-run snapshot (if any)
   and `stats_after.txt` report the same `(vm, seq)` pair for the target VM,
   matching `G16: render UMA diag: vm=<ID>` in `dmesg_delta.txt`.
3. **Zero `evicted` delta during each run:** `evicted_after - evicted_before == 0`
   in `render_uma_diag:`. The bounded table holds 16 VMs; a VM evicted and
   later reinserted loses its prior mixed-use history and could falsely report
   `arm clean_base`, so any non-zero eviction delta must be rejected.
4. **Intended mode, backing, and active seeds:** `render_uma_diag: param` and
   the target `render_uma_vm:` row report `mode diag backing 32768` with
   `active 8192` (Arm A) or `active 32768` (Arm B), and `dmesg_delta.txt`
   confirms `128 MiB` backing, `4096 KiB` freelist (`records=0x80000`),
   `row_words=128` (A) / `512` (B), and `shrink=false`.
5. **Nonzero base flights and renders:** `base_flights[0] + base_flights[1] > 0`
   and `base_renders[0] + base_renders[1] > 0`.
6. **Base-only execution (`arm == clean_base`):** `ext_flights == 0`,
   `ext_renders == 0`, `ext_hw_mask == 0x0`, `scs_flights == 0`, and
   `arm clean_base`. Any `excluded_mixed`, `excluded_ext_only`, `excluded_scs`,
   or `excluded_unknown` arm is **EXCLUDED**.
7. **Matched clustering policy:** `g16_vertex_clustering == 1` confirmed before
   and after both arms.

## 4. Interpretation Matrix (Only When Both Arms Are `ACCEPTED`)

- **Arm A (`8192`) faults and Arm B (`32768`) passes:** Isolates active render
  UMA seed count (`8192` -> `32768`) as the causal lever under fixed backing,
  VA placement, freelist ring, and shrink state.
- **Both Arm A (`8192`) and Arm B (`32768`) fault:** Rules out active render
  UMA seed count (`8192` -> `32768`) alone as sufficient.
- **Both Arm A (`8192`) and Arm B (`32768`) pass (while stock `0` faults):**
  Points to the shared backing/placement/ring/shrink difference rather than
  active seed count.
