// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * ane_t6021_rtclient_transport.c — T6021 (H14 / M2) ANE legacy ChMan
 * transport, SHAREDMALLOC ring service, target-to-host ring drain, and
 * read-only TD-word tracing.
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

#include "ane_t6021_rtclient.h"

static bool ane_rtclient_drain_t2h(struct ane_rtclient *ane,
				   unsigned int channel);

/* ---- boot helpers (shared with boot.c / fwload.c) ---- */

/* Allocate a firmware-visible buffer in the first free table slot. Returns
 * the slot index or a negative errno. legacy_allocated is the high-water
 * mark; legacy_live and legacy_bytes count what is allocated now.
 */
int ane_rtclient_legacy_alloc(struct ane_rtclient *ane, u64 size)
{
	struct ane_legacy_buffer *buffer;
	u32 cap = ANE_LEGACY_ALLOCS - min_t(u32, ane->retired_allocated,
					    ANE_LEGACY_ALLOCS);
	int slot;

	if (!size || !IS_ALIGNED(size, SZ_16K) || size > SZ_2M ||
	    size > ANE_LEGACY_BYTES - ane->legacy_bytes - ane->retired_bytes)
		return -E2BIG;
	slot = ane_t6021_legtab_pick(ane->legacy_buffers, ane->legacy_allocated,
				     cap);
	if (slot < 0)
		return -E2BIG;
	buffer = &ane->legacy_buffers[slot];
	buffer->cpu = dma_alloc_coherent(ane->dev, size, &buffer->dma,
					 GFP_KERNEL);
	if (!buffer->cpu)
		return -ENOMEM;
	if (!IS_ALIGNED(buffer->dma, SZ_16K) ||
	    (ane->fw && !ane_t6021_fw_alias_iova_ok(ane->fw, buffer->dma, size))) {
		dma_free_coherent(ane->dev, size, buffer->cpu, buffer->dma);
		memset(buffer, 0, sizeof(*buffer));
		return -ERANGE;
	}
	memset(buffer->cpu, 0, size);
	buffer->size = size;
	ane->legacy_bytes += size;
	ane->legacy_live++;
	if ((u32)slot == ane->legacy_allocated)
		ane->legacy_allocated++;
	return slot;
}

/* Validate the chman table the fw published in the 'IPC ' surface. */
void ane_rtclient_validate_chman(struct ane_rtclient *ane)
{
	struct ane_t6021 *a = ane->fw;
	const struct ane_t6021_chman_desc *t;
	unsigned int i, bad;

	if (!a || !a->boot_ipc) {
		dev_info(ane->dev,
			 "chman: no host IPC surface — table not validated\n");
		return;
	}
	if (ane->soc->platform) {
		int ret;

		if (!ane_fw_contains(a->boot_ipc_iova, a->boot_ipc_size,
				     a->boot_scratch_result, ANE_FW_TABLE_SIZE)) {
			dev_err(ane->dev, "27.x channel table outside IPC\n");
			return;
		}
		ane->channel_table_offset = a->boot_scratch_result - a->boot_ipc_iova;
		dma_rmb();
		memcpy(ane->channel_snapshot,
		       a->boot_ipc + ane->channel_table_offset, ANE_FW_TABLE_SIZE);
		ret = ane_fw_channels_parse(ane->channel_snapshot, a->boot_ipc_iova,
					    a->boot_ipc_size, a->boot_scratch_result,
					    ane->channels);
		dma_rmb();
		if (ret || memcmp(ane->channel_snapshot,
				  a->boot_ipc + ane->channel_table_offset,
				  ANE_FW_TABLE_SIZE)) {
			dev_err(ane->dev, "27.x channel table rejected or changed\n");
			return;
		}
		ane->chman_ok = true;
		return;
	}
	if (a->boot_ipc_size < ANE_T6021_CHMAN_TOTAL) {
		dev_warn(ane->dev,
			 "chman: IPC surface %#llx bytes < fw layout %#x — table not validated\n",
			 a->boot_ipc_size, ANE_T6021_CHMAN_TOTAL);
		return;
	}

	dma_rmb();
	t = a->boot_ipc;
	bad = ane_t6021_chman_check(t, a->boot_ipc_iova);
	for (i = 0; i < ANE_T6021_CHMAN_COUNT; i++) {
		const struct ane_t6021_chman_desc *d = &t[i];
		const struct ane_t6021_chman_static *s = &ane_t6021_chman_layout[i];

		dev_dbg(ane->dev,
			"chman[%u]: name=\"%.*s\" type=%u bit=%u size=%#llx %s (static: %s/%u/%u/%#llx/ipc+%#x)\n",
			i, ANE_T6021_CHMAN_NAME_LEN, d->name, d->type, d->bit,
			d->size,
			(bad & BIT(i)) ? "MISMATCH" : "OK",
			s->name, s->type, s->bit, s->size, s->off);
	}

	ane->chman_ok = !bad;
	if (!bad)
		for (i = 0; i < ANE_FW_CHANNELS; i++) {
			const struct ane_t6021_chman_static *c = &ane_t6021_chman_layout[i];

			ane->channels[i] = (struct ane_fw_channel) {
				.offset = c->off, .slots = c->size,
				.type = c->type, .bit = c->bit,
			};
		}
	dev_info(ane->dev, "chman: table %s (mismatch mask %#x)\n",
		 bad ? "NOT VALIDATED" : "VALIDATED", bad);
}

