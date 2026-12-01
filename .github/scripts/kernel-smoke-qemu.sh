#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Boot a release kernel under QEMU (virt machine) and load every module it ships.
#
# Usage: kernel-smoke-qemu.sh <Image.gz> <modules.tar.zst> <busybox> <outdir>
# SMOKE_SHARDS selects the number of simultaneous QEMU guests (default: one).
#
# Loading a KUnit module runs its suites, so this also runs every KUnit suite the
# configuration builds as a module. The Apple drivers find no hardware under
# QEMU and only register themselves; real hardware is covered by the lab gate.
#
# .github/scripts/kernel-smoke-expected.txt lists modules that are not loaded
# (skip) or are known not to load or to fail under QEMU (fail), and KUnit suites
# known to fail (kunit), each with a reason. A module whose init returns -ENODEV
# or -ENXIO (no such device: it probed for hardware QEMU does not have) counts as
# loaded correctly. Anything else that fails to load, hangs, oopses, warns or
# panics fails the run.

set -euo pipefail

IMG=$(realpath "$1")
MODS=$(realpath "$2")
BUSYBOX=$(realpath "$3")
OUT=$(realpath -m "$4")
HERE=$(dirname "$(realpath "$0")")
EXPECTED=$HERE/kernel-smoke-expected.txt
QEMU_TIMEOUT=${QEMU_TIMEOUT:-9000}
# Per-module watchdog. Compute-heavy KUnit suites (raid6) need more than two
# minutes under emulation on the hosted ARM runners.
MOD_TIMEOUT=${MOD_TIMEOUT:-300}
if [[ ! "$MOD_TIMEOUT" =~ ^[0-9]+$ ]]; then
	echo "MOD_TIMEOUT must be a whole number of seconds" >&2
	exit 2
fi

SHARDS=${SMOKE_SHARDS:-1}
if [[ ! "$SHARDS" =~ ^([1-9]|1[0-6])$ ]]; then
	echo "SMOKE_SHARDS must be between 1 and 16" >&2
	exit 2
fi

mkdir -p "$OUT"
R=$(mktemp -d "$OUT/initramfs.XXXXXX")
trap 'rm -rf "$R"' EXIT

