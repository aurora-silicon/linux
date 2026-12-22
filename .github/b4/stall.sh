#!/bin/bash
# stall.sh IMAGE SYSTEM.MAP OUT: boot four variants for 110 s each, side by side, and print where each CPU stands.
IMG=$1 MAP=$2 OUT=$3; mkdir -p "$OUT/i"
aarch64-linux-gnu-gcc -O2 -static -o "$OUT/i/init" .github/b4/faultinit.c; (cd "$OUT/i" && echo init | cpio -o -H newc --quiet) > "$OUT/initrd"
sort "$MAP" > "$OUT/map"
one() { n=$1 port=$2; shift 2
timeout -k 5 130 qemu-system-aarch64 -M virt,gic-version=3 -cpu max,pauth-impdef=on -smp 2 -m 1536 -nographic -no-reboot -nodefaults -serial "file:$OUT/$n.log" -monitor "tcp:127.0.0.1:$port,server,nowait" -kernel "$IMG" "$@" & sleep 105
exec 3<>/dev/tcp/127.0.0.1/$port; for i in 1 2 3; do echo "info registers -a" >&3; sleep 2; done; timeout 2 cat <&3 | tr -d '\r' > "$OUT/$n.regs"; wait
echo "=== $n: $(grep -c . "$OUT/$n.log") lines, last: $(tail -1 "$OUT/$n.log")"; grep -E 'B4 |Freeing unused|Run /init|blocked for|lockup|stall' "$OUT/$n.log" | head -12
grep -oE '(PC|X30)=[0-9a-f]+' "$OUT/$n.regs" | while IFS== read r a; do echo "$r $(awk -v a="$a" '$1>a{print p; exit} {p=$3}' "$OUT/map")"; done | uniq -c; }
B="console=ttyAMA0 kunit.autorun=0 panic=-1 loglevel=8 hung_task_timeout_secs=30 b4.suite=apple-rtkit b4.max=5 b4.req=0x1-0x2 b4.rej=0x1-0x2"
one same 7001 -initrd "$OUT/initrd" -append "$B nokaslr" > "$OUT/1" 2>&1 &
one earlycon 7002 -initrd "$OUT/initrd" -append "$B earlycon=pl011,0x9000000 nokaslr" > "$OUT/2" 2>&1 &
one glob 7003 -initrd "$OUT/initrd" -append "$B nokaslr kunit.filter_glob=apple-rtkit" > "$OUT/3" 2>&1 &
one noinitrd 7004 -append "$B nokaslr" > "$OUT/4" 2>&1 &
wait; cat "$OUT"/[1-4]