static bool ane_rtclient_channels_unchanged(struct ane_rtclient *ane)
{
	struct ane_t6021 *a = ane->fw;

	if (!a || !ane->chman_ok)
		return false;
	dma_rmb();
	if (ane->soc->platform)
		return !memcmp(ane->channel_snapshot,
			       a->boot_ipc + ane->channel_table_offset,
			       ANE_FW_TABLE_SIZE);
	return !ane_t6021_chman_check(a->boot_ipc, a->boot_ipc_iova);
}

static void __iomem *ane_rtclient_doorbell(struct ane_rtclient *ane)
{
	return ane->engine + (ane->soc->platform ?
		ane->soc->platform->doorbell : ANE_IPI_OFF);
}

/*
 * Answer the SHAREDMALLOC slot at *cursor if the firmware posted a request
 * there (see ane_t6021_lifetime.h). Returns 1 when a request was answered
 * and the cursor moved, 0 when the slot holds none, or a negative errno for
 * a slot no request has the shape of or an allocation that failed.
 */
static int ane_rtclient_malloc_service(struct ane_rtclient *ane,
				       unsigned int *cursor)
{
	const struct ane_fw_channel *c = &ane->channels[5];
	u64 *slot = ane->fw->boot_ipc + c->offset + (size_t)*cursor * 64;
	void __iomem *ipi = ane_rtclient_doorbell(ane);
	u64 hdr = READ_ONCE(slot[0]), size, mode;
	struct ane_legacy_buffer *buf;
	int idx;

	if (hdr & 1)
		return 0;
	/* H16 needs its own validated allocation/reply provider. Never answer
	 * it with the legacy H14 allocation index.
	 */
	if (ane->soc->platform)
		return -EOPNOTSUPP;
	dma_rmb();
	size = READ_ONCE(slot[1]);
	mode = READ_ONCE(slot[2]);
	switch (ane_t6021_mring_classify(hdr, size, mode)) {
	case ANE_T6021_MRING_IDLE:
		return 0;
	case ANE_T6021_MRING_MALLOC:
		idx = ane_rtclient_legacy_alloc(ane, size);
		if (idx < 0) {
			dev_err(ane->dev,
				"fw malloc of %#llx bytes (mode %#llx) refused %d (live %u, %zu bytes)\n",
				size, mode, idx, ane->legacy_live, ane->legacy_bytes);
			return -ENOMEM;
		}
		buf = &ane->legacy_buffers[idx];
		WRITE_ONCE(slot[1], 0);
		WRITE_ONCE(slot[2], idx + 1);
		dma_wmb();
		WRITE_ONCE(slot[0], buf->dma | 1);
		dev_dbg(ane->dev,
			"fw malloc slot %u: %#llx bytes mode %#llx -> %pad index %d (live %u, %zu bytes)\n",
			*cursor, size, mode, &buf->dma, idx + 1, ane->legacy_live,
			ane->legacy_bytes);
		break;
	case ANE_T6021_MRING_FREE:
		/* The firmware dropped its mapping before it asked and waits
		 * for this answer holding its shared-memory lock. Answer first,
		 * then give the buffer back. The command buffer never matches.
		 */
		WRITE_ONCE(slot[1], 0);
		WRITE_ONCE(slot[2], 0);
		dma_wmb();
		WRITE_ONCE(slot[0], 1);
		idx = ane_t6021_legtab_find(ane->legacy_buffers,
					    ane->legacy_allocated, hdr,
					    ane->cmd_buf);
		if (idx >= 0) {
			buf = &ane->legacy_buffers[idx];
			dma_free_coherent(ane->dev, buf->size, buf->cpu, buf->dma);
			ane->legacy_bytes -= buf->size;
			ane->legacy_live--;
			memset(buf, 0, sizeof(*buf));
		}
		if (idx >= 0)
			dev_dbg(ane->dev,
				"fw free slot %u: iova %#llx released (live %u, %zu bytes)\n",
				*cursor, hdr, ane->legacy_live, ane->legacy_bytes);
		else
			dev_info_ratelimited(ane->dev,
					     "fw free slot %u: iova %#llx is not a firmware allocation; answered, nothing released\n",
					     *cursor, hdr);
		break;
	default:
		dev_err(ane->dev,
			"fw malloc ring slot %u is not a request: %#llx %#llx %#llx\n",
			*cursor, hdr, size, mode);
		return -EPROTO;
	}
	dma_wmb();
	writel(BIT(c->bit), ipi);
	*cursor = (*cursor + 1) % c->slots;
	return 1;
}

