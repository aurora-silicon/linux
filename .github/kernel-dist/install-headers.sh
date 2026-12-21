#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Install what external modules (DKMS) need to build against the kernel.
#
# Usage: install-headers.sh <source tree> <object tree> <destination>
#
# This is the file set of the linux-aurora-headers packages, which is wider
# than scripts/package/install-extmod-build: it adds Kconfig files, a few
# private driver headers and vmlinux for BTF.

set -euo pipefail
cd "$1"
O=$2
dest=$3

install -Dt "$dest" -m644 "$O/.config" Makefile "$O/Module.symvers" "$O/System.map" "$O/vmlinux"
install -Dt "$dest/kernel" -m644 kernel/Makefile
cp -t "$dest" -a scripts "$O/scripts"
install -Dt "$dest/tools/bpf/resolve_btfids" "$O/tools/bpf/resolve_btfids/resolve_btfids"

cp -t "$dest" -a include "$O/include"
install -Dt "$dest/arch/arm64" -m644 arch/arm64/Makefile
install -Dt "$dest/arch/arm64/kernel" -m644 "$O/arch/arm64/kernel/asm-offsets.s"
cp -t "$dest/arch/arm64" -a arch/arm64/include "$O/arch/arm64/include"
for dir in drivers/md net/mac80211 drivers/media/usb/dvb-usb drivers/media/dvb-frontends \
	drivers/media/tuners drivers/iio/common/hid-sensors; do
	install -Dt "$dest/$dir" -m644 "$dir"/*.h
done
install -Dt "$dest/drivers/media/i2c" -m644 drivers/media/i2c/msp3400-driver.h
git ls-files -z -- 'Kconfig*' '**/Kconfig*' | while IFS= read -rd '' file; do
	install -Dm644 "$file" "$dest/$file"
done

find "$dest/arch" -mindepth 1 -maxdepth 1 ! -name arm64 -exec rm -r -- {} +
rm -rf -- "${dest:?}/Documentation"
find -L "$dest" -type l -delete
find "$dest" -type f \( -name '*.o' -o -name '*.cmd' \) -delete

while IFS= read -rd '' file; do
	case $(file --no-sandbox -bi "$file") in
	application/x-sharedlib\;* | application/x-pie-executable\;*) strip --strip-unneeded "$file" ;;
	application/x-executable\;*) strip --strip-all "$file" ;;
	esac
done < <(find "$dest" -type f -perm -u+x ! -name vmlinux -print0)
llvm-strip --strip-debug "$dest/vmlinux"
