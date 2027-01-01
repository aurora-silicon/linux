/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#ifndef _DRM_APPLE_DCP_AFK_INTERNAL_H
#define _DRM_APPLE_DCP_AFK_INTERNAL_H

#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/kconfig.h>
#include <linux/list.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "afk.h"

#define RBEP_TYPE GENMASK(63, 48)

enum rbep_msg_type {
	RBEP_INIT = 0x80,
	RBEP_INIT_ACK = 0xa0,
	RBEP_GETBUF = 0x89,
	RBEP_GETBUF_ACK = 0xa1,
	RBEP_INIT_TX = 0x8a,
	RBEP_INIT_RX = 0x8b,
	RBEP_START = 0xa3,
	RBEP_START_ACK = 0x86,
	RBEP_SEND = 0xa2,
	RBEP_RECV = 0x85,
	RBEP_SPACE_AVAILABLE = 0xa7,
	RBEP_WAIT_FOR_SPACE = 0xa8,
	RBEP_SHUTDOWN = 0xc0,
	RBEP_SHUTDOWN_ACK = 0xc1,
};

#define BLOCK_SHIFT 6

#define GETBUF_SIZE GENMASK(31, 16)
#define GETBUF_TAG GENMASK(15, 0)
#define GETBUF_ACK_DVA GENMASK(47, 0)

#define INITRB_OFFSET GENMASK(47, 32)
#define INITRB_SIZE GENMASK(31, 16)
#define INITRB_TAG GENMASK(15, 0)

#define SEND_WPTR GENMASK(31, 0)

struct afk_compact_cmd {
	struct list_head node;
	struct completion done;
	u16 channel;
	u8 type;
	bool service_call;
	u16 group;
	u32 command;
	u32 request_status;
	void *output;
	size_t output_len;
	size_t copied;
	u32 retcode;
	int status;
	/* timed out, kept until its late reply, see compact_keep_orphans */
	bool orphan;
};

/* afk.c */
unsigned int afk_timeout_ms(struct apple_dcp_afkep *ep);
int afk_tx_failed_under_tx_lock(struct apple_dcp_afkep *ep);
int afk_tx_failed_locked(struct apple_dcp_afkep *ep);
int afk_tx_admit_locked(struct apple_dcp_afkep *ep);
bool afk_send_may_sleep(struct apple_dcp_afkep *ep);
int afk_send_raw_locked(struct apple_dcp_afkep *ep, u64 message);
int afk_send_ret(struct apple_dcp_afkep *ep, u64 message);
void afk_send(struct apple_dcp_afkep *ep, u64 message);
void afk_tx_published_locked(struct apple_dcp_afkep *ep, u32 old, u32 new);
bool afk_v27_sleep_reply(struct apple_dcp_afkep *ep, u32 channel,
			 u32 type, const u8 *data, size_t size);

/* afk-compact.c */
bool afk_compact_capable(struct apple_dcp_afkep *ep);
u32 afk_compact_next_status(struct apple_epic_service *service);
void afk_compact_reset_crashed_locked(struct apple_dcp_afkep *ep);
int afk_send_compact(struct apple_dcp_afkep *ep, u16 intf_id, u8 type,
		     u8 category, const void *payload, size_t payload_size,
		     size_t wire_size);
bool afk_recv_handle_compact(struct apple_dcp_afkep *ep, u32 channel,
			     u32 type, const void *data, size_t data_size);
int afk_send_compact_command(struct apple_epic_service *service, u8 type,
			     const void *payload, size_t payload_len,
			     void *output, size_t output_len,
			     u32 request_status, u32 *retcode,
			     size_t *copied, unsigned long timeout);

/* afk-epic.c */
void afk_remove_service_debugfs(struct apple_epic_service *srv);
#if IS_ENABLED(CONFIG_DRM_APPLE_DEBUG)
void afk_populate_service_debugfs(struct apple_epic_service *srv);
#else
static inline void afk_populate_service_debugfs(struct apple_epic_service *srv)
{
}
#endif
struct apple_epic_service *afk_epic_find_service(struct apple_dcp_afkep *ep,
						 u32 channel);
void afk_ticket_set(struct epic_cmd_info *cmd, enum afk_ticket_state state);
void afk_discard_pending_open(struct apple_epic_service *service);
void afk_service_worker(struct work_struct *work);
void afk_recv_handle(struct apple_dcp_afkep *ep, u32 channel, u32 type,
		     u8 *data, size_t data_size);

/* afk-cmd.c */
int afk_send_epic_token(struct apple_dcp_afkep *ep, u32 channel, u16 tag,
			enum epic_type etype, enum epic_category ecat, u8 stype,
			const void *payload, size_t payload_len, u64 token);

#if IS_ENABLED(CONFIG_KUNIT)
/* Exposed to afk-parser-test.c via VISIBLE_IF_KUNIT. */
bool afk_epic_channel_retired(struct apple_dcp_afkep *ep, u32 channel);
void afk_recv_handle_init(struct apple_dcp_afkep *ep, u32 channel,
			  u8 *payload, size_t payload_size);
void afk_recv_handle_reply(struct apple_dcp_afkep *ep, u32 channel,
			   u16 tag, void *payload, size_t payload_size);
bool afk_validate_h17p_header(const u8 *data, size_t size);
const struct apple_epic_service_ops *
afk_compact_match_service(struct apple_dcp_afkep *ep, const char *name);
struct apple_epic_service *
afk_compact_slot(struct apple_dcp_afkep *ep,
		 const struct apple_epic_service_ops *ops,
		 const char *name, s64 unit);
void afk_recv_handle_compact_init(struct apple_dcp_afkep *ep, u16 channel,
				  const void *payload, size_t payload_size);
bool afk_compact_report_dictionary(const void *payload, size_t size);
void afk_recv_compact_message(struct apple_dcp_afkep *ep, u16 intf_id,
			      const void *body, size_t size);
#endif

#endif
