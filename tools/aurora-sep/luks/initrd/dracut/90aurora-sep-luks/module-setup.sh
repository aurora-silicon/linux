#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Dracut module for SEP verified-boot LUKS2 / FileVault ANS root unlock and staged migration.

check() {
	require_binaries aurora-sep-luks || return 1
	return 0
}

depends() {
	echo "dm crypt"
	return 0
}

installkernel() {
	instmods apple-sep apple_sep apple-sep-ans apple_sep_ans dm-inlinecrypt dm_inlinecrypt dm-crypt dm_crypt btrfs
}

install() {
	inst_multiple aurora-sep-luks cryptsetup btrfs blkid mount umount udevadm findfs
	inst_multiple -o systemd-ask-password

	inst_script "$moddir/aurora-sep-luks-open.sh" /usr/libexec/aurora-sep-luks-open.sh
	inst_simple "$moddir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/aurora-sep-luks.service"

	# Before= orders the jobs. Requires= also fails the mount on a failed stage.
	mkdir -p "$initdir/$systemdsystemunitdir/sysroot.mount.requires"
	ln_r "$systemdsystemunitdir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/sysroot.mount.requires/aurora-sep-luks.service"
	mkdir -p "$initdir/$systemdsystemunitdir/initrd.target.wants"
	ln_r "$systemdsystemunitdir/aurora-sep-luks.service" \
		"$systemdsystemunitdir/initrd.target.wants/aurora-sep-luks.service"
}