/* Answer every request already posted, at most one ring's worth. */
static int ane_rtclient_malloc_drain(struct ane_rtclient *ane)
{
	unsigned int n;
	int ret = 0;

	for (n = 0; n < ane->channels[5].slots; n++) {
		ret = ane_rtclient_malloc_service(ane, &ane->legacy_malloc_cursor);
		if (ret <= 0)
			break;
	}
	return ret < 0 ? ret : 0;
}

/*
 * A FREE caused by a command can land after its acknowledgment. Keep
 * answering until the ring was quiet for quiet_ms, at most 64 answers.
 */
int ane_rtclient_malloc_settle(struct ane_rtclient *ane,
				      unsigned int quiet_ms)
{
	unsigned long until = jiffies + msecs_to_jiffies(quiet_ms);
	unsigned int answered = 0;
	int ret;

	while (time_before(jiffies, until)) {
		ret = ane_rtclient_malloc_service(ane, &ane->legacy_malloc_cursor);
		if (ret < 0)
			return ret;
		if (ret) {
			if (++answered > 64)
				return -EBUSY;
			until = jiffies + msecs_to_jiffies(quiet_ms);
		} else {
			usleep_range(200, 400);
		}
	}
	return 0;
}

/* What the rings held when a command timed out, for the log. */
static void ane_rtclient_dump_rings(struct ane_rtclient *ane)
{
	static const unsigned int chans[] = { 4, 5, 6 };
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(chans); i++) {
		const struct ane_fw_channel *c = &ane->channels[chans[i]];
		unsigned int cur = chans[i] == 5 ? ane->legacy_malloc_cursor :
				   ane->legacy_cmd_cursor[chans[i]];
		unsigned int n = min_t(unsigned int, c->slots, 8);

		if (!c->slots)
			continue;
		/* The whole allocation ring; T2H rings from the host cursor. */
		for (j = 0; j < n; j++) {
			unsigned int k = chans[i] == 5 ? j : (cur + j) % c->slots;
			u64 *slot = ane->fw->boot_ipc + c->offset + (size_t)k * 64;

			dev_info(ane->dev,
				 "ring ch%u slot %u: %016llx %016llx %016llx%s\n",
				 chans[i], k, READ_ONCE(slot[0]),
				 READ_ONCE(slot[1]), READ_ONCE(slot[2]),
				 k == cur ? " <- host cursor" : "");
		}
	}
	dev_info(ane->dev, "fw allocations: live %u, high water %u, %zu bytes\n",
		 ane->legacy_live, ane->legacy_allocated, ane->legacy_bytes);
}

/* Legacy ChMan exchange (post-DONE 13.5 transport). Resends to the same
 * 64-byte IO slot would wedge the ring; cursor advances after each
 * completed command (the fw treats bit0 as host-owned).
 */
