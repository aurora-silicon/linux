#!/bin/bash
# boot-all.sh IMAGE OUT JOBS: one QEMU boot per KUnit suite, so one crash cannot hide the next suite.
set -u; IMG=$1 OUT=$2 J=$3; mkdir -p "$OUT"
q() { timeout -k 5 "$1" qemu-system-aarch64 -M virt,gic-version=3 -cpu max,pauth-impdef=on -smp 4 -m 2048 -nographic -no-reboot -nodefaults -serial stdio -kernel "$IMG" -append "console=ttyAMA0 earlycon=pl011,0x9000000 kunit_shutdown=poweroff kunit.stats_enabled=2 panic=-1 loglevel=7 $2" </dev/null 2>&1 | tr -d '\r'; }
export -f q; export IMG OUT
q 400 kunit.action=list > "$OUT/_list.log"
grep -oE '[A-Za-z0-9_-]+\.[A-Za-z0-9_]+$' "$OUT/_list.log" | cut -d. -f1 | sort -u > "$OUT/_suites"
wc -l < "$OUT/_suites"
xargs -P "$J" -I{} bash -c 'q 600 "kunit.filter_glob={}" > "$OUT/{}.log"; echo "{} rc=$? $(grep -cE "BUG:|WARNING:|UBSAN|INFO: |Oops|unreferenced" "$OUT/{}.log")"' < "$OUT/_suites" | sort > "$OUT/_summary"
cat "$OUT/_summary"
