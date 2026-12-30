#!/usr/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Early-boot staged migration/encrypt/decrypt executor and SEP verified-boot / ANS root unlocker.

set -euo pipefail

ans_uuid=""
ans_name="root"
luks_uuid=""
luks_name="root"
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
	aurora.sep.luks.uuid=*)
		luks_uuid="${arg#aurora.sep.luks.uuid=}"
		;;
	aurora.sep.luks.name=*)
		luks_name="${arg#aurora.sep.luks.name=}"
		;;
	aurora.sep.boot=*)
		boot_spec="${arg#aurora.sep.boot=}"
		;;
	rd.luks.options=*discard*)
		allow_discards="--allow-discards"
		;;
	esac
done

udevadm settle --timeout=15 || true

sep_initrd_loaded=""
load_sep_initrd() {
	local line

	if [ "$sep_initrd_loaded" = yes ]; then
		return 0
	fi
	sep_initrd_loaded=yes

	if [ -e /sys/module/apple_sep ]; then
		return 0
	fi

	# Only a driver with the read-only key-store phase may load in initrd.
	case "$(modinfo -F parm apple_sep 2>/dev/null || true)" in
	*keystore_only:*) ;;
	*)
		echo "aurora-sep-luks: apple_sep lacks keystore_only; skipping early SEP attach" >&2
		return 0
		;;
	esac

	# Wait for the internal NVMe iBootSystemContainer before probing apple_sep.
	udevadm wait --timeout=10 /dev/disk/by-id/aurora-sep-store 2>/dev/null || \
		udevadm settle --timeout=10 || true

	modprobe -q apple_sep keystore_only=1 || true

	if [ -e /sys/module/apple_sep ] && [ -r /usr/lib/aurora-sep/initrd-keystore.sha256 ] && \
	   [ ! -s /run/aurora-sep/initrd-keystore.sha256 ]; then
		if mkdir -p /run/aurora-sep 2>/dev/null; then
			while IFS= read -r line; do
				printf '%s\n' "$line"
			done </usr/lib/aurora-sep/initrd-keystore.sha256 \
				>/run/aurora-sep/initrd-keystore.sha256 || true
		fi
	fi
}

crypto_modules_loaded=""
load_crypto_modules() {
	if [ "$crypto_modules_loaded" = yes ]; then
		return 0
	fi
	crypto_modules_loaded=yes

	load_sep_initrd
	# apple_sep_ans depends on apple_sep; never let it auto-pull apple_sep
	# without keystore_only=1.
	if [ -e /sys/module/apple_sep ]; then
		modprobe -q apple_sep_ans || true
	fi
	modprobe -q dm_inlinecrypt || true
	modprobe -q dm_crypt || true
	udevadm settle --timeout=15 || true
}

unseal_latched=""
lock_unseal() {
	if [ "$unseal_latched" = yes ]; then
		return 0
	fi
	unseal_latched=yes
	aurora-sep-luks lock-unseal || true
}
trap lock_unseal EXIT

# Run any staged offline root encryption, decryption, or SW <-> ANS migration.
splash_hidden=""
execute_stage() {
	local boot="$1" line decrypt=""

	load_crypto_modules
	if command -v plymouth >/dev/null 2>&1 && plymouth --ping 2>/dev/null; then
		plymouth hide-splash 2>/dev/null || true
		splash_hidden=yes
	fi
	while IFS= read -r line; do
		[ "$line" != action=disable-root ] || decrypt=yes
	done < "$boot/aurora-sep-luks/stage.conf"
	aurora-sep-luks stage-exec --boot-dir "$boot" --no-initramfs || exit 1
	# A successful decrypt removed the volume named on this boot's cmdline.
	if [ "$decrypt" = yes ]; then
		ans_uuid=""
		luks_uuid=""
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

unlock_volume() {
	local vol_uuid="$1"
	local vol_name="$2"
	local label="$3"
	local dev="/dev/disk/by-uuid/$vol_uuid"
	local open_args=()
	local plymouth_active="" err="" rc=0

	for _ in $(seq 1 60); do
		[ -b "$dev" ] && break
		udevadm settle --timeout=1 || true
		sleep 0.5
	done

	if [ ! -b "$dev" ]; then
		echo "aurora-sep-luks: timed out waiting for $dev" >&2
		exit 1
	fi

	if [ -b "/dev/mapper/$vol_name" ]; then
		return 0
	fi

	[ -n "$allow_discards" ] && open_args+=("$allow_discards")

	if [ "${splash_hidden:-}" != yes ] && command -v plymouth >/dev/null 2>&1 &&
	   plymouth --ping 2>/dev/null; then
		plymouth_active=yes
	fi

	# On a plain console TTY without an active Plymouth splash (including
	# after execute_stage() hid the splash), aurora-sep-luks tries native
	# SEP verified-boot policy first (including interactive PIN if required),
	# then falls back to passphrase or recovery key if the boot chain changed.
	if [ -c /dev/tty ] && [ -z "$plymouth_active" ]; then
		aurora-sep-luks open "${open_args[@]}" "$dev" "$vol_name"
		return 0
	fi

	# Headless/Plymouth path: attempt zero-prompt SEP verified-boot unlock
	# first (--no-prompt prevents blocking behind a Plymouth splash), then
	# prompt via systemd-ask-password for a SEP policy PIN if required before
	# falling back to passphrase/recovery key.
	{ err="$(aurora-sep-luks open --no-fallback --no-prompt "${open_args[@]}" "$dev" "$vol_name" 2>&1 1>&3)"; } 3>&1 || rc=$?
	if [ "$rc" -eq 0 ]; then
		return 0
	fi
	if [ -n "$err" ]; then
		printf '%s\n' "$err" >&2
	fi

	if command -v systemd-ask-password >/dev/null 2>&1; then
		if [ "${splash_hidden:-}" = yes ] && command -v plymouth >/dev/null 2>&1 &&
		   plymouth --ping 2>/dev/null; then
			plymouth show-splash 2>/dev/null || true
			splash_hidden=""
		fi
		case "$err" in
		*"SEP policy PIN required"*)
			for _ in 1 2 3; do
				if systemd-ask-password --timeout=0 --no-tty -n \
				   "Enter SEP Policy PIN for $label ($vol_name):" | \
				   aurora-sep-luks open --no-fallback --no-prompt "${open_args[@]}" --pin-file - "$dev" "$vol_name"; then
					return 0
				fi
			done
			;;
		esac
		for _ in 1 2 3; do
			if systemd-ask-password --timeout=0 --no-tty -n \
			   "Unlock $label ($vol_name, passphrase or recovery key):" | \
			   aurora-sep-luks open "${open_args[@]}" --key-file - "$dev" "$vol_name"; then
				return 0
			fi
		done
		exit 1
	fi

	aurora-sep-luks open "${open_args[@]}" "$dev" "$vol_name"
}

if [ -n "$ans_uuid" ] || [ -n "$luks_uuid" ]; then
	load_crypto_modules
fi

if [ -n "$ans_uuid" ]; then
	unlock_volume "$ans_uuid" "$ans_name" "FileVault SEP ANS"
fi

if [ -n "$luks_uuid" ]; then
	unlock_volume "$luks_uuid" "$luks_name" "SEP Verified-Boot LUKS2"
fi

lock_unseal