int ane_rtclient_legacy_exchange(struct ane_rtclient *ane,
					struct ane_legacy_buffer *command,
				       size_t length, u16 opcode,
				       unsigned int channel,
				       unsigned long deadline)
{
	struct ane_t6021 *a = ane->fw;
	u64 *io, header;
	void __iomem *ipi = ane_rtclient_doorbell(ane);
	int result = -ETIMEDOUT;

	if (!ane->held || !ane_rtclient_channels_unchanged(ane))
		return -EPROTO;
	if (length < 8 || length > command->size ||
	    channel >= ANE_T6021_CHMAN_COUNT) {
		result = -EINVAL;
		goto out;
	}
	io = a->boot_ipc + ane->channels[channel].offset +
	     (size_t)ane->legacy_cmd_cursor[channel] * 64;

	if (!(READ_ONCE(io[0]) & 1)) {
		result = -EBUSY;
		goto out;
	}
	if (time_after_eq(jiffies, deadline))
		goto out;
	/* A FREE posted since the last command (an idle pool shrink) is
	 * answered before this command goes out.
	 */
	if (!ane->soc->platform) {
		result = ane_rtclient_malloc_drain(ane);
		if (result)
			goto out;
		result = -ETIMEDOUT;
	}
	if (ane->soc->platform) {
		result = ane_h16_command_prepare(command->cpu, length, opcode,
						 ane->channels[channel].index);
		if (result)
			goto out;
	} else {
		ane_fw_command_header(command->cpu, opcode, false);
	}
	if (ane->soc->platform)
		memset((u8 *)command->cpu + length, 0xa5, command->size - length);
	WRITE_ONCE(io[1], length);
	WRITE_ONCE(io[2], length);
	dma_wmb();
	WRITE_ONCE(io[0], command->dma);
	dma_wmb();
	writel(BIT(ane->channels[channel].bit), ipi);
	while (time_before(jiffies, deadline)) {
		u32 pending;

		if (atomic_read(&ane_t6021_quarantined)) {
			result = -EIO;
			goto out;
		}
		if (!ane_rtclient_channels_unchanged(ane)) {
			result = -EPROTO;
			goto out;
		}
		if (ane->soc->platform && opcode == ANE_H16_EXECUTE) {
			ane_rtclient_drain_t2h(ane, 6);
			if (ane->pending.quarantined) {
				result = ane->pending.error ?: -EIO;
				goto out;
			}
		}
		pending = readl(ipi + 0x8000);

		if (pending) {
			writel(pending, ipi + 0xc000);
			/* Complete the IPI acknowledgment before the
			 * next reads of the command and malloc rings.
			 */
			mb();
		}
		header = READ_ONCE(io[0]);
		if (!(header & 1)) {
			/* malloc-ring service: the fw may ask for an
			 * allocation, or give one back, while we wait.
			 */
			int served = ane_rtclient_malloc_service(ane,
								 &ane->legacy_malloc_cursor);

			if (served < 0) {
				result = served;
				goto out;
			}
		}
		/* Allocation service cannot extend the command deadline. */
		if (time_after_eq(jiffies, deadline))
			goto out;
		header = READ_ONCE(io[0]);
		if (header & 1) {
			dma_rmb();
			result = ane_fw_reply_status(header, READ_ONCE(io[1]),
						     READ_ONCE(io[2]), command->dma,
						     length, opcode, command->cpu,
						     !!ane->soc->platform);
			/* Corruption does not retire the unknown slot. A refusal
			 * retires ownership but remains a nonzero result.
			 */
			if (!ane_rtclient_channels_unchanged(ane) ||
			    (ane->soc->platform &&
			     memchr_inv((u8 *)command->cpu + length, 0xa5,
					command->size - length)))
				result = -EPROTO;
			if (result == -EREMOTEIO)
				dev_info(ane->dev, "firmware refused op=%#x ack=%#x; no retry\n",
					 opcode, get_unaligned_le16((u8 *)command->cpu + 6));
			if (!result || result == -EREMOTEIO)
				ane->legacy_cmd_cursor[channel] =
					(ane->legacy_cmd_cursor[channel] + 1) %
					ane->channels[channel].slots;
			goto out;
		}
		/* Fast poll: check the rings every 50 us instead of
		 * sleeping 1-2 ms.
		 */
		udelay(50);
	}
	dev_info(ane->dev, "LEGACY timeout ch=%u op=%#x io=%016llx\n",
		 channel, opcode, READ_ONCE(io[0]));
	ane_rtclient_dump_rings(ane);
out:
	return result;
}

/*
 * Post a command that never completes (POWER_DOWN). Same slot rules as
 * ane_rtclient_legacy_exchange(): only a host-owned slot, and every request
 * already on the SHAREDMALLOC ring is answered first, because a core in
 * WFI cannot finish that handshake. The completion field carries a mark the
 * dispatcher clears when it takes the command.
 */
int ane_rtclient_legacy_post(struct ane_rtclient *ane,
				    struct ane_legacy_buffer *command,
				    size_t length, u16 opcode,
				    unsigned int channel)
{
	u64 *io;
	int ret;

	if (!ane->held || !ane_rtclient_channels_unchanged(ane) ||
	    ane->soc->platform)
		return -EPROTO;
	if (length < 8 || length > command->size)
		return -EINVAL;
	io = ane->fw->boot_ipc + ane->channels[channel].offset +
	     (size_t)ane->legacy_cmd_cursor[channel] * 64;
	if (!(READ_ONCE(io[0]) & 1))
		return -EBUSY;
	ret = ane_rtclient_malloc_drain(ane);
	if (ret)
		return ret;
	ane_fw_command_header(command->cpu, opcode, false);
	put_unaligned_le16(ANE_T6021_DISPATCH_MARK, (u8 *)command->cpu + 6);
	WRITE_ONCE(io[1], length);
	WRITE_ONCE(io[2], length);
	dma_wmb();
	WRITE_ONCE(io[0], command->dma);
	dma_wmb();
	writel(BIT(ane->channels[channel].bit), ane_rtclient_doorbell(ane));
	return 0;
}

u16 ane_rtclient_cmd_mark(struct ane_legacy_buffer *command)
{
	return le16_to_cpu(READ_ONCE(*(__le16 *)((u8 *)command->cpu + 6)));
}

/*
 * Extra sleep after a CALL's finish event. 0 by default: the finish event
 * already marks the output in DRAM (ane_rtclient_call_wait). The 1 ms
 * default it replaces dated from a wait on dispatch signals; set it only
 * to test a suspected late output write.
 */
static unsigned int call_settle_us;
module_param(call_settle_us, uint, 0644);
MODULE_PARM_DESC(call_settle_us,
		 "Microseconds to sleep after a CALL's finish event (default 0: the event marks the output in DRAM)");

