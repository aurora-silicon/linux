#!/bin/bash
# fuzz-vm.sh IMAGE INITRD OUT NAME CPU MINUTES SEED "extra": boot the fuzzer again and again until MINUTES are over.
set -u; I=$1 R=$2 O=$3 N=$4 C=$5 M=$6 S=$7 X=$8 L=${9:-}; end=$((SECONDS + M*60)); k=0; mkdir -p "$O"
while left=$(( (end - SECONDS)/60 - 3 )); [ $left -ge 2 ]; do
	d=$(mktemp -d); truncate -s 256M $d/swap; mkswap -q -p 16384 $d/swap 2>/dev/null || mkswap -p 16384 $d/swap; truncate -s 64M $d/raw; truncate -s 128M $d/ext; mkfs.ext4 -q -b 4096 $d/ext
	G=(); if [ -n "$L" ]; then exec 7> >(cut -c1-90 | sort | uniq -c | sort -rn | head -40 > "$O/$N-$k.guest_errors"); G=(-d guest_errors -D /dev/fd/7); fi
	timeout -k 5 $((left*60 + 170)) qemu-system-aarch64 -M virt,gic-version=3 -cpu "$C" -accel tcg,thread=multi -smp 4 -m 1536 -display none -no-reboot -nodefaults -serial "file:$O/$N-$k.log" "${G[@]}" -kernel "$I" -initrd "$R" \
		-drive if=none,id=a,file=$d/swap,format=raw -device virtio-blk-device,drive=a -drive if=none,id=b,file=$d/raw,format=raw,cache=unsafe,aio=threads -device virtio-blk-device,drive=b -drive if=none,id=c,file=$d/ext,format=raw,cache=unsafe -device virtio-blk-device,drive=c \
		-append "console=ttyAMA0 earlycon=pl011,0x9000000 loglevel=7 panic=-1 oops=panic hung_task_panic=0 rdinit=/init kmemleak=on ignore_loglevel printk.devkmsg=on u.min=$left u.seed=$((S + k)) $X" </dev/null
	[ -n "$L" ] && exec 7>&-
	echo "$N-$k rc=$?" >> "$O/_vm"; rm -rf "$d"; k=$((k+1))
done
