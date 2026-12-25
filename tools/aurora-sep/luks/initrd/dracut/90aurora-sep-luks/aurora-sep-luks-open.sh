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
run_staged_work() {
	local mnt="/run/aurora-sep-boot"
	local dev=""

	if [ -f /boot/aurora-sep-luks/stage.conf ]; then
		aurora-sep-luks stage-exec --boot-dir /boot --no-initramfs
		return
	fi

	if [ -n "$boot_spec" ]; then
		dev="$(findfs "$boot_spec" 2>/dev/null || true)"
	fi

	mkdir -p "$mnt"
	if [ -n "$dev" ] && [ -b "$dev" ]; then
		if mount "$dev" "$mnt" 2>/dev/null; then
			if [ -f "$mnt/aurora-sep-luks/stage.conf" ]; then
				aurora-sep-luks stage-exec --boot-dir "$mnt" --no-initramfs
			fi
			umount "$mnt" || true
		fi
		rmdir "$mnt" 2>/dev/null || true
		return
	fi

	# Probe candidate unencrypted Linux /boot partitions for stage.conf.
	while read -r cand; do
		[ -b "$cand" ] || continue
		if mount -o ro "$cand" "$mnt" 2>/dev/null; then
			if [ -f "$mnt/aurora-sep-luks/stage.conf" ]; then
				umount "$mnt" || true
				if mount -o rw "$cand" "$mnt" 2>/dev/null; then
					aurora-sep-luks stage-exec --boot-dir "$mnt" --no-initramfs
					umount "$mnt" || true
				fi
				break
			fi
			umount "$mnt" || true
		fi
	done < <(blkid -o device -t TYPE=ext4 2>/dev/null; blkid -o device -t TYPE=vfat 2>/dev/null)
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