/*
 * The finish-event wait polls the coherent IO_T2H ring, so the poll cadence is
 * the whole detection lag: a uniform 50..100 us sleep adds 0..100 us of pure
 * wait to every CALL. call_poll_us is how long the head of the wait sleeps
 * only 1..2 us between looks (the real period is the hrtimer wake latency)
 * before it falls back to the 50..100 us sleep, which keeps long programs (the
 * Parakeet encoder, about 254 ms) from spending the wait on hrtimer wakeups.
 * 0 restores the uniform 50..100 us cadence. A very large value makes the
 * whole wait 1..2 us sleeps. Writable at run time (0644), so both cadences can
 * be compared in one boot.
 */
static unsigned int call_poll_us = 1000;
module_param(call_poll_us, uint, 0644);
MODULE_PARM_DESC(call_poll_us,
		 "Microseconds at the head of the CALL finish-event wait that sleep only 1..2 us between looks, then 50..100 us (default 1000; 0 = uniform 50..100 us; a very large value makes the whole wait 1..2 us sleeps)");

/* trace_td: a read-only timeline of each CALL for performance work. Off
 * by default; switch it at runtime with
 * /sys/module/ane_t6021/parameters/trace_td (no device needed). Off, the
 * CALL path is unchanged. On, the completion wait polls every 20-40 us
 * and also reads the last-committed-TD word. It reads that word only
 * while the seven ANE pmgr PS words read 0x3ff. No register is written.
 *
 * - The TD word: engine + ane_t602x_soc.trace_td_off; on T602x TM
 *   0x285c00000 + TD window 0x20400 + 0x58. Its layout: the call's nid
 *   in bits 23:16 (+1 per call), the index of the last task taken in
 *   bits 15:0. Not known on T8112, so trace_td records nothing there.
 * - The seven ANE power-state words at ane_t602x_soc.pmu_pa + ps_off
 *   (T602x: DT power-domains ane_sys_mpm 0x4000 .. ane_set4 0x4030 of
 *   the pmgr at 0x28e080000). The guard: PS words 0x3ff before any TM
 *   read, since a TM read while the compute domains are off hangs the
 *   SoC.
 *
 * Each record has a ktime_get_ns() stamp: CALL before the exchange, ACK
 * when the firmware acked it, TD for each new TD word value (word = the
 * value), EVENT for each IO_T2H event of the CALL (word = its state),
 * GATE when a PS word reads other than 0x3ff (word = its offset), DONE
 * when the wait ends (word = the TD samples taken). The buffer is
 * allocated at the first switch-on and kept until unload; each switch-on
 * empties it, and records past its end are counted in `dropped`. Read
 * it, while no CALL runs, from debugfs ane_t6021/trace_td (0400). All
 * trace state is protected by ane_t6021_fw_lock.
 */
#define ANE_TRACE_MAGIC		0x31445441	/* "ATD1" */
#define ANE_TRACE_RECS		BIT(18)
#define ANE_PMGR_PS_LAST_OFF	0x30

enum {
	ANE_TR_CALL = 1,
	ANE_TR_ACK,
	ANE_TR_TD,
	ANE_TR_EVENT,
	ANE_TR_GATE,
	ANE_TR_DONE,
};

struct ane_t6021_trace_rec {
	u64 t_ns;
	u32 word;
	u16 kind;
	u16 call;
};

struct ane_t6021_trace {
	u32 magic;
	u32 rec_size;
	u32 capacity;
	u32 n;
	u32 dropped;
	u32 calls;
	u64 reserved;
	struct ane_t6021_trace_rec r[];
};

static bool trace_td;
static bool ane_t6021_tracing;	/* the running CALL is traced */
static struct ane_t6021_trace *ane_t6021_trace;
static struct debugfs_blob_wrapper ane_t6021_trace_blob;
static struct dentry *ane_t6021_trace_dir;

static void ane_t6021_trace_add(u16 kind, u32 word)
{
	struct ane_t6021_trace *t = ane_t6021_trace;

	if (t->n == t->capacity) {
		t->dropped++;
		return;
	}
	t->r[t->n++] = (struct ane_t6021_trace_rec){
		.t_ns = ktime_get_ns(), .word = word, .kind = kind,
		.call = t->calls,
	};
}

static int ane_t6021_trace_set(const char *val, const struct kernel_param *kp)
{
	size_t size = struct_size_t(struct ane_t6021_trace, r, ANE_TRACE_RECS);
	bool on;
	int ret;

	ret = kstrtobool(val, &on);
	if (ret)
		return ret;
	mutex_lock(&ane_t6021_fw_lock);
	if (on && !ane_t6021_trace) {
		ane_t6021_trace = vzalloc(size);
		if (!ane_t6021_trace) {
			ret = -ENOMEM;
			goto out;
		}
		ane_t6021_trace->magic = ANE_TRACE_MAGIC;
		ane_t6021_trace->rec_size = sizeof(struct ane_t6021_trace_rec);
		ane_t6021_trace->capacity = ANE_TRACE_RECS;
		ane_t6021_trace_blob.data = ane_t6021_trace;
		ane_t6021_trace_blob.size = size;
		ane_t6021_trace_dir = debugfs_create_dir("ane_t6021", NULL);
		debugfs_create_blob("trace_td", 0400, ane_t6021_trace_dir,
				    &ane_t6021_trace_blob);
	}
	if (on && !trace_td) {
		ane_t6021_trace->n = 0;
		ane_t6021_trace->dropped = 0;
		ane_t6021_trace->calls = 0;
	}
	trace_td = on;
out:
	mutex_unlock(&ane_t6021_fw_lock);
	return ret;
}

