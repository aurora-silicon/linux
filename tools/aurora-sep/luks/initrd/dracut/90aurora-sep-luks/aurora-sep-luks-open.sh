#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Early-boot staged migration/encrypt/decrypt executor and SEP ANS root unlocker.

set -euo pipefail

ans_uuid=""
ans_name="root"
boot_spec=""
allow_discards=""

for arg in $(cat /proc/cmdline); do
	case "$arg" in
	aurora.sep.ans.uuid=*)
		ans_uuid="${arg#aurora.sep.ans.uuid=}"
		;;
	aurora.sep.ans.name=*)
		ans_name="${arg#aurora.sep.ans.name=}"
		;;
	aurora.sep.boot=*)
		boot_spec="${arg#aurora.sep.boot=}"
		;;
	rd.luks.options=*discard*)
		allow_discards="--allow-discards"
		;;
	esac
done

modprobe -q apple_sep_ans || true
modprobe -q dm_inlinecrypt || true
udevadm settle --timeout=15 || true

# Run any staged offline root encryption, decryption, or SW <-> ANS migration.
execute_stage() {
	local boot="$1" line decrypt=""

	while IFS= read -r line; do
		[ "$line" != action=disable-root ] || decrypt=yes
	done < "$boot/aurora-sep-luks/stage.conf"
	aurora-sep-luks stage-exec --boot-dir "$boot" --no-initramfs || exit 1
	# A successful decrypt removed the volume named on this boot's cmdline.
	if [ "$decrypt" = yes ]; then
		ans_uuid=""
	fi
}

run_staged_work() {
	local mnt="/run/aurora-sep-boot"
	local dev="" cand

	if [ -f /boot/aurora-sep-luks/stage.conf ]; then
		execute_stage /boot
		return
	fi

	mkdir -p "$mnt"
	if [ -n "$boot_spec" ]; then
		dev="$(findfs "$boot_spec")" || exit 1
		mount "$dev" "$mnt" || exit 1
		if [ -f "$mnt/aurora-sep-luks/stage.conf" ]; then
			execute_stage "$mnt"
		fi
		umount "$mnt"
	else
		# Probe read-only. Once a job is found, failure must stop sysroot.mount.
		while read -r cand; do
			[ -b "$cand" ] || continue
			mount -o ro "$cand" "$mnt" 2>/dev/null || continue
			if [ -f "$mnt/aurora-sep-luks/stage.conf" ]; then
				mount -o remount,rw "$cand" "$mnt" || exit 1
				execute_stage "$mnt"
				umount "$mnt"
				break
			fi
			umount "$mnt"
		done < <(blkid -o device -t TYPE=ext4 || :; blkid -o device -t TYPE=vfat || :)
	fi
	rmdir "$mnt" 2>/dev/null || true
}

run_staged_work

# Unlock the FileVault SEP ANS root volume if configured on kernel cmdline.
if [ -n "$ans_uuid" ]; then
	dev="/dev/disk/by-uuid/$ans_uuid"
	for _ in $(seq 1 60); do
		[ -b "$dev" ] && break
		udevadm settle --timeout=1 || true
		sleep 0.5
	done

	if [ ! -b "$dev" ]; then
		echo "aurora-sep-luks: timed out waiting for $dev" >&2
		exit 1
	fi

	if [ -b "/dev/mapper/$ans_name" ]; then
		exit 0
	fi

	# Try tokens / interactive TTY first; fall back to systemd-ask-password if needed.
	open_args=()
	[ -n "$allow_discards" ] && open_args+=("$allow_discards")

	if [ -c /dev/tty ]; then
		exec aurora-sep-luks open "${open_args[@]}" "$dev" "$ans_name"
	elif command -v systemd-ask-password >/dev/null 2>&1; then
		for _ in 1 2 3; do
			if systemd-ask-password --no-tty "Unlock FileVault SEP ANS ($ans_name):" | \
			   aurora-sep-luks open "${open_args[@]}" --key-file - "$dev" "$ans_name"; then
				exit 0
			fi
		done
		exit 1
	else
		exec aurora-sep-luks open "${open_args[@]}" "$dev" "$ans_name"
	fi
fi
