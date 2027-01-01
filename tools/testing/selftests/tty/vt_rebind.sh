#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# A framebuffer console that is unbound and bound again, as happens when a
# native driver replaces the firmware framebuffer, keeps its size and text.

DIR="$(dirname "$(readlink -f "$0")")"

. "${DIR}"/../kselftest/ktap_helpers.sh

skip()
{
	ktap_skip_all "$1"
	exit "$KSFT_SKIP"
}

snapshot()
{
	stty size < /dev/tty1
	cat /dev/vcs1
}

set_bind()
{
	echo "$1" > "$bind"
	# The write succeeds even when the kernel refuses.
	[ "$(cat "$bind")" = "$1" ]
}

rebind_keeps_text()
{
	set_bind 0 && set_bind 1 && [ "$(snapshot)" = "$before" ]
}

restore()
{
	echo 1 > "$bind"
	echo "$printk" > /proc/sys/kernel/printk
}

ktap_print_header

[ "$(id -u)" -eq 0 ] || skip "needs root"
[ -r /dev/vcs1 ] || skip "no /dev/vcs1"

bind=
for con in /sys/class/vtconsole/vtcon*; do
	[ -r "$con/name" ] || continue
	if grep -q "frame buffer" "$con/name" && [ "$(cat "$con/bind")" = 1 ]; then
		bind=$con/bind
		break
	fi
done
[ -n "$bind" ] || skip "no bound framebuffer console"
grep -q "dummy device" /sys/class/vtconsole/vtcon*/name || skip "no dummy console"

# Never leave the machine without its console.
printk=$(cat /proc/sys/kernel/printk)
trap restore EXIT
trap 'exit 1' HUP INT TERM

# A message about the rebind would land in the text that is compared.
echo 1 > /proc/sys/kernel/printk
# The first rebind drops a loaded font, which can change the size.
set_bind 0 || skip "cannot unbind the framebuffer console"
set_bind 1 || ktap_exit_fail_msg "cannot bind the framebuffer console again"

# The cursor has to be below the 25 rows of the dummy console.
rows=$(stty size < /dev/tty1 | cut -d " " -f 1)
[ "${rows:-0}" -gt 26 ] || skip "needs a console of more than 26 rows"

ktap_set_plan 1
printf '\033[2J\033[H' > /dev/tty1
seq "$((rows - 1))" > /dev/tty1
before=$(snapshot)
ktap_test_result "console text survives a rebind" rebind_keeps_text
ktap_finished
