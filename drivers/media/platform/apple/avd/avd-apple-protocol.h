/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef AVD_APPLE_PROTOCOL_H_
#define AVD_APPLE_PROTOCOL_H_

#include <linux/errno.h>
#include <linux/types.h>

#include "avd-queue.h"

#define AVD_APPLE_INBOX_BASE		0x01482cf8
#define AVD_APPLE_T6040_INBOX_BASE	0x01096cf8
#define AVD_APPLE_COMMAND_SIZE		0x60
#define AVD_APPLE_ABORT_WORDS		20
#define AVD_APPLE_RESULT_WORDS		20
#define AVD_APPLE_RESULT_BYTES		(AVD_APPLE_RESULT_WORDS * sizeof(u32))
#define AVD_APPLE_SHADOW_SIZE		64

#define AVD_APPLE_CMD_START_SESSION	0
#define AVD_APPLE_CMD_DECODE		1
#define AVD_APPLE_CMD_STOP_SESSION	2
#define AVD_APPLE_CMD_FRAME_DONE	4
#define AVD_APPLE_CMD_ABORT		5
#define AVD_APPLE_CMD_SET_PROPERTY	6
#define AVD_APPLE_CMD_VP_DONE		7

#define AVD_APPLE_NOTIFY_BASE		AVD_APPLE_INBOX_BASE

enum avd_apple_transport {
	AVD_APPLE_TRANSPORT_M3 = 0,
	AVD_APPLE_TRANSPORT_MBOX128 = 1,
};

/* Session opcodes all carry the 10-bit client ID in bits [31:22]. */
static inline int
avd_apple_session_command(u32 cmd[24], u32 client, u32 opcode,
			  u32 property, u32 value)
{
	unsigned int i;

	if (client >= 1024 ||
	    (opcode != AVD_APPLE_CMD_START_SESSION &&
	     opcode != AVD_APPLE_CMD_STOP_SESSION &&
	     opcode != AVD_APPLE_CMD_ABORT &&
	     opcode != AVD_APPLE_CMD_SET_PROPERTY))
		return -EINVAL;
	for (i = 0; i < 24; i++)
		cmd[i] = 0;
	cmd[0] = opcode | (client << 22);
	if (opcode == AVD_APPLE_CMD_SET_PROPERTY) {
		cmd[1] = property;
		cmd[2] = value;
	}
	return 0;
}

static inline int avd_apple_decode_prefix(struct avd_frame *f, u32 client,
					  u32 selector, u32 work_sequence)
{
	unsigned int i;

	if (f->idx >= AVD_MAX_FRAMES || client >= 1024 || selector >= 16 ||
	    work_sequence >= 6)
		return -EINVAL;
	for (i = 0; i < 24; i++)
		f->cmd[i] = 0;
	f->cmd[0] = AVD_APPLE_CMD_DECODE | (selector << 10) | (client << 22);
	f->cmd[1] = f->idx | (work_sequence << 16);
	f->cmd[3] = f->frame_num;
	return 0;
}

struct avd_apple_reply_layout {
	u8 type_word;
	u8 type_shift;
	u32 type_mask;
	u8 client_word;
	u8 client_shift;
	u32 client_mask;
	u8 frame_word;
	u8 status_word;
	u8 status_shift;
	u32 status_mask;
	u32 done_type;
	bool verified;
};

struct avd_apple_reply {
	u32 type;
	u32 client;
	u32 frame;
	u32 ack;
	int status;
};

static inline bool avd_apple_reply_is_cmd_ack(u32 type)
{
	return type == AVD_APPLE_CMD_START_SESSION ||
	       type == AVD_APPLE_CMD_DECODE ||
	       type == AVD_APPLE_CMD_STOP_SESSION ||
	       type == AVD_APPLE_CMD_SET_PROPERTY;
}

static inline int
avd_apple_parse_reply(const u32 *record, size_t words,
		      const struct avd_apple_reply_layout *layout,
		      struct avd_apple_reply *reply)
{
	u32 ack;