# Provide the kernel module helper as well as the init script's applets.
mkdir -p "$R"/{bin,sbin,usr/bin,usr/sbin,dev,proc,sys,tmp,etc}
install -m 0755 "$BUSYBOX" "$R/bin/busybox"
ln -s /bin/busybox "$R/sbin/modprobe"
ln -s /bin/busybox "$R/usr/sbin/modprobe"
tar --zstd -xf "$MODS" -C "$R"
KREL=$(ls "$R/lib/modules")
# skip entries may be shell globs (speakup_*); expand them against modules.order.
mapfile -t SKIPPAT < <(awk '$1 == "skip" { print $2 }' "$EXPECTED")
while read -r path; do
	m=${path##*/}; m=${m%%.ko*}
	for pat in "${SKIPPAT[@]}"; do
		# shellcheck disable=SC2053
		if [[ $m == $pat ]]; then echo "$m"; break; fi
	done
done < "$R/lib/modules/$KREL/modules.order" > "$R/etc/smoke-skip"
echo "skipping $(wc -l < "$R/etc/smoke-skip") modules"

mkdir -p "$OUT/shards"
for ((shard=0; shard<SHARDS; shard++)); do
	: > "$OUT/shards/modules.$shard"
done
# Keep the registration collisions covered by the expected-failure list in
# the same guest and in modules.order order. Give the longest KUnit module
# its own guest so unrelated loads stay off the critical path.
awk -v shards="$SHARDS" -v out="$OUT/shards" '
	function load_group(path) {
		if (path ~ /\/net\/6lowpan\/nhc_/) return "lowpan"
		if (path ~ /\/(snd-soc-)?uda1342\.ko/) return "uda1342"
		return ""
	}
	NF {
		if (shards == 1) {
			shard = 0
		} else if ($0 ~ /\/raid6_kunit\.ko/) {
			shard = 0
		} else {
			shard = 1 + (next_shard++ % (shards - 1))
			group = load_group($0)
			if (group != "") {
				if (!(group in groups)) groups[group] = shard
				shard = groups[group]
			}
		}
		print > (out "/modules." shard)
	}
' "$R/lib/modules/$KREL/modules.order"
for ((shard=0; shard<SHARDS; shard++)); do
	cp "$OUT/shards/modules.$shard" "$R/etc/"
done

cat > "$R/init" <<EOF
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
# The virtio port is announced asynchronously. The host's boot watchdog
# also bounds this wait. Keep the test stream off the printk console.
while [ ! -c /dev/vport0p1 ]; do sleep 0.1; done
exec > /dev/vport0p1
shard=0
for arg in \$(cat /proc/cmdline); do
	case "\$arg" in aurora_smoke_shard=*) shard=\${arg#*=} ;; esac
done
order="/etc/modules.\$shard"
echo "SMOKE-BEGIN \$(uname -r) \$(grep -c . "\$order") modules"
while read -r path; do
	m=\${path##*/}; m=\${m%%.ko*}
	if grep -qxF "\$m" /etc/smoke-skip; then echo "SMOKE-SKIP \$m"; continue; fi
	echo "smoke-load \$m" > /dev/kmsg
	# Keep the completion channel private to this modprobe. A timed-out
	# loader can never supply a result for a later module.
	rm -f /tmp/out
	mkfifo /tmp/result || exit 1
	exec 3<>/tmp/result
	rm /tmp/result
	(
		modprobe "\$m" > /tmp/out 2>&1 3>&- &
		load_pid=\$!
		trap 'kill -KILL "\$load_pid" 2>/dev/null; exit 1' TERM
		wait "\$load_pid"
		printf '%s\n' "\$?" >&3
	) &
	pid=\$!
	if ! IFS= read -r -t "$MOD_TIMEOUT" status <&3; then
		kill -TERM "\$pid" 2>/dev/null
		exec 3>&-
		echo "SMOKE-HANG \$m"
		continue
	fi
	exec 3>&-
	wait "\$pid"
	if [ "\$status" -eq 0 ]; then echo "SMOKE-OK \$m"
	elif grep -q "No such device" /tmp/out; then echo "SMOKE-NODEV \$m"
	else echo "SMOKE-FAIL \$m \$(head -c 300 /tmp/out | tr '\n' ' ')"; fi
done < "\$order"
echo SMOKE-DMESG-BEGIN
dmesg
echo SMOKE-DMESG-END
echo SMOKE-END
poweroff -f
EOF
chmod 0755 "$R/init"

(cd "$R" && find . | LC_ALL=C sort | cpio -o -H newc --quiet | zstd -T0 -q -3 > "$OUT/initramfs.cpio.zst")
rm -rf "$R"; trap - EXIT

ACCEL=tcg
if [ -w /dev/kvm ] && [ "$(uname -m)" = aarch64 ]; then ACCEL=kvm; fi
# pauth-impdef: the architected pointer-authentication algorithm is slow to
# emulate, and this kernel signs every return address.
CPU=max,pauth-impdef=on; [ $ACCEL = kvm ] && CPU=host
echo "qemu: accel=$ACCEL kernel=$KREL"
run_shard() {
	local shard=$1 log="$OUT/shards/console.$1.log" results="$OUT/shards/results.$1.log"
	local pid boot_deadline start=$SECONDS status=0
	: > "$log"
	: > "$results"
	timeout -k 10 "$QEMU_TIMEOUT" qemu-system-aarch64 -M virt -accel "$ACCEL" -cpu "$CPU" -smp 4 -m 6G \
		-nographic -no-reboot -nic none -kernel "$IMG" -initrd "$OUT/initramfs.cpio.zst" \
		-chardev "file,id=smoke,path=${results//,/,,}" -device virtio-serial-pci \
		-device virtserialport,nr=1,chardev=smoke \
		-append "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/init panic=-1 loglevel=4 log_buf_len=128M kunit.enable=1 aurora_smoke_shard=$shard" \
		>"$log" 2>&1 &
	pid=$!
	trap 'kill -TERM "$pid" 2>/dev/null || true' EXIT
	trap 'exit 1' INT TERM
	boot_deadline=$((SECONDS + 300))
	while kill -0 "$pid" 2>/dev/null && ! grep -q '^SMOKE-BEGIN ' "$results"; do
		if (( SECONDS >= boot_deadline )); then
			echo "qemu shard $shard: smoke init did not start within 300 seconds" >&2
			return 1
		fi
		sleep 2
	done
	wait "$pid" || status=$?
	trap - EXIT INT TERM
	echo "qemu shard $shard exited $status in $((SECONDS - start))s"
	return "$status"
}

pids=()
trap 'for pid in "${pids[@]}"; do kill -TERM "$pid" 2>/dev/null || true; done' EXIT
trap 'exit 1' INT TERM
for ((shard=0; shard<SHARDS; shard++)); do
	run_shard "$shard" &
	pids+=("$!")
done
qemu_failed=0
for pid in "${pids[@]}"; do
	wait "$pid" || qemu_failed=1
done
trap - EXIT INT TERM

python3 - "$EXPECTED" "$OUT" "$SHARDS" "$KREL" "$qemu_failed" <<'PY'
import fnmatch, re, sys, json
from collections import Counter
from pathlib import Path

expected, out, shards, kernel, qemu_failed = sys.argv[1:]
shard_logs = Path(out, 'shards')
problems = []
if qemu_failed == '1':
    problems.append('one or more QEMU guests exited unsuccessfully')
expected_total = 0
finished = True
results = []
dmesg_shards = []
with open(f'{out}/console.log', 'w') as console:
    for shard in range(int(shards)):
        boot_log = (shard_logs / f'console.{shard}.log').read_text(errors='replace')
        text = (shard_logs / f'results.{shard}.log').read_text(errors='replace')
        console.write(f'\n=== Smoke guest {shard} ===\n' + boot_log)
        console.write(f'\n=== Smoke guest {shard} results ===\n' + text)
        order = (shard_logs / f'modules.{shard}').read_text().splitlines()
        names = [Path(name).name.split('.ko', 1)[0] for name in order]
        expected_total += len(names)
        begin = re.search(r'^SMOKE-BEGIN (\S+) (\d+) modules$', text, re.M)
        if not begin or (begin[1], int(begin[2])) != (kernel, len(names)):
            problems.append(f'shard {shard}: incorrect or missing smoke init marker')
        if not re.search(r'^SMOKE-END$', text, re.M):
            finished = False
            problems.append(f'shard {shard}: did not finish')
        matches = re.findall(r'^SMOKE-(OK|NODEV|FAIL|HANG|SKIP) (\S+)(.*)$', text, re.M)
        observed = Counter(name for _, name, _ in matches)
        wanted = Counter(names)
        if observed != wanted:
            missing = sorted((wanted - observed).elements())
            extra = sorted((observed - wanted).elements())
            problems.append(f'shard {shard}: missing module results {missing[:10]} and extra results {extra[:10]}')
        results.extend(matches)
        dmesg = re.search(r'^SMOKE-DMESG-BEGIN$(.*?)^SMOKE-DMESG-END$', text, re.M | re.S)
        if not dmesg:
            problems.append(f'shard {shard}: no complete kernel log')
        dmesg_shards.append(dmesg[1] if dmesg else boot_log)
exp = {'skip': {}, 'fail': {}, 'warn': {}, 'kunit': {}}
for line in open(expected):
    line = line.strip()
    if not line or line.startswith('#'):
        continue
    kind, name, *why = line.split(None, 2)
    exp[kind][name] = why[0] if why else ''
def expected(kind, name):
    return any(fnmatch.fnmatchcase(name, pat) for pat in exp[kind])
res = {name: (status, message.strip()) for status, name, message in results}
if len(res) != len(results):
    problems.append('module names are duplicated across shards')
dmesg = '\n'.join(f'=== Smoke guest {shard} ==={dmesg}' for shard, dmesg in enumerate(dmesg_shards))
open(f'{out}/dmesg.txt', 'w').write(dmesg)
strip = lambda l: re.sub(r'^\[\s*[\d.]+\]\s?', '', l)
kunit = {}
kunit_failed = set()
# Kernel warnings, oopses and stalls, attributed to the module being loaded
# (the init writes "smoke-load <module>" to /dev/kmsg before each modprobe).
EVENT = re.compile(r'^(WARNING:|Oops|BUG:|Kernel panic|Unable to handle kernel|INFO: task .* blocked for more than|watchdog: BUG: soft lockup|rcu: INFO: .*detected stall)')
# KUnit modules provoke warnings and KFENCE reports on purpose; for them the
# suite results below are the verdict.
events, kunit_mods = [], set()
for shard, dmesg in enumerate(dmesg_shards):
    cur = None
    for line in map(strip, dmesg.splitlines()):
        m = re.match(r'^smoke-load (\S+)$', line)
        if m:
            cur = m.group(1)
            continue
        verdict = re.match(r'^(not ok|ok) \d+ (\S+)(.*)$', line)
        if verdict:
            name = verdict[2]
            kunit[name] = 'SKIP' if '# SKIP' in verdict[3] else ('PASS' if verdict[1] == 'ok' else 'FAIL')
            if kunit[name] == 'FAIL':
                kunit_failed.add(name)
        if line.startswith('KTAP version') and cur:
            kunit_mods.add((shard, cur))
        if EVENT.search(line):
            events.append((shard, cur, line))
bad_kernel, tolerated, kunit_warn = [], [], 0
for shard, mod, l in events:
    if (shard, mod) in kunit_mods:
        kunit_warn += 1
    elif mod and expected('warn', mod):
        tolerated.append(f'{mod}: {l}')
    else:
        bad_kernel.append(f'{mod}: {l}')
counts = {}
for name, (st, msg) in res.items():
    counts[st] = counts.get(st, 0) + 1
    if st in ('FAIL', 'HANG') and not expected('fail', name):
        problems.append(f'module {name}: {st} {msg}')
stale = [n for n in exp['fail'] if res.get(n, ('', ''))[0] == 'OK']
kfail = [s for s in sorted(kunit_failed) if not expected('kunit', s)]
problems += [f'KUnit suite {s}: FAIL' for s in kfail]
if bad_kernel:
    problems += [f'kernel: {l}' for l in bad_kernel[:40]]
kc = {}
for r in kunit.values():
    kc[r] = kc.get(r, 0) + 1
summary = {'kernel': kernel, 'modules': expected_total,
           'finished': finished, 'shards': int(shards), 'loads': counts, 'kunit_suites': kc,
           'kunit_modules': len(kunit_mods), 'kunit_module_warnings': kunit_warn,
           'stale_expected_failures': stale, 'tolerated_warnings': tolerated,
           'kernel_warnings': bad_kernel[:50], 'problems': problems}
json.dump(summary, open(f'{out}/smoke-summary.json', 'w'), indent=1)
with open(f'{out}/smoke-results.tsv', 'w') as f:
    for name, (st, msg) in sorted(res.items()):
        f.write(f'{name}\t{st}\t{msg}\n')
    for s, r in sorted(kunit.items()):
        f.write(f'kunit:{s}\t{r}\t\n')
print(json.dumps({k: v for k, v in summary.items() if k != 'kernel_warnings'}, indent=1)[:6000])
sys.exit(1 if problems else 0)
PY
