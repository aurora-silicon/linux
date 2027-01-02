#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the kernel that every Aurora distribution packages, once per commit.
#
# Usage: AURORA_REVISION=<N> build.sh <objdir> <distdir> <apfs source directory>
#
# The kernel release is <version>-aurora<N>. kernel-dist.yml counts N; 0 marks a
# build that is not published.
#
# Writes kernel-dist-<release>.tar.xz: the image, signed modules (apfs.ko
# included), device trees, headers for external modules, vDSO debug files, config,
# System.map and the aurora-userpages source, laid out so that a package only
# copies files. Documentation/arch/arm64/aurora-dist-kernel.rst describes it.
# It is xz because dpkg-source reads no zstd.
#
# Needs clang/lld, rustc with rust-src, bindgen and pahole in PATH. Run it on
# arm64: the headers contain host programs that run on the user's Mac.

set -euo pipefail

O=$(realpath -m "$1")
D=$(realpath -m "$2")
APFS=$(realpath "$3")
S=$(git rev-parse --show-toplevel)
JOBS=${JOBS:-$(nproc)}

[[ $(uname -m) == aarch64 ]] || { echo "::error::build on arm64: the headers carry host programs"; exit 1; }

export ARCH=arm64 LLVM=1 RUSTC_BOOTSTRAP=1
export KBUILD_BUILD_USER=aurora KBUILD_BUILD_HOST=aurora
KBUILD_BUILD_TIMESTAMP=$(git -C "$S" log -1 --format=%cD HEAD)
export KBUILD_BUILD_TIMESTAMP

COMMIT=$(git -C "$S" rev-parse HEAD)
[[ ${AURORA_REVISION:-} =~ ^(0|[1-9][0-9]*)$ ]] || { echo "::error::AURORA_REVISION must be a number"; exit 1; }
LV=-aurora$AURORA_REVISION

compiler=()
if [[ -n ${KBUILD_CC:-} ]]; then compiler+=("CC=$KBUILD_CC"); fi
if [[ -n ${KBUILD_HOSTCC:-} ]]; then compiler+=("HOSTCC=$KBUILD_HOSTCC"); fi
if [[ -n ${KBUILD_HOSTCXX:-} ]]; then compiler+=("HOSTCXX=$KBUILD_HOSTCXX"); fi
mk() { make -C "$S" O="$O" LOCALVERSION="$LV" -j"$JOBS" "${compiler[@]}" "$@"; }

mkdir -p "$O" "$D"
rm -f "$O/.config"

echo "::group::config"
# Older release trees may have their own driver list or predate it.
configs="$S/arch/arm64/configs"
fragments=(asahi.config aurora-dist.config)
if [[ -f "$configs/aurora-hotplug.config" ]]; then
	fragments+=(aurora-hotplug.config)
fi
mk aurora_dist_defconfig "${fragments[@]}"
python3 "$S/.github/kernel-dist/check-config.py" "$O/.config" "${fragments[@]/#/$configs/}"
if [[ -f "$configs/aurora-hotplug.config" ]]; then
	python3 "$S/scripts/ci/check-hotplug-config.py" \
		"$configs/aurora-hotplug.config" "$O/.config"
fi
echo "::endgroup::"

# The private signing key exists only while this script runs.
trap 'rm -f "$O/certs/signing_key.pem"' EXIT

echo "::group::build"
mk Image modules dtbs
KREL=$(cat "$O/include/config/kernel.release")
[[ $KREL == "$(make -s -C "$S" kernelversion)$LV" ]] || { echo "::error::unexpected kernel release $KREL"; exit 1; }
make -C "$APFS/kmod" LLVM=1 "${compiler[@]}" KDIR="$O" LOCALVERSION="$LV" -j"$JOBS" modules
echo "::endgroup::"

echo "::group::payload"
P=$D/kernel-dist-$KREL
rm -rf -- "$P"
mkdir -p "$P"
MODULES=$P/lib/modules/$KREL
mk INSTALL_MOD_PATH="$P" INSTALL_MOD_STRIP=1 DEPMOD=true modules_install
mk M="$APFS/kmod" INSTALL_MOD_PATH="$P" INSTALL_MOD_DIR=extra INSTALL_MOD_STRIP=1 DEPMOD=true modules_install
rm -f "$MODULES"/{build,source}
# An external modules_install leaves modules.order alone; depmod orders by it.
echo extra/apfs.ko >> "$MODULES/modules.order"
depmod -ae -F "$O/System.map" -b "$P" "$KREL"
grep -qE '^extra/apfs\.ko:' "$MODULES/modules.dep"
unsigned=$(find "$MODULES" -name '*.ko' -print0 | xargs -0 -n 64 sh -c \
	'for f; do tail -c 28 "$f" | grep -q "~Module signature appended~" || echo "$f"; done' _)
[[ -z $unsigned ]] || { echo "::error::unsigned modules: $unsigned"; exit 1; }

install -Dm644 "$O/arch/arm64/boot/Image" "$P/Image"
install -m644 "$O/.config" "$P/config"
install -m644 "$O/System.map" "$P/System.map"
install -m644 "$O/certs/signing_key.x509" "$P/module-signing-cert.der"
install -Dm644 -t "$P/dtb/apple" "$O"/arch/arm64/boot/dts/apple/*.dtb
mk INSTALL_MOD_PATH="$P/vdso" vdso_install link=
"$S/.github/kernel-dist/install-headers.sh" "$S" "$O" "$P/headers"
echo "$KREL" > "$P/headers/version"
mkdir "$P/aurora-userpages"
git -C "$S" archive HEAD tools/aurora-userpages include/uapi/linux/prctl.h | tar -x -C "$P/aurora-userpages"

echo "$KREL" > "$P/kernel.release"
echo "$COMMIT" > "$P/source.commit"
python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["commit"])' \
	"$S/.github/kernel-dist/apfs.json" > "$P/apfs.commit"
{ clang --version | head -1; rustc --version; bindgen --version; pahole --version; } > "$P/toolchain"

if [[ -n $(find "$P" -name 'signing_key.pem') ]]; then
	echo "::error::the payload contains the private signing key"; exit 1
fi
tar --sort=name --mtime="$KBUILD_BUILD_TIMESTAMP" --owner=0 --group=0 --numeric-owner \
	-C "$D" -c "kernel-dist-$KREL" | xz -T0 -6 > "$D/kernel-dist-$KREL.tar.xz"
# The QEMU smoke test takes the image and the module tree.
gzip -nc "$P/Image" > "$D/Image.gz"
tar --owner=0 --group=0 -C "$P" -c "lib/modules/$KREL" | zstd -T0 -q -o "$D/modules.tar.zst" -f
echo "$KREL" > "$D/kernel.release"
echo "$COMMIT" > "$D/source.commit"
printf '%s modules, %s device trees\n' "$(find "$MODULES" -name '*.ko' | wc -l)" "$(find "$P/dtb" -name '*.dtb' | wc -l)"
du -sh "$P"/* "$D/kernel-dist-$KREL.tar.xz"
rm -rf -- "$P"
echo "::endgroup::"
echo "BUILD-OK $KREL"