static const struct kernel_param_ops ane_t6021_trace_ops = {
	.set = ane_t6021_trace_set,
	.get = param_get_bool,
};
module_param_cb(trace_td, &ane_t6021_trace_ops, &trace_td, 0644);
MODULE_PARM_DESC(trace_td,
		 "Record a read-only per-CALL TD-word timeline in debugfs ane_t6021/trace_td (default 0; T602x only)");

void ane_t6021_trace_free(void)
{
	debugfs_remove_recursive(ane_t6021_trace_dir);
	vfree(ane_t6021_trace);
}

/* IO_T2H event of a PROCEDURE_CALL, 0x28 bytes: u32 sequence, u32 0x300,
 * u64 cookie, u32 program id, u32 process id, u32 0, u32 state. The
 * firmware posts two per call: state 0 about 0.2-0.5 ms after the ack
 * whatever the program length (a long program can take its last task
 * hundreds of ms later), and state 1 when the procedure has finished.
 */
#define ANE_T2H_CALL_COOKIE_OFF		0x08
#define ANE_T2H_CALL_STATE_OFF		0x1c
#define ANE_T2H_CALL_FINISHED		1

/* The CPU address of LEN bytes at the firmware IOVA, or NULL. The firmware
 * places T2H payloads in memory the host gave it: a SHAREDMALLOC buffer or
 * the 'IPC ' surface.
 */
static const void *ane_rtclient_fw_cpu(struct ane_rtclient *ane, u64 iova,
				       size_t len)
{
	const void *found = NULL;
	u32 i;

	for (i = 0; i < ane->legacy_allocated; i++) {
		const struct ane_legacy_buffer *b = &ane->legacy_buffers[i];

		if (ane_fw_contains(b->dma, b->size, iova, len)) {
			if (!ane->soc->platform)
				return b->cpu + (iova - b->dma);
			if (found)
				return NULL;
			found = b->cpu + (iova - b->dma);
		}
	}
	if (ane_fw_contains(ane->fw->boot_ipc_iova, ane->fw->boot_ipc_size,
			    iova, len))
		return found ? NULL : ane->fw->boot_ipc + (iova - ane->fw->boot_ipc_iova);
	return found;
}

/* Return every firmware-owned slot on a target-to-host ring to the fw:
 * the fw publishes by writing the DMA address with bit0 clear; the host
 * returns the slot by setting bit0 and ringing the channel's doorbell
 * bit, as the allocation ring does. The ioctls drain channels 4/6 after
 * every completed exchange. Returns true when
 * an IO_T2H slot held the finish event of a CALL.
 */
static bool ane_rtclient_drain_t2h(struct ane_rtclient *ane,
				   unsigned int channel)
{
	const struct ane_fw_channel *c = &ane->channels[channel];
	unsigned int n = 0, slot_i = ane->legacy_cmd_cursor[channel];
	void __iomem *ipi = ane_rtclient_doorbell(ane);
	bool finished = false;

	if (!ane_rtclient_channels_unchanged(ane)) {
		atomic_set(&ane_t6021_quarantined, 1);
		if (ane->soc->platform) {
			ane->pending.error = -EPROTO;
			ane->pending.quarantined = true;
		}
		return false;
	}
	if (c->type != 1)
		return false;
	while (n < c->slots) {
		u64 *slot = ane->fw->boot_ipc + c->offset + (size_t)slot_i * 64;
		u64 hdr = READ_ONCE(slot[0]), len;

		if (hdr & 1)
			break;
		dma_rmb();
		len = READ_ONCE(slot[1]);
		dev_dbg(ane->dev, "T2H ch=%u slot=%u len=%#llx\n",
			channel, slot_i, len);
		if (ane->soc->platform) {
			u8 snapshot[0x60];
			const void *ev;
			int status;

			/* Other channels have different message types; never apply
			 * the event predicate to logs or allocation traffic.
			 */
			if (c->index != 6 || (len != sizeof(snapshot) && len != 0xc)) {
				atomic_set(&ane_t6021_quarantined, 1);
				ane->pending.error = -EPROTO;
				ane->pending.quarantined = true;
				return false;
			}
			ev = ane_rtclient_fw_cpu(ane, hdr, len);
			if (!ev) {
				atomic_set(&ane_t6021_quarantined, 1);
				ane->pending.error = -EPROTO;
				ane->pending.quarantined = true;
				return false;
			}
			memcpy(snapshot, ev, len);
			status = ane_h16_pending_dispatch(&ane->pending, snapshot,
							  len, c->index, jiffies);
			if (ane->pending.quarantined) {
				atomic_set(&ane_t6021_quarantined, 1);
				return false;
			}
			if (status == ANE_H16_EVENT_COMPLETE)
				finished = true;
		} else if (channel == 6 && len >= ANE_T2H_CALL_STATE_OFF + 4) {
			const u8 *ev = ane_rtclient_fw_cpu(ane, hdr,
							   ANE_T2H_CALL_STATE_OFF + 4);

			if (ev && ane->call_cookie &&
			    get_unaligned_le64(ev + ANE_T2H_CALL_COOKIE_OFF) ==
			    ane->call_cookie) {
				u32 state = get_unaligned_le32(ev +
							       ANE_T2H_CALL_STATE_OFF);

				if (ane_t6021_tracing)
					ane_t6021_trace_add(ANE_TR_EVENT, state);
				if (state == ANE_T2H_CALL_FINISHED)
					finished = true;
			}
		}
		n++;
		WRITE_ONCE(slot[0], hdr | 1);
		dma_wmb();
		writel(BIT(c->bit), ipi);
		slot_i = (slot_i + 1) % c->slots;
		ane->legacy_cmd_cursor[channel] = slot_i;
	}
	return finished;
}

