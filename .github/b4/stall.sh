#!/bin/bash
# stall.sh IMAGE SYSTEM.MAP OUT: the same boot with and without one CPU feature, three times each, side by side.
IMG=$1 OUT=$3; mkdir -p "$OUT/i"; qemu-system-aarch64 --version | head -1; dpkg -l qemu-system-arm | tail -1
aarch64-linux-gnu-gcc -O2 -static -o "$OUT/i/init" .github/b4/faultinit.c; (cd "$OUT/i" && echo init | cpio -o -H newc --quiet) > "$OUT/initrd"
one() { n=$1 cpu=$2; shift 2; timeout -k 5 150 qemu-system-aarch64 -M virt,gic-version=3 -cpu "$cpu" -smp 2 -m 1536 -nographic -no-reboot -nodefaults -serial "file:$OUT/$n.log" -kernel "$IMG" -initrd "$OUT/initrd" -append "console=ttyAMA0 nokaslr kunit.autorun=0 panic=-1 loglevel=7 b4.suite=apple-rtkit b4.max=5 b4.req=0x1-0x2 b4.rej=0x1-0x2 $*" >/dev/null 2>&1
echo "RESULT $n: init started=$(grep -c 'B4 BEGIN' "$OUT/$n.log") last: $(tail -1 "$OUT/$n.log" | cut -c1-90)"; }
for i in 1 2 3; do one "unchanged-$i" max,pauth-impdef=on & one "nomops-$i" max,pauth-impdef=on arm64.nomops & done
one pauth-off max,pauth=off & wait
