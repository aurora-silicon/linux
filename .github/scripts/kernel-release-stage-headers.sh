#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Verify and stage the four Arch headers members in one decompression pass.
set -euo pipefail

package=$(realpath "$1")
release=$2
objdir=$(realpath "$3")
output=$(realpath "$4")
stage=$(mktemp -d "$output/.arch-headers.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT

member="usr/lib/modules/$release/build"
# Stream only the named regular files into fixed names. Do not extract archive
# paths, ownership, links or modes. Refuse duplicate regular members rather
# than overwriting the first copy (the old stream comparison rejected these).
# The --to-command callback only sees regular files. Also check tar's selected
# member ledger so a link appended after a regular file cannot hide a duplicate.
STAGE="$stage" MEMBER="$member" tar --zstd -xvf "$package" --quoting-style=literal --to-command='
	set -euC
	case "$TAR_FILENAME" in
		"$MEMBER/include/config/kernel.release"|"$MEMBER/Module.symvers"|"$MEMBER/.config"|"$MEMBER/System.map")
			cat > "$STAGE/${TAR_FILENAME##*/}" ;;
		*) exit 1 ;;
	esac
' "$member/include/config/kernel.release" "$member/Module.symvers" "$member/.config" "$member/System.map" > "$stage/members"
if ! LC_ALL=C sort "$stage/members" | cmp -s - <(printf '%s\n' \
	"$member/include/config/kernel.release" "$member/Module.symvers" "$member/.config" "$member/System.map" | LC_ALL=C sort); then
	echo "::error::Arch headers have duplicate or unexpected selected members"
	exit 1
fi

for file in include/config/kernel.release Module.symvers; do
	if [[ ! -s $objdir/$file ]] || ! cmp - "$objdir/$file" < "$stage/${file##*/}"; then
		echo "::error::Arch headers missing or mismatched $file"
		exit 1
	fi
done
for file in .config System.map; do
	if [[ ! -s $stage/$file ]]; then
		echo "::error::Arch headers missing or empty $file"
		exit 1
	fi
done
cp "$stage/.config" "$output/config-$release"
cp "$stage/System.map" "$output/System.map-$release"
