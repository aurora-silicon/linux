#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Stage standalone release artifacts from the Arch runtime package.

set -euo pipefail

package=$(realpath "$1")
release=$2
system_map=$(realpath "$3")
output=$(realpath "$4")
stage=$(mktemp -d "$output/.arch-runtime.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT

member="usr/lib/modules/$release"
tar --no-same-owner --zstd -xf "$package" -C "$stage" "$member"
mkdir -p "$stage/lib/modules"
mv "$stage/$member" "$stage/lib/modules/"
runtime="$stage/lib/modules/$release"
mv "$runtime/dtb" "$stage/dtb"
if ! cmp -s -i 56:0 -n 4 "$runtime/vmlinuz" <(printf 'ARM\x64'); then
	echo "::error::vmlinuz in the Arch package is not a plain arm64 Image"
	exit 1
fi
gzip -nc "$runtime/vmlinuz" > "$output/Image-$release.gz"
rm -f "$runtime/vmlinuz" "$runtime/pkgbase"
depmod -b "$stage" -F "$system_map" "$release"
TAR=(tar --sort=name --mtime="$KBUILD_BUILD_TIMESTAMP" --owner=0 --group=0 --numeric-owner)
"${TAR[@]}" --zstd -C "$stage" -cf "$output/modules-$release.tar.zst" "lib/modules/$release"
"${TAR[@]}" --zstd -C "$stage/dtb" -cf "$output/dtbs-$release.tar.zst" \
	$(cd "$stage/dtb" && find . -name '*.dtb' | sort)
