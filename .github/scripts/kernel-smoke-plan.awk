# SPDX-License-Identifier: GPL-2.0-only
# Split modules.order over the smoke guests so that they finish together: each
# module goes to the guest with the least work so far, the slow ones first.
# Every guest loads its modules in modules.order order. The shard jobs and the
# smoke gate each compute this split, so it uses whole numbers only and never
# depends on awk's array order.
BEGIN {
	for (i = 0; i < shards; i++) {
		file = out "/modules." i
		printf "%s", "" > file
		close(file)
	}
	# Seconds under emulation on GitHub's arm64 runners, slowest first. The
	# other modules take 0.15 s on average. A wrong or missing number only
	# makes the guests finish less evenly.
	slow = split("iommu_pt_kunit_test 240 tcrypt 116 raid6_kunit 104 " \
		"afk-service-test 74 appledrm 72 cs_dsp_test 61 " \
		"drm-sched-tests 51 dmabuf_kunit 35 " \
		"kfence_test 29 test_ratelimit 25 ane_h16_program_test 25 " \
		"gpu_buddy_tests 25 ext4-test 15 test_rtc_lib 11 " \
		"printk_ringbuffer_kunit_test 10 xe_display_test 9 " \
		"amdgpu_dm_dmub_test 9 amdgpu_dm_crtc_test 9 cd321x-irq-test 9 " \
		"drm_panic_helper_test 7 snd-soc-cs35l56-shared-test 6 " \
		"crc_kunit 6 time_test 6 memcpy_kunit 6 snd-soc-cs42l84 5 " \
		"amdgpu_dm_connector_test 5 port-power-test 5 slub_kunit 5", table, " ")
	for (i = 1; i < slow; i += 2)
		listed[table[i]] = 1
}
# Keep the registration collisions covered by the expected-failure list in
# the same guest.
function load_group(path) {
	if (path ~ /\/net\/6lowpan\/nhc_/) return "lowpan"
	if (path ~ /\/(snd-soc-)?uda1342\.ko/) return "uda1342"
	return ""
}
function assign(line, work,    group, best, i) {
	group = load_group(path[line])
	if (group != "" && (group in groups)) {
		best = groups[group]
	} else {
		best = 0
		for (i = 1; i < shards; i++)
			if (load[i] + 0 < load[best] + 0) best = i
		if (group != "") groups[group] = best
	}
	load[best] += work
	shard[line] = best
}
NF {
	path[++lines] = $0
	name = $0
	sub(/^.*\//, "", name)
	sub(/\.ko.*$/, "", name)
	if (name in listed) line_of[name] = lines
}
END {
	for (i = 1; i < slow; i += 2)
		if (table[i] in line_of) assign(line_of[table[i]], table[i + 1] * 100)
	for (line = 1; line <= lines; line++)
		if (!(line in shard)) assign(line, 15)
	for (line = 1; line <= lines; line++)
		print path[line] > (out "/modules." shard[line])
}
