#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Build one distribution's kernel package from a kernel-dist archive, with the
# commands of that distribution's own packaging workflow.
#
# Usage: repackage.sh DISTRO CHECKOUT ARCHIVE COMMIT RELEASE OUT
#
# The packages are unsigned. Each distribution signs and publishes in its own
# repository; no signing key is available here.
set -euo pipefail

distro=$1 checkout=$(realpath "$2") archive=$(realpath "$3") commit=$4 release=$5
mkdir -p "$6"
out=$(realpath "$6")
tools=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

source=()
if [[ $distro == fedora ]]; then
	# The source RPM also carries the source tarball.
	source=("$out/../kernel-aurora-$commit.tar.gz")
	curl -fsSL --retry 5 --retry-all-errors -o "${source[0]}" \
		"https://codeload.github.com/aurora-silicon/linux/tar.gz/$commit"
fi
echo "::group::Pin $release"
python3 "$tools/retarget.py" "$checkout" "$archive" "$commit" "$release" "${source[@]}"
git -C "$checkout" --no-pager diff --stat
echo "::endgroup::"
cd "$checkout"

run=(docker run --rm -v "$PWD:/src" -w /src)
case $distro in
debian | ubuntu)
	# sbuild and mmdebstrap use user namespaces.
	if [[ -e /proc/sys/kernel/apparmor_restrict_unprivileged_userns ]]; then
		sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0
	fi
	image=debian:testing keyring=
	if [[ $distro == ubuntu ]]; then image=ubuntu:26.04 keyring=ubuntu-keyring; fi
	cross=
	if [[ $(uname -m) != aarch64 ]]; then cross=--cross; fi
	mkdir -p out/packages
	"${run[@]}" --privileged -e CROSS="$cross" -e KEYRING="$keyring" \
		-e BUILDER_UID="$(id -u)" "$image" bash -euo pipefail -c '
		apt-get update -qq
		DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
			ca-certificates debian-archive-keyring dpkg-dev git mmdebstrap patch python3 \
			sbuild uidmap xz-utils $KEYRING >/dev/null
		builder=$(id -nu "$BUILDER_UID" 2>/dev/null) || {
			builder=builder
			useradd --create-home --uid "$BUILDER_UID" "$builder"
		}
		usermod --add-subuids 100000-165535 --add-subgids 100000-165535 "$builder"
		runuser -u "$builder" -- env AURORA_BUILD_JOBS="$(nproc)" scripts/build-package $CROSS linux-aurora
	'
	cp out/packages/*.deb "$out/"
	;;
arch)
	# This container only unpacks and enters the Arch Linux ARM root. The
	# distribution uses Fedora's image here, whose mirrors can take minutes.
	"${run[@]}" --privileged ubuntu:26.04 bash -euo pipefail -c '
		apt-get update -qq
		DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
			ca-certificates gnupg libarchive-tools python3 >/dev/null
		bash scripts/ci-build-package linux-aurora
	'
	cp out/packages/*.pkg.tar.* "$out/"
	;;
fedora)
	"${run[@]}" -e AURORA_FEDORA_RELEASE=45 registry.fedoraproject.org/fedora:45 bash -euo pipefail -c '
		# Leave a mirror that stays below 3 MB/s for 10 seconds. One such mirror
		# made this step take more than 8 minutes.
		mkdir -p /etc/dnf/libdnf5.conf.d
		printf "[main]\nminrate=3M\ntimeout=10\nmax_parallel_downloads=20\n" > /etc/dnf/libdnf5.conf.d/90-mirrors.conf
		dnf install -y rpm-build dnf5-plugins python3 git tar gzip coreutils findutils
		AURORA_INSTALL_BUILDDEPS=1 AURORA_BUILD_JOBS="$(nproc)" bash scripts/build-rpm kernel-aurora
	'
	cp out/rpms/*.rpm "$out/"
	;;
nixos)
	nix-store --add-fixed sha256 "$archive"
	nix build --no-link --print-build-logs --print-out-paths '.#packages.aarch64-linux.kernel^*' | tee "$out/store-paths"
	mapfile -t paths < "$out/store-paths"
	nix-store --export "${paths[@]}" | zstd -T0 -q -o "$out/kernel.nar.zst"
	;;
*)
	echo "::error::unknown distribution $distro"
	exit 1
	;;
esac
cd "$out"
packages=(*)
sha256sum -- "${packages[@]}" | tee SHA256SUMS