/* The completion wait with trace_td on: the same finish-event test with a
 * 20-40 us poll, and one TD-word sample per poll under the PS-word guard
 * (see trace_td).
 */
static int ane_rtclient_call_wait_traced(struct ane_rtclient *ane,
					 unsigned long deadline)
{
	void __iomem *td = ane->engine + ane->soc->trace_td_off;
	void __iomem *ps = ioremap_np(ane->soc->pmu_pa + ane->soc->ps_off,
				      ANE_PMGR_PS_LAST_OFF + 4);
	unsigned int i, gate = ANE_PMGR_PS_LAST_OFF + 8;
	u32 last = U32_MAX, samples = 0;
	int ret = -ETIMEDOUT;

	do {
		if (ane_rtclient_drain_t2h(ane, 6)) {
			ret = 0;
			break;
		}
		if (ps) {
			for (i = 0; i <= ANE_PMGR_PS_LAST_OFF; i += 8)
				if ((readl(ps + i) & 0x3ff) != 0x3ff)
					break;
			if (i > ANE_PMGR_PS_LAST_OFF) {
				u32 w = readl(td);

				samples++;
				if (w != last)
					ane_t6021_trace_add(ANE_TR_TD, w);
				last = w;
			} else if (i != gate) {
				ane_t6021_trace_add(ANE_TR_GATE, i);
			}
			gate = i;
		}
		usleep_range(20, 40);
	} while (time_before(jiffies, deadline));
	if (ret && ane_rtclient_drain_t2h(ane, 6))
		ret = 0;
	ane_t6021_trace_add(ANE_TR_DONE, samples);
	if (ps)
		iounmap(ps);
	return ret;
}

/*
 * Wait for the PROCEDURE_CALL finish event on IO_T2H channel 6.
 * Acknowledgment, TQ status and the last-committed TD word indicate
 * dispatch rather than execution completion. The finish event marks
 * completion and output visibility, so no extra settle delay is needed.
 * Return zero on the event, or -ETIMEDOUT.
 */
static int ane_rtclient_call_wait(struct ane_rtclient *ane,
				  unsigned long deadline)
{
	unsigned int poll_us = ane->soc->platform ? 0 : READ_ONCE(call_poll_us);
	ktime_t tight_end = ktime_add_ns(ktime_get(),
					 (u64)poll_us * NSEC_PER_USEC);

	if (ane_t6021_tracing)
		return ane_rtclient_call_wait_traced(ane, deadline);
	if (time_after_eq(jiffies, deadline))
		return -ETIMEDOUT;

	do {
		if (atomic_read(&ane_t6021_quarantined))
			return -EIO;
		if (ane->soc->platform) {
			ane_rtclient_drain_t2h(ane, 6);
			if (atomic_read(&ane_t6021_quarantined))
				return ane->pending.error ?: -EIO;
			if (ane->waiting && ane->waiting->terminal)
				return ane->waiting->status;
		} else if (ane_rtclient_drain_t2h(ane, 6)) {
			return 0;
		} else if (ane_rtclient_malloc_drain(ane)) {
			/* A program waiting on an unanswered request never
			 * finishes; a malformed ring ends the call now.
			 */
			return -EPROTO;
		}
		if (poll_us && ktime_before(ktime_get(), tight_end))
			usleep_range(1, 2);
		else
			usleep_range(50, 100);
	} while (time_before(jiffies, deadline));
	if (atomic_read(&ane_t6021_quarantined))
		return -EIO;
	if (ane->soc->platform)
		return -ETIMEDOUT;
	return ane_rtclient_drain_t2h(ane, 6) ? 0 : -ETIMEDOUT;
}