	if (words != AVD_APPLE_RESULT_WORDS)
		return -EMSGSIZE;
	if (!layout->verified)
		return -EOPNOTSUPP;
	if (layout->type_word >= words || layout->client_word >= words ||
	    layout->frame_word >= words || layout->status_word >= words ||
	    layout->type_shift >= 32 || layout->client_shift >= 32 ||
	    layout->status_shift >= 32 || !layout->type_mask ||
	    !layout->client_mask || !layout->status_mask ||
	    layout->done_type == AVD_APPLE_CMD_VP_DONE)
		return -EINVAL;
	reply->type = (record[layout->type_word] >> layout->type_shift) &
		      layout->type_mask;
	reply->client = (record[layout->client_word] >> layout->client_shift) &
			layout->client_mask;
	reply->frame = record[layout->frame_word];
	ack = (record[layout->status_word] >> layout->status_shift) &
	      layout->status_mask;
	reply->ack = ack;
	/* Type 7 is VP/parsing done, never final buffer ownership. */
	if (reply->type == AVD_APPLE_CMD_VP_DONE)
		return -EINPROGRESS;
	if (reply->type != layout->done_type)
		return -ENOMSG;
	reply->status = ack ? -EIO : 0;
	return 0;
}

static inline u32 avd_apple_slot_offset(u32 inbox_base, unsigned int slot)
{
	return inbox_base + AVD_APPLE_COMMAND_SIZE * slot;
}

static inline u32 avd_apple_notification(unsigned int slot)
{
	return avd_apple_slot_offset(AVD_APPLE_NOTIFY_BASE, slot);
}

static inline bool avd_apple_result_offset_valid(u32 offset, u32 dmem,
						 u32 dmem_size)
{
	if ((offset & 3) || dmem_size < AVD_APPLE_RESULT_BYTES)
		return false;
	return offset >= dmem &&
	       offset - dmem <= dmem_size - AVD_APPLE_RESULT_BYTES;
}

struct avd_apple_hw {
	const char *fw_name;
	enum avd_apple_transport transport;
	/* All offsets below are relative to a DT-owned "apple" resource. */
	u32 aperture_origin;
	u32 imem;
	u32 imem_size;
	u32 version_offset;
	u32 dmem;
	u32 dmem_size;
	u32 inbox_base;
	u32 abort_base;
	u8 work_seq_mod;
	/* Optional CTRR ITCM span/lock registers (zero when absent on M3). */
	u32 itcm_start;
	u32 itcm_end;
	u32 itcm_lock0;
	u32 itcm_lock1;
	/* MCPU run/halt control and ready flag. */
	u32 mcpu_ctrl;
	u32 mcpu_run_value;
	u32 mcpu_stop_value;
	u32 mcpu_halt;
	u32 mcpu_halt_mask;
	u32 mcpu_halt_aux;
	u32 ready;
	u32 ready_clr;
	/* M3 mailbox channel enables and IRQ enable (zero for 128-bit mailbox). */
	u32 mbox_enable[4];
	u32 irq_enable;
	u32 irq_enable_value;
	/* 128-bit mailbox link registers (zero for M3 mailbox). */
	u32 link_state;
	u8 link_state_shift;
	u32 link_state_mask;
	u32 link_up;
	u32 link_up_value;
	u32 link_down_value;
	/* Command TX and reply RX mailbox registers. */
	u32 tx_status;
	u32 tx_status_mask;
	u32 notify;
	u32 abort_status;
	u32 abort_notify;
	u32 receive;
	u32 receive_status;
	u32 receive_mask;
	u32 receive_ack;
	u32 receive_ack_value;
	struct avd_apple_reply_layout reply;
	/*
	 * Optional protocol-specific DMA address width in bits (1..64). Zero
	 * means the backend has no narrower wire limit than the attached IOMMU
	 * domain's enforced aperture (e.g. 42-bit DART IOVA on T6040/T6041).
	 */
	u8 dma_addr_bits;
	/* Match-data fact, never a module parameter or a userspace setting. */
	bool verified;
};

extern const struct avd_apple_hw avd_t6040_apple_hw;
extern const struct avd_apple_hw avd_borage_hw;
extern const u8 avd_borage_config[64];

#endif /* AVD_APPLE_PROTOCOL_H_ */
