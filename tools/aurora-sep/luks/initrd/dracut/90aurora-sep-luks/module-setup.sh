#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Dracut module for SEP verified-boot LUKS2 / FileVault ANS root unlock and staged migration.

# The driver must support its read-only key-store-only phase. Loading apple_sep
# in the initrd without keystore_only=1 would bind host state on tmpfs and
# prevent the real root from finishing SEP attach (breaking Touch ID).
_aurora_sep_kernel_ok() {
	modinfo -k "$kernel" -F parm apple_sep 2>/dev/null | grep -q '^keystore_only:'
}

check() {
	require_binaries aurora-sep-luks || return 1
	return 0
}

depends() {
	echo "dm crypt systemd"
	return 0
}

installkernel() {
	if _aurora_sep_kernel_ok; then
		# aurora-sep's dracut.conf.d omits apple_sep from generic images
		# so a driver without keystore_only cannot attach early. Override
		# omit_drivers here; aurora-sep-luks-open.sh loads apple_sep with
		# keystore_only=1 only when needed after waiting for the store.
		omit_drivers='' hostonly='' instmods apple_sep apple-sep-ans apple_sep_ans || :
	fi
	hostonly='' instmods dm-inlinecrypt dm_inlinecrypt dm-crypt dm_crypt btrfs || :
}

install() {
	local f rules sums=""

	inst_multiple aurora-sep-luks cryptsetup btrfs blkid mount umount udevadm findfs \
		modprobe modinfo mkdir
	inst_multiple -o systemd-ask-password plymouth

	inst_script "$moddir/aurora-sep-luks-open.sh" /usr/libexec/aurora-sep-luks-open.sh
	inst_simple "$moddir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/aurora-sep-luks.service"
	rules="$moddir/64-aurora-sep-store.rules"
	[[ -r $rules ]] || rules="${AURORA_SEP_LUKS_INITRD_DIR:-/usr/lib/aurora-sep-luks}/64-aurora-sep-store.rules"
	if [[ -r $rules ]]; then
		inst_simple "$rules" /usr/lib/udev/rules.d/64-aurora-sep-store.rules
	fi

	# Before= orders the jobs. Requires= also fails the mount on a failed stage.
	mkdir -p "$initdir/$systemdsystemunitdir/sysroot.mount.requires"
	ln_r "$systemdsystemunitdir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/sysroot.mount.requires/aurora-sep-luks.service"
	mkdir -p "$initdir/$systemdsystemunitdir/initrd.target.wants"
	ln_r "$systemdsystemunitdir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/initrd.target.wants/aurora-sep-luks.service"

	if ! _aurora_sep_kernel_ok; then
		dwarning "aurora-sep-luks: apple_sep in $kernel has no keystore_only phase; SEP verified-boot and ANS unlock will be unavailable in initrd"
		return 0
	fi

	# Prevent udev coldplug from auto-loading apple_sep without keystore_only=1.
	mkdir -p "$initdir/etc/modprobe.d"
	printf '# Managed by 90aurora-sep-luks: load apple_sep only with keystore_only=1 in initrd.\nblacklist apple_sep\n' \
		>"$initdir/etc/modprobe.d/aurora-sep-luks.conf"

	# Read-only copies of the SEP key store at the paths the driver reads.
	# Only this Mac's SEP under this Linux OS identity can use them.
	for f in /var/lib/aurora-sep-keybag.bin /var/lib/aurora-sep-refkey.bin \
		 /var/lib/aurora-sep-refkey-v2.bin; do
		[[ -s ${dracutsysrootdir:-}$f ]] || continue
		inst_simple "$f"
		chmod 0600 "$initdir$f"
		sums+="$(sha256sum <"${dracutsysrootdir:-}$f" | cut -d' ' -f1)  $f"$'\n'
	done
	if [[ -n $sums ]]; then
		mkdir -p "$initdir/usr/lib/aurora-sep"
		if [[ ! -s $initdir/usr/lib/aurora-sep/initrd-keystore.sha256 ]]; then
			printf '%s' "$sums" >"$initdir/usr/lib/aurora-sep/initrd-keystore.sha256"
		fi
	else
		dwarning "aurora-sep-luks: no Secure Enclave key store found in /var/lib; SEP verified-boot and ANS unlock will fall back to passphrase in initrd"
	fi
}