int ane_rtclient_command(struct ane_rtclient *ane,
				struct ane_legacy_buffer *command,
						     size_t length, u16 opcode,
						     unsigned int channel,
						     unsigned int timeout_ms)
{
	unsigned long deadline;
	int ret;
	u64 stats_ticket = 0;
	u64 stats_submit_ns = 0;
	bool execute = ane->soc->platform ? opcode == ANE_H16_EXECUTE :
					   opcode == CSNE_CMD_PROCEDURE_CALL;

	ane_t6021_tracing = opcode == CSNE_CMD_PROCEDURE_CALL && trace_td &&
			    ane->soc->trace_td_off;
	if (ane_t6021_tracing) {
		ane_t6021_trace->calls++;
		ane_t6021_trace_add(ANE_TR_CALL, 0);
	}
	/* Producer-side stats hot path (ane_stats.h): record submit at
	 * command enqueue, completion after the call returns, one
	 * begin/complete pair per engine submission. Only
	 * CSNE_CMD_PROCEDURE_CALL is engine work; the control-plane
	 * exchanges that ride this function (LOAD_PROGRAM,
	 * CREATE_PROCESS, CH_PROPERTY_WRITE, CONFIG_GET) are not
	 * counted, so jobs matches the engine calls the workload made.
	 * The T6021 path can run concurrently (MBI per-channel rings),
	 * so overlapping calls share a busy period and busy_ns is the
	 * union of the submit-to-completion windows. tmst is 0 (no
	 * host TM on T6021; documented in the file header line).
	 * tasks = 1 (one call per submission); rc = ret. The gate is the
	 * ring, as on ane.ko: stats=0 or a failed probe allocation leaves
	 * stats_slots NULL, and the hooks must not run on a NULL ring.
	 */
	bool stats_call = ane->stats_slots && execute;

	if (ane->soc->platform && execute &&
	    (!ane->waiting || !ane->waiting->active || ane->pending.quarantined))
		return -EIO;

	/* One bounded budget covers both ACK and finish, including H14. */
	timeout_ms = min(timeout_ms, 5000U);
	deadline = ane->soc->platform && ane->waiting ?
		ane->waiting->deadline : jiffies + msecs_to_jiffies(timeout_ms);

	if (stats_call) {
		stats_submit_ns = ktime_get_ns();
		stats_ticket = ane_stats_begin(&ane->stats_ctrs,
					       &ane->stats_ring,
					       stats_submit_ns, 1);
	}
	ret = ane_rtclient_legacy_exchange(ane, command, length, opcode,
					   channel, deadline);
	if (ret) {
		ane_t6021_tracing = false;
		if (stats_call)
			ane_stats_complete(&ane->stats_ctrs,
					   &ane->stats_ring, stats_ticket,
					   ktime_get_ns(), (u32)ret, 0);
		dev_info(ane->dev, "EXCH op=%#x failed %d (fw allocs %u, %zu bytes)\n",
			 opcode, ret, ane->legacy_allocated, ane->legacy_bytes);
		atomic_set(&ane_t6021_quarantined, 1);
		if (!ane->recovering)
			ane_rtclient_recover(ane);
		return ret;
	}
	if (execute) {
		if (ane_t6021_tracing)
			ane_t6021_trace_add(ANE_TR_ACK, 0);
		ret = ane_rtclient_call_wait(ane, deadline);
		ane_t6021_tracing = false;
		if (!ret)
			dma_rmb();
		if (!ret && !ane->soc->platform && call_settle_us)
			usleep_range(call_settle_us, call_settle_us + 100);
		if (ret) {
			if (stats_call)
				ane_stats_complete(&ane->stats_ctrs,
						   &ane->stats_ring,
						   stats_ticket,
						   ktime_get_ns(),
						   (u32)ret, 0);
			dev_err(ane->dev,
				"call completion failed %d within %u ms\n",
				ret, timeout_ms);
			atomic_set(&ane_t6021_quarantined, 1);
			if (!ane->recovering)
				ane_rtclient_recover(ane);
			return ret;
		}
	}
	if (stats_call)
		ane_stats_complete(&ane->stats_ctrs, &ane->stats_ring,
				   stats_ticket, ktime_get_ns(), 0, 0);
	/* The fw talks back on the target-to-host rings (fwlog, perf);
	 * hand those slots back so the rings never fill (channels 4
	 * and 6).
	 */
	if (!ane->soc->platform)
		ane_rtclient_drain_t2h(ane, 4);
	ane_rtclient_drain_t2h(ane, 6);
	if (atomic_read(&ane_t6021_quarantined))
		return -EIO;
	/* BOs are dma_alloc_coherent memory mapped write-combined for the
	 * CPU, so no cache maintenance is needed on either side.
	 */
	return 0;
}
