// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Exercise the production helpers with deterministic shuffled completions. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../avd-apple-protocol.h"
#include "../avd-queue-internal.h"

int main(void)
{
	struct avd_frame pool[AVD_MAX_FRAMES] = {};
	int clients[3];
	u64 last[3] = {}, seq = 0;
	u32 rng = 0x3851, old_tag[AVD_MAX_FRAMES] = {};
	unsigned int i, step, completed = 0;

	for (i = 0; i < AVD_MAX_FRAMES; i++)
		pool[i].idx = i;
	for (step = 0; step < 100000; step++) {
		struct avd_frame *f;

		rng = rng * 1664525 + 1013904223;
		f = &pool[(rng >> 16) & 15];
		if (f->state == AVD_FRAME_FREE) {
			struct avd_ctx *ctx = (void *)&clients[(rng >> 8) % 3];

			assert(!avd_slot_reserve(f, ctx, ++seq));
			assert(!avd_slot_complete(f, f->tag, 0));
			f->deadline = step + 100;
			f->state = AVD_FRAME_SUBMITTED;
			assert(!avd_slot_complete(f, old_tag[f->idx], 0));
			old_tag[f->idx] = f->tag;
		} else if (f->state == AVD_FRAME_SUBMITTED) {
			assert(avd_slot_complete(f, f->tag, (rng & 1) ? -EIO : 0));
			assert(!avd_slot_complete(f, f->tag, 0));
		}
		for (i = 0; i < AVD_MAX_FRAMES; i++) {
			unsigned int c;

			f = &pool[i];
			if (f->state != AVD_FRAME_DONE || !avd_slot_first(pool, f))
				continue;
			for (c = 0; c < 3; c++)
				if (f->ctx == (void *)&clients[c])
					break;
			assert(c < 3 && f->seq > last[c]);
			last[c] = f->seq;
			f->state = AVD_FRAME_FREE;
			completed++;
		}
	}
	for (i = 0; i < 8; i++) {
		assert(avd_inbox_full(i, (i + 1) & 7));
		assert(!avd_inbox_full(i, (i + 2) & 7));
		assert(avd_apple_notification(i) == 0x01482cf8U + 0x60 * i);
	}
	{
		struct avd_apple_reply_layout layout = {
			.type_word = 0, .type_shift = 0, .type_mask = 0x1f,
			.client_word = 0, .client_shift = 22, .client_mask = 0x3ff,
			.frame_word = 1, .status_word = 0, .status_shift = 5,
			.status_mask = 0xf, .done_type = AVD_APPLE_CMD_FRAME_DONE,
			.verified = true,
		};
		struct avd_apple_reply reply;
		u32 record[20] = { AVD_APPLE_CMD_VP_DONE | (9U << 22), 1234, 999 };
		u32 cmd[24];

		assert(avd_apple_parse_reply(record, 20, &layout, &reply) == -EINPROGRESS);
		record[0] = AVD_APPLE_CMD_FRAME_DONE | (9U << 22);
		assert(!avd_apple_parse_reply(record, 20, &layout, &reply));
		assert(reply.frame == 1234 && reply.client == 9 && !reply.status);
		record[0] = AVD_APPLE_CMD_FRAME_DONE | (2U << 5) | (9U << 22);
		assert(!avd_apple_parse_reply(record, 20, &layout, &reply));
		assert(reply.ack == 2 && reply.status == -EIO);
		assert(avd_apple_parse_reply(record, 19, &layout, &reply) == -EMSGSIZE);
		assert(avd_apple_result_offset_valid(0x01094000, 0x01094000, 0x12000));
		assert(!avd_apple_result_offset_valid(0x010a5fb4, 0x01094000, 0x12000));
		assert(!avd_apple_session_command(cmd, 9, AVD_APPLE_CMD_SET_PROPERTY, 3, 7));
		assert(cmd[0] == (AVD_APPLE_CMD_SET_PROPERTY | (9U << 22)));
	}
	assert(completed > 1000);
	{
		struct avd_frame ordered[AVD_MAX_FRAMES] = {};
		struct avd_ctx *a = (void *)&clients[0], *b = (void *)&clients[1];

		ordered[1].idx = 1;
		ordered[2].idx = 2;
		assert(!avd_slot_reserve(&ordered[0], a, 1));
		assert(!avd_slot_reserve(&ordered[1], a, 2));
		assert(!avd_slot_reserve(&ordered[2], b, 3));
		assert(avd_slot_submit_first(ordered, &ordered[0]));
		assert(!avd_slot_submit_first(ordered, &ordered[1]));
		assert(avd_slot_submit_first(ordered, &ordered[2]));
		ordered[0].state = AVD_FRAME_SUBMITTED;
		assert(avd_slot_submit_first(ordered, &ordered[1]));
		avd_slot_submit_result(&ordered[0], -EBUSY);
		assert(!avd_slot_submit_first(ordered, &ordered[1]));
		ordered[0].state = AVD_FRAME_DONE;
		assert(avd_slot_submit_first(ordered, &ordered[1]));
	}
	printf("PASS: 100000 shuffled operations, %u ordered retirements\n", completed);
	return 0;
}
