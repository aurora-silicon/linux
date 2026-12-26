#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# run.sh KERNEL_BUILD WORK_DIR: boot the end-to-end test under QEMU.
#
# KERNEL_BUILD is an arm64 build directory of this tree made with guest.config,
# WORK_DIR a scratch directory; it must not exist yet. Needs podman,
# qemu-system-aarch64 and an arm64 binfmt handler. Exits 0 when all passed.
set -euo pipefail
build=$(realpath "$1"); mkdir "$2"; work=$(realpath "$2")
here=$(dirname "$(realpath "$0")"); src=$(realpath "$here/../../../../.."); podman=${PODMAN:-podman}
make_args=(-C "$src" O="$build" ARCH=arm64 LLVM=1 -s)

# Kconfig drops what it cannot have without a word, and KASAN is half the point.
if missing=$(grep -vxFf "$build/.config" "$here/guest.config"); then
	echo "$build is not made with guest.config; it lacks:" "$missing" >&2
	exit 1
fi

mkdir "$work/context" "$work/sim" "$work/root"
cp "$here/sepsim.c" "$here/Makefile" "$work/sim/"
make "${make_args[@]}" M="$work/sim" modules
(cd "$src" && git ls-files -co --exclude-standard tools/aurora-sep/luks \
	include/uapi/linux/apple-sep-ans.h | tar cf - -T -) | tar xf - -C "$work/context"
"$podman" build -q --arch arm64 -t aurora-sep-luks-guest -f "$here/Containerfile" "$work/context"
id=$("$podman" create --arch arm64 aurora-sep-luks-guest)
"$podman" export "$id" | tar xf - -C "$work/root" --exclude=src --exclude='usr/lib/gcc' \
	--exclude='usr/libexec' --exclude='usr/include' --exclude='*.a' --exclude='dev/*'
"$podman" rm "$id" > /dev/null
make_args+=(INSTALL_MOD_PATH="$work/root" INSTALL_MOD_STRIP=1)
make "${make_args[@]}" modules_install
make "${make_args[@]}" M="$work/sim" modules_install
install -m755 "$here/init" "$work/root/init"
(cd "$work/root" && find . | cpio -o -H newc -R 0:0 --quiet) | gzip -1 > "$work/initramfs.gz"

timeout "${TIMEOUT:-900}" qemu-system-aarch64 -M virt,gic-version=3 -cpu max,pauth-impdef=on \
	-smp 4 -accel tcg,thread=multi -m 2048 -nographic -no-reboot -net none \
	-kernel "$build/arch/arm64/boot/Image" -initrd "$work/initramfs.gz" \
	-append "console=ttyAMA0 panic=-1 loglevel=4" < /dev/null > "$work/guest.log" 2>&1 || true
grep -a "RIG\|PASS\|FAIL" "$work/guest.log"
grep -qaE "RIG .* PASS" "$work/guest.log"
