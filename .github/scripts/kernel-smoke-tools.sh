#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Put the emulator and the guest's busybox for the module smoke test in <dir>,
# so that kernel-smoke-qemu.sh can boot the arm64 kernel on an x86 runner.
#
# Usage: kernel-smoke-tools.sh <dir>
#
# QEMU is built from source: Ubuntu 24.04's 8.2.2 corrupts the memory of
# emulated arm64 guests. busybox is Debian's static arm64 binary, from the
# snapshot archive because the pool drops old versions.

set -euo pipefail

QEMU_VERSION=11.0.1
QEMU_SHA256=0d235f5820278d914a3155ec27af8e4258d697ea892895570807d69c0cb8cd64
BUSYBOX_URL=https://snapshot.debian.org/file/6d31276d7d9ae8fd1fd27b9b368bef89e7677d62
BUSYBOX_SHA256=c833be48abfa16bc19c4966ec93e289ff1ce5d2f1476cad3a57bd105378cd15c

DIR=$(realpath -m "$1")
if [[ -x $DIR/bin/qemu-system-aarch64 && -s $DIR/busybox ]]; then
	echo "using the cached tools in $DIR"
	exit 0
fi

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fetch() {
	curl -fsSL --retry 5 --retry-all-errors --connect-timeout 20 --speed-limit 50000 --speed-time 30 -o "$2" "$1"
	echo "$3  $2" | sha256sum -c -
}

mkdir -p "$DIR" "$T/src" "$T/deb"
fetch "$BUSYBOX_URL" "$T/busybox.deb" "$BUSYBOX_SHA256"
dpkg-deb -x "$T/busybox.deb" "$T/deb"
install -m 0755 "$T/deb/usr/bin/busybox" "$DIR/busybox"

fetch "https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz" "$T/qemu.tar.xz" "$QEMU_SHA256"
tar -xf "$T/qemu.tar.xz" -C "$T/src" --strip-components=1
cd "$T/src"
./configure --prefix="$DIR" --target-list=aarch64-softmmu --disable-docs --disable-werror --disable-slirp > "$T/log" 2>&1 &&
	make -j"$(nproc)" >> "$T/log" 2>&1 &&
	make install >> "$T/log" 2>&1 || { tail -n 40 "$T/log" >&2; exit 1; }
"$DIR/bin/qemu-system-aarch64" --version
