#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A mirror can publish a new Release file before the matching Packages
# index. Acquire::Retries does not retry that size mismatch.
set -eu
update=(sudo env LC_ALL=C apt-get update -o APT::Update::Error-Mode=any -o Acquire::Retries=3)
if log=$("${update[@]}" 2>&1); then
	printf '%s\n' "$log"
	exit 0
else
	rc=$?
fi
printf '%s\n' "$log" >&2
case "$log" in
	*'File has unexpected size ('*'Mirror sync in progress?'*) ;;
	*) exit "$rc" ;;
esac
[ "$rc" -eq 100 ] || exit "$rc"

# Refresh all indices once. Keep the same sources and verification rules.
sleep 20
exec "${update[@]}"
