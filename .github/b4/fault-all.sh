#!/bin/bash
# fault-all.sh IMAGE SYSTEM.MAP SUITES OUT JOBS: per suite, fail each driver allocation in turn and look for crashes and leaks.
set -u; IMG=$1 MAP=$2 SUITES=$3 OUT=$4 J=$5; mkdir -p "$OUT/i"
aarch64-linux-gnu-gcc -O2 -Wall -static -o "$OUT/i/init" "$(dirname "$0")/faultinit.c" || exit 1
(cd "$OUT/i" && echo init | cpio -o -H newc --quiet) > "$OUT/initrd"
sym() { awk -v s="$1" '$3==s{print "0x"$1; exit}' "$MAP"; }
next() { sort "$MAP" | awk -v s="$1" 'f&&$1!=a{print "0x"$1; exit} $3==s{f=1;a=$1}'; }
# Everything but the tests' own kunit_kzalloc() calls.
REQ="$(sym _stext)-$(sym _etext)"; REJ="$(sym kunit_kmalloc_array_gfp)-$(next kunit_kmalloc_array_gfp)"
echo "req $REQ rej $REJ"; [[ "$REQ$REJ" =~ ^0x[0-9a-f]+-0x[0-9a-f]+0x[0-9a-f]+-0x[0-9a-f]+$ ]] || exit 1
export IMG OUT REQ REJ
xargs -P "$J" -I{} bash -c 'timeout -k 5 400 qemu-system-aarch64 -M virt,gic-version=3 -cpu max,pauth-impdef=on -smp 2 -m 1536 -nographic -no-reboot -nodefaults -serial stdio -kernel "$IMG" -initrd "$OUT/initrd" -append "console=ttyAMA0 nokaslr kunit.autorun=0 panic=-1 loglevel=7 b4.suite={} b4.max=60 b4.req=$REQ b4.rej=$REJ" </dev/null 2>&1 | tr -d "\r" > "$OUT/{}.log"
echo "{} $(grep -oE "B4 END .*" "$OUT/{}.log" || echo "NO END") $(grep -oE "fired=[0-9]+" "$OUT/{}.log" | tail -1) bugs=$(grep -cE "BUG:|Oops|Unable to handle|WARNING:" "$OUT/{}.log") leaks=$(grep -c "LEAK unreferenced" "$OUT/{}.log")"' < "$SUITES" | sort > "$OUT/_summary"
rm -rf "$OUT/i"; cat "$OUT/_summary"
