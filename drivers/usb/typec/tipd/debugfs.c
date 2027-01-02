// SPDX-License-Identifier: GPL-2.0
/*
 * TI TPS6598x / Apple CD321x / SN201202x debugfs interface
 *
 * /sys/kernel/debug/usb/tipd/<device>/command
 *	Only with CONFIG_TYPEC_TPS6598X_DEBUG_COMMANDS.
 *	write: 4CC command followed by 0..64 bytes for DATA1. The command is
 *	       executed as a whole under the driver's lock. Only a small set
 *	       of commands used to talk to a connected Apple device (as
 *	       tuxvdmtool does) is accepted.
 *	       "Gaid" restarts the controller, which detaches the partner, and
 *	       returns once its firmware runs again; the driver then sets the
 *	       port up. It is refused with -EBUSY in "DBMa".
 *	read:  the 64 bytes of DATA1 that the last completed command of this
 *	       open file left behind. There is none after a "Gaid".
 *
 * /sys/kernel/debug/usb/tipd/<device>/regs
 *	read-only register access: pread() with the register as offset
 *	(0x00..0x7f) and the length (1..64 bytes) as count.
 * /sys/kernel/debug/usb/tipd/<device>/replug
 *	Only on a port tipd can replug its partner on (an SN201202x or CD321x
 *	with a connector, whose LOCK key is known from apple,debug-lock-key
 *	or from the board number in the machine's compatible).
 *	write: the seconds (1..10) the partner is disconnected for. One replug,
 *	       queued as the driver queues its own after a sleep (see
 *	       tipd_port_replug()); -EBUSY while one is queued and not yet
 *	       running. A write while one runs queues another after it.
 *
 * An open "command" file that put the controller into "DBMa" leaves that
 * mode (DBMa 0, then LOCK 0000) when it is released, unless the controller
 * was in "DBMa" already when the driver probed: that mode belongs to
 * whoever set it up before Linux (e.g. a boot loader arming Debug USB).
 */

#include <kunit/static_stub.h>
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#include "tps6598x.h"

#define TPS_REG_MAX	0x7f

/*
 * Whether an open "command" file holds the controller in "DBMa". Read
 * without tps->lock, by runtime suspend: remove unregisters only once the
 * bus has woken the controller, so no runtime suspend runs then.
 */
bool tipd_debugfs_dbma_held(struct tps6598x *tps)
{
	/* Pairs with smp_store_release() in tipd_debugfs_{un,}register(). */
	struct tipd_debugfs *debugfs = smp_load_acquire(&tps->debugfs);

	return debugfs && READ_ONCE(debugfs->dbma_holders);
}
EXPORT_SYMBOL_GPL(tipd_debugfs_dbma_held);

static bool tipd_debugfs_pm_blocked(struct tps6598x *tps)
{
	struct cd321x *cd321x;
	enum cd321x_pm_phase phase;

	if (!tps->data || tps->data->tps_struct_size < sizeof(*cd321x))
		return false;

	cd321x = container_of(tps, struct cd321x, tps);
	phase = READ_ONCE(cd321x->pm.phase);
	return phase == CD321X_PM_PREPARED || phase == CD321X_PM_REMOVED;
}

static int tipd_debugfs_exec_cmd_tmo(struct tps6598x *tps, const char *cmd,
				     size_t in_len, const u8 *in_data,
				     size_t out_len, u8 *out_data,
				     u32 cmd_timeout_ms, u32 res_delay_ms)
{
	KUNIT_STATIC_STUB_REDIRECT(tipd_debugfs_exec_cmd_tmo, tps, cmd,
				   in_len, in_data, out_len, out_data,
				   cmd_timeout_ms, res_delay_ms);
	return tps6598x_exec_cmd_tmo(tps, cmd, in_len, in_data, out_len,
				     out_data, cmd_timeout_ms, res_delay_ms);
}

static int tipd_debugfs_cold_reset(struct tps6598x *tps)
{
	KUNIT_STATIC_STUB_REDIRECT(tipd_debugfs_cold_reset, tps);
	return cd321x_cold_reset(tps);
}

static int tipd_debugfs_replug_req(struct tps6598x *tps, u8 seconds)
{
	KUNIT_STATIC_STUB_REDIRECT(tipd_debugfs_replug_req, tps, seconds);
	return tipd_replug_request(tps, seconds);
}

static struct dentry *tipd_debugfs_create_dir(const char *name,
					      struct dentry *parent)
{
	KUNIT_STATIC_STUB_REDIRECT(tipd_debugfs_create_dir, name, parent);
	return debugfs_create_dir(name, parent);
}

struct tipd_debugfs_cmd {
	char cmd[4];
	u8 min_len;
	u8 max_len;
	u32 timeout_ms;
};

static const struct tipd_debugfs_cmd tipd_debugfs_cmds[] = {
	{ "LOCK", 4, 4, 1000 },		/* unlock key, 0000 locks again */
	{ "DBMa", 1, 1, 1000 },		/* 1: enter, 0: leave debug mode */
	{ "VDMs", 5, 29, 200 },		/* SOP type/count + 1..7 VDOs */
	{ "DVEn", 4, 28, 1000 },	/* local end of a serial/debug route */
	{ "DISC", 0, 1, 1000 },		/* simulated disconnect */
	{ "Gaid", 0, 0, 0 },		/* cold reset, see cd321x_cold_reset() */
};

struct tipd_debugfs_file {
	struct tps6598x *tps;
	bool holds_dbma;
	bool have_result;
	u8 result[TPS_MAX_LEN];
};

static struct dentry *tipd_debugfs_root;
static DEFINE_MUTEX(tipd_debugfs_root_lock);

static const struct tipd_debugfs_cmd *tipd_debugfs_find_cmd(const u8 *cmd)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tipd_debugfs_cmds); i++)
		if (!memcmp(tipd_debugfs_cmds[i].cmd, cmd, 4))
			return &tipd_debugfs_cmds[i];

	return NULL;
}

/* Leave the debug mode entered through debugfs. Called with tps->lock held. */
static void tipd_debugfs_leave_dbma(struct tps6598x *tps)
{
	static const u8 lock_key[4];
	u8 out[TPS_MAX_LEN] = { };
	u8 dbma = 0;
	int ret;

	lockdep_assert_held(&tps->lock);

	if (tps->dbma_at_probe)
		return;

	ret = tipd_debugfs_exec_cmd_tmo(tps, "DBMa", sizeof(dbma), &dbma,
					sizeof(out), out, 1000, 0);
	if (ret || (out[0] & 0xf))
		dev_warn(tps->dev,
			 "debugfs: failed to leave \"DBMa\": %d (status %u)\n",
			 ret, out[0] & 0xf);

	memset(out, 0, sizeof(out));
	ret = tipd_debugfs_exec_cmd_tmo(tps, "LOCK", sizeof(lock_key), lock_key,
					sizeof(out), out, 1000, 0);
	if (ret || (out[0] & 0xf))
		dev_warn(tps->dev,
			 "debugfs: failed to lock: %d (status %u)\n",
			 ret, out[0] & 0xf);
}

static int tipd_debugfs_command_open(struct inode *inode, struct file *file)
{
	struct tipd_debugfs_file *f;

	f = kzalloc_obj(*f);
	if (!f)
		return -ENOMEM;

	f->tps = inode->i_private;
	file->private_data = f;

	return 0;
}

static int tipd_debugfs_command_release(struct inode *inode, struct file *file)
{
	struct tipd_debugfs_file *f = file->private_data;
	struct dentry *dentry = file->f_path.dentry;
	struct tps6598x *tps = f->tps;

	/*
	 * debugfs calls ->release even after the file was removed, when tps
	 * may be gone. tipd_debugfs_unregister() has then left "DBMa" itself.
	 */
	if (f->holds_dbma && !debugfs_file_get(dentry)) {
		scoped_guard(mutex, &tps->lock) {
			struct tipd_debugfs *dbg = tps->debugfs;

			if (dbg && dbg->dbma_holders) {
				unsigned int holders = dbg->dbma_holders - 1;

				WRITE_ONCE(dbg->dbma_holders, holders);
				if (!holders)
					tipd_debugfs_leave_dbma(tps);
			}
		}
		debugfs_file_put(dentry);
	}

	kfree(f);

	return 0;
}

static ssize_t tipd_debugfs_command_write_buf(struct tipd_debugfs_file *f,
					      const u8 *buf, size_t count)
{
	struct tps6598x *tps = f->tps;
	const struct tipd_debugfs_cmd *cmd;
	struct tipd_debugfs *dbg;
	u8 out[TPS_MAX_LEN] = { };
	size_t len;
	int ret;

	cmd = tipd_debugfs_find_cmd(buf);
	if (!cmd)
		return -EOPNOTSUPP;

	len = count - 4;
	if (len < cmd->min_len || len > cmd->max_len)
		return -EINVAL;
	if (!memcmp(cmd->cmd, "VDMs", 4) && (len - 1) % 4)
		return -EINVAL;
	if (!memcmp(cmd->cmd, "DVEn", 4) && len % 4)
		return -EINVAL;
	if (!memcmp(cmd->cmd, "DBMa", 4) && buf[4] > 1)
		return -EINVAL;

	guard(mutex)(&tps->lock);

	dbg = tps->debugfs;
	if (!dbg)
		return -ENODEV;

	if (tipd_debugfs_pm_blocked(tps) || work_busy(&tps->replug_work))
		return -EBUSY;

	/* Preserve inherited mode and the leases held by other open files. */
	if ((!memcmp(cmd->cmd, "DBMa", 4) && !buf[4] &&
	     (tps->dbma_at_probe ||
	      dbg->dbma_holders > (unsigned int)f->holds_dbma)) ||
	    (!memcmp(cmd->cmd, "LOCK", 4) && !memchr_inv(buf + 4, 0, 4) &&
	     (tps->dbma_at_probe || dbg->dbma_holders)))
		return -EBUSY;

	if (!memcmp(cmd->cmd, "Gaid", 4)) {
		f->have_result = false;
		ret = tipd_debugfs_cold_reset(tps);
		return ret ?: count;
	}

	ret = tipd_debugfs_exec_cmd_tmo(tps, cmd->cmd, len,
					len ? &buf[4] : NULL, sizeof(out), out,
					cmd->timeout_ms, 0);

	/* DATA1 was read back if the command ran, even if its task failed */
	f->have_result = !ret ||
			 (ret == -ETIMEDOUT && out[0] == TPS_TASK_TIMEOUT) ||
			 (ret == -EPERM && out[0] == TPS_TASK_REJECTED);
	if (f->have_result)
		memcpy(f->result, out, sizeof(out));

	if (!ret && !memcmp(cmd->cmd, "DBMa", 4) && !(out[0] & 0xf)) {
		if (buf[4] && !f->holds_dbma) {
			f->holds_dbma = true;
			WRITE_ONCE(dbg->dbma_holders, dbg->dbma_holders + 1);
		} else if (!buf[4] && f->holds_dbma) {
			f->holds_dbma = false;
			WRITE_ONCE(dbg->dbma_holders, dbg->dbma_holders - 1);
		}
	}

	return ret ?: count;
}

static ssize_t tipd_debugfs_command_write(struct file *file,
					  const char __user *ubuf,
					  size_t count, loff_t *ppos)
{
	struct tipd_debugfs_file *f = file->private_data;
	u8 buf[4 + TPS_MAX_LEN];

	if (count < 4 || count > sizeof(buf))
		return -EINVAL;

	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;

	return tipd_debugfs_command_write_buf(f, buf, count);
}

static ssize_t tipd_debugfs_command_read(struct file *file, char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct tipd_debugfs_file *f = file->private_data;

	guard(mutex)(&f->tps->lock);
	if (!f->have_result)
		return -ENODATA;

	return simple_read_from_buffer(ubuf, count, ppos, f->result,
				       sizeof(f->result));
}

static const struct file_operations tipd_debugfs_command_fops = {
	.owner = THIS_MODULE,
	.open = tipd_debugfs_command_open,
	.release = tipd_debugfs_command_release,
	.write = tipd_debugfs_command_write,
	.read = tipd_debugfs_command_read,
	.llseek = default_llseek,
};

static ssize_t tipd_debugfs_regs_read(struct file *file, char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct tps6598x *tps = file->private_data;
	u8 buf[TPS_MAX_LEN];
	int ret;

	if (*ppos < 0 || *ppos > TPS_REG_MAX)
		return -EINVAL;
	if (!count)
		return 0;
	if (count > sizeof(buf))
		return -EINVAL;

	scoped_guard(mutex, &tps->lock)
		ret = tps6598x_block_read(tps, *ppos, buf, count);
	if (ret)
		return ret;

	/* The offset selects a register; it does not advance. */
	if (copy_to_user(ubuf, buf, count))
		return -EFAULT;

	return count;
}

#define TIPD_DEBUGFS_REPLUG_MAX_S	10

static int tipd_debugfs_replug_locked(struct tps6598x *tps, u8 seconds)
{
	guard(mutex)(&tps->lock);

	if (tps->dbma_at_probe || tipd_debugfs_dbma_held(tps) ||
	    tipd_debugfs_pm_blocked(tps))
		return -EBUSY;

	return tipd_debugfs_replug_req(tps, seconds);
}

static ssize_t tipd_debugfs_replug_write(struct file *file,
					 const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct tps6598x *tps = file->private_data;
	u8 seconds;
	int ret;

	ret = kstrtou8_from_user(ubuf, count, 0, &seconds);
	if (ret)
		return ret;
	if (!seconds || seconds > TIPD_DEBUGFS_REPLUG_MAX_S)
		return -EINVAL;
	ret = tipd_debugfs_replug_locked(tps, seconds);
	return ret ? ret : count;
}

static const struct file_operations tipd_debugfs_replug_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = tipd_debugfs_replug_write,
	.llseek = noop_llseek,
};

static const struct file_operations tipd_debugfs_regs_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = tipd_debugfs_regs_read,
	.llseek = default_llseek,
};

void tipd_debugfs_register(struct tps6598x *tps)
{
	struct tipd_debugfs *dbg;
	struct dentry *root, *dentry;

	scoped_guard(mutex, &tipd_debugfs_root_lock) {
		if (!tipd_debugfs_root) {
			root = tipd_debugfs_create_dir("tipd", usb_debug_root);
			if (IS_ERR(root))
				return;
			tipd_debugfs_root = root;
		}
		root = tipd_debugfs_root;
	}

	dbg = kzalloc_obj(*dbg);
	if (!dbg)
		return;

	dentry = tipd_debugfs_create_dir(dev_name(tps->dev), root);
	if (IS_ERR(dentry)) {
		kfree(dbg);
		return;
	}

	dbg->dentry = dentry;
	/*
	 * Publish dbg before creating files so callbacks never see NULL
	 * tps->debugfs, and release-order initialization against lockless
	 * readers in tipd_debugfs_dbma_held().
	 */
	smp_store_release(&tps->debugfs, dbg);
	if (IS_ENABLED(CONFIG_TYPEC_TPS6598X_DEBUG_COMMANDS))
		debugfs_create_file("command", 0600, dbg->dentry, tps,
				    &tipd_debugfs_command_fops);
	debugfs_create_file("regs", 0400, dbg->dentry, tps,
			    &tipd_debugfs_regs_fops);
	if (tipd_replug_supported(tps))
		debugfs_create_file("replug", 0200, dbg->dentry, tps,
				    &tipd_debugfs_replug_fops);
}

void tipd_debugfs_unregister(struct tps6598x *tps)
{
	/* Pairs with smp_store_release() in tipd_debugfs_register(). */
	struct tipd_debugfs *dbg = smp_load_acquire(&tps->debugfs);

	if (!dbg)
		return;

	/* Waits for running file operations, later ones fail with -EIO */
	debugfs_remove_recursive(dbg->dentry);

	scoped_guard(mutex, &tps->lock) {
		if (dbg->dbma_holders) {
			tipd_debugfs_leave_dbma(tps);
			WRITE_ONCE(dbg->dbma_holders, 0);
		}
		/* Pairs with smp_load_acquire() in tipd_debugfs_dbma_held(). */
		smp_store_release(&tps->debugfs, NULL);
	}

	kfree(dbg);
}

void tipd_debugfs_exit(void)
{
	struct dentry *root;

	scoped_guard(mutex, &tipd_debugfs_root_lock) {
		root = tipd_debugfs_root;
		tipd_debugfs_root = NULL;
	}
	debugfs_remove(root);
}

#if IS_ENABLED(CONFIG_TYPEC_TIPD_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/test.h>
#include <linux/completion.h>

struct tipd_debugfs_test_ctx {
	struct cd321x cd;
	struct tipd_data data;
	struct device dev;
	struct tipd_debugfs dbg;
	int exec_ret;
	u8 exec_out_byte0;
	unsigned int exec_calls;
	char last_cmds[4][5];
	bool saw_out_buf[4];
	size_t saw_out_len[4];
	unsigned int replug_calls;
	bool replug_saw_lock_held;
	u8 replug_last_seconds;
	struct dentry *fail_root_dir;
	struct dentry *fail_dev_dir;
	struct completion work_started;
	struct completion work_release;
};

static struct tipd_debugfs_test_ctx *tipd_debugfs_test_cur;

static int stub_exec_cmd_tmo(struct tps6598x *tps, const char *cmd,
			     size_t in_len, const u8 *in_data,
			     size_t out_len, u8 *out_data,
			     u32 cmd_timeout_ms, u32 res_delay_ms)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_cur;
	unsigned int idx = ctx->exec_calls++;

	if (idx < ARRAY_SIZE(ctx->last_cmds)) {
		memcpy(ctx->last_cmds[idx], cmd, 4);
		ctx->last_cmds[idx][4] = '\0';
		ctx->saw_out_buf[idx] = out_data;
		ctx->saw_out_len[idx] = out_len;
	}
	if (out_data && out_len)
		out_data[0] = ctx->exec_out_byte0;
	return ctx->exec_ret;
}

static int stub_replug_req(struct tps6598x *tps, u8 seconds)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_cur;

	ctx->replug_calls++;
	ctx->replug_saw_lock_held = mutex_is_locked(&tps->lock);
	ctx->replug_last_seconds = seconds;
	return 0;
}

static struct dentry *stub_create_dir(const char *name, struct dentry *parent)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_cur;

	if (!strcmp(name, "tipd") && ctx->fail_root_dir)
		return ctx->fail_root_dir;
	if (strcmp(name, "tipd") && ctx->fail_dev_dir)
		return ctx->fail_dev_dir;
	return debugfs_create_dir(name, parent);
}

static void tipd_debugfs_test_block_work(struct work_struct *work)
{
	struct tps6598x *tps = container_of(work, struct tps6598x, replug_work);
	struct cd321x *cd = container_of(tps, struct cd321x, tps);
	struct tipd_debugfs_test_ctx *ctx =
		container_of(cd, struct tipd_debugfs_test_ctx, cd);

	complete(&ctx->work_started);
	wait_for_completion(&ctx->work_release);
}

static struct tipd_debugfs_test_ctx *
tipd_debugfs_test_setup(struct kunit *test, bool attach_dbg)
{
	struct tipd_debugfs_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	ctx->dev.init_name = "tipd-debugfs-kunit";
	ctx->data.tps_struct_size = sizeof(ctx->cd);
	ctx->cd.tps.dev = &ctx->dev;
	ctx->cd.tps.data = &ctx->data;
	mutex_init(&ctx->cd.tps.lock);
	ctx->cd.pm.phase = CD321X_PM_RUNNING;
	if (attach_dbg) {
		/* Pairs with smp_load_acquire() in tipd_debugfs_dbma_held(). */
		smp_store_release(&ctx->cd.tps.debugfs, &ctx->dbg);
	}

	init_completion(&ctx->work_started);
	init_completion(&ctx->work_release);

	tipd_debugfs_test_cur = ctx;
	kunit_activate_static_stub(test, tipd_debugfs_exec_cmd_tmo,
				   stub_exec_cmd_tmo);
	kunit_activate_static_stub(test, tipd_debugfs_replug_req,
				   stub_replug_req);

	return ctx;
}

static void tipd_debugfs_dbma_exit_status_check_test(struct kunit *test)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_setup(test, true);
	struct tipd_debugfs_file f = { .tps = &ctx->cd.tps };
	static const u8 dbma_on[5] = { 'D', 'B', 'M', 'a', 1 };
	static const u8 dbma_off[5] = { 'D', 'B', 'M', 'a', 0 };

	/* DBMa 1 with zero task status acquires a DBMa lease. */
	ctx->exec_out_byte0 = 0x00;
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_on,
						       sizeof(dbma_on)),
			(ssize_t)sizeof(dbma_on));
	KUNIT_EXPECT_TRUE(test, f.holds_dbma);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->dbg.dbma_holders), 1U);
	KUNIT_EXPECT_TRUE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));

	/* DBMa 0 with nonzero task status must retain holds_dbma and lease. */
	ctx->exec_out_byte0 = 0x05;
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_off,
						       sizeof(dbma_off)),
			(ssize_t)sizeof(dbma_off));
	KUNIT_EXPECT_TRUE(test, f.holds_dbma);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->dbg.dbma_holders), 1U);
	KUNIT_EXPECT_TRUE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));
	KUNIT_EXPECT_TRUE(test, f.have_result);
	KUNIT_EXPECT_EQ(test, f.result[0], 0x05);

	/* DBMa 0 with zero task status releases the lease cleanly. */
	ctx->exec_out_byte0 = 0x00;
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_off,
						       sizeof(dbma_off)),
			(ssize_t)sizeof(dbma_off));
	KUNIT_EXPECT_FALSE(test, f.holds_dbma);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->dbg.dbma_holders), 0U);
	KUNIT_EXPECT_FALSE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));

	tipd_debugfs_test_cur = NULL;
}

static void tipd_debugfs_leave_dbma_reads_status_test(struct kunit *test)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_setup(test, true);

	ctx->exec_out_byte0 = 0x03;
	scoped_guard(mutex, &ctx->cd.tps.lock)
		tipd_debugfs_leave_dbma(&ctx->cd.tps);

	KUNIT_ASSERT_EQ(test, ctx->exec_calls, 2U);
	KUNIT_EXPECT_STREQ(test, ctx->last_cmds[0], "DBMa");
	KUNIT_EXPECT_TRUE(test, ctx->saw_out_buf[0]);
	KUNIT_EXPECT_EQ(test, ctx->saw_out_len[0], (size_t)TPS_MAX_LEN);
	KUNIT_EXPECT_STREQ(test, ctx->last_cmds[1], "LOCK");
	KUNIT_EXPECT_TRUE(test, ctx->saw_out_buf[1]);
	KUNIT_EXPECT_EQ(test, ctx->saw_out_len[1], (size_t)TPS_MAX_LEN);

	/* Inherited DBMa at probe must skip leave_dbma completely. */
	ctx->cd.tps.dbma_at_probe = 1;
	scoped_guard(mutex, &ctx->cd.tps.lock)
		tipd_debugfs_leave_dbma(&ctx->cd.tps);
	KUNIT_EXPECT_EQ(test, ctx->exec_calls, 2U);

	tipd_debugfs_test_cur = NULL;
}

static void tipd_debugfs_command_pm_and_replug_busy_test(struct kunit *test)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_setup(test, true);
	struct tipd_debugfs_file f = { .tps = &ctx->cd.tps };
	static const u8 lock_cmd[8] = { 'L', 'O', 'C', 'K', 1, 2, 3, 4 };
	static const u8 dbma_on[5] = { 'D', 'B', 'M', 'a', 1 };

	/* PM_PREPARED and PM_REMOVED must block non-Gaid commands. */
	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_PREPARED);
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, lock_cmd,
						       sizeof(lock_cmd)),
			-EBUSY);
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_on,
						       sizeof(dbma_on)),
			-EBUSY);

	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_REMOVED);
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_on,
						       sizeof(dbma_on)),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->exec_calls, 0U);

	/* Active replug_work must also block commands with -EBUSY. */
	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_RUNNING);
	INIT_WORK(&ctx->cd.tps.replug_work, tipd_debugfs_test_block_work);
	KUNIT_ASSERT_TRUE(test,
			  queue_work(system_wq, &ctx->cd.tps.replug_work));
	wait_for_completion(&ctx->work_started);

	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, dbma_on,
						       sizeof(dbma_on)),
			-EBUSY);
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, lock_cmd,
						       sizeof(lock_cmd)),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->exec_calls, 0U);

	complete(&ctx->work_release);
	flush_work(&ctx->cd.tps.replug_work);

	/* Once replug_work finishes, commands succeed again. */
	KUNIT_EXPECT_EQ(test,
			tipd_debugfs_command_write_buf(&f, lock_cmd,
						       sizeof(lock_cmd)),
			(ssize_t)sizeof(lock_cmd));
	KUNIT_EXPECT_EQ(test, ctx->exec_calls, 1U);

	tipd_debugfs_test_cur = NULL;
}

static void tipd_debugfs_replug_write_guards_test(struct kunit *test)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_setup(test, true);

	ctx->cd.tps.dbma_at_probe = 1;
	KUNIT_EXPECT_EQ(test, tipd_debugfs_replug_locked(&ctx->cd.tps, 2),
			-EBUSY);
	ctx->cd.tps.dbma_at_probe = 0;

	WRITE_ONCE(ctx->dbg.dbma_holders, 1);
	KUNIT_EXPECT_EQ(test, tipd_debugfs_replug_locked(&ctx->cd.tps, 2),
			-EBUSY);
	WRITE_ONCE(ctx->dbg.dbma_holders, 0);

	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_PREPARED);
	KUNIT_EXPECT_EQ(test, tipd_debugfs_replug_locked(&ctx->cd.tps, 2),
			-EBUSY);
	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_REMOVED);
	KUNIT_EXPECT_EQ(test, tipd_debugfs_replug_locked(&ctx->cd.tps, 2),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->replug_calls, 0U);

	WRITE_ONCE(ctx->cd.pm.phase, CD321X_PM_RUNNING);
	KUNIT_EXPECT_EQ(test, tipd_debugfs_replug_locked(&ctx->cd.tps, 3), 0);
	KUNIT_EXPECT_EQ(test, ctx->replug_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->replug_saw_lock_held);
	KUNIT_EXPECT_EQ(test, ctx->replug_last_seconds, 3);

	tipd_debugfs_test_cur = NULL;
}

static void tipd_debugfs_lifecycle_and_err_ptr_test(struct kunit *test)
{
	struct tipd_debugfs_test_ctx *ctx = tipd_debugfs_test_setup(test, false);

	tipd_debugfs_exit();
	kunit_activate_static_stub(test, tipd_debugfs_create_dir,
				   stub_create_dir);

	/* Failing root creation must not poison tipd_debugfs_root. */
	ctx->fail_root_dir = ERR_PTR(-ENOMEM);
	tipd_debugfs_register(&ctx->cd.tps);
	KUNIT_EXPECT_NULL(test, tipd_debugfs_root);
	KUNIT_EXPECT_NULL(test, ctx->cd.tps.debugfs);
	KUNIT_EXPECT_FALSE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));

	/* Failing device dir creation leaves tps->debugfs NULL. */
	ctx->fail_root_dir = NULL;
	ctx->fail_dev_dir = ERR_PTR(-EEXIST);
	tipd_debugfs_register(&ctx->cd.tps);
	KUNIT_EXPECT_NOT_NULL(test, tipd_debugfs_root);
	KUNIT_EXPECT_NULL(test, ctx->cd.tps.debugfs);

	/* Normal register -> DBMa lease -> unregister -> exit lifecycle. */
	ctx->fail_dev_dir = NULL;
	tipd_debugfs_register(&ctx->cd.tps);
	KUNIT_ASSERT_NOT_NULL(test, ctx->cd.tps.debugfs);
	KUNIT_EXPECT_FALSE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));

	WRITE_ONCE(ctx->cd.tps.debugfs->dbma_holders, 1);
	KUNIT_EXPECT_TRUE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));

	tipd_debugfs_unregister(&ctx->cd.tps);
	KUNIT_EXPECT_NULL(test, ctx->cd.tps.debugfs);
	KUNIT_EXPECT_FALSE(test, tipd_debugfs_dbma_held(&ctx->cd.tps));
	KUNIT_EXPECT_EQ(test, ctx->exec_calls, 2U);

	tipd_debugfs_exit();
	KUNIT_EXPECT_NULL(test, tipd_debugfs_root);

	tipd_debugfs_test_cur = NULL;
}

static struct kunit_case tipd_debugfs_test_cases[] = {
	KUNIT_CASE(tipd_debugfs_dbma_exit_status_check_test),
	KUNIT_CASE(tipd_debugfs_leave_dbma_reads_status_test),
	KUNIT_CASE(tipd_debugfs_command_pm_and_replug_busy_test),
	KUNIT_CASE(tipd_debugfs_replug_write_guards_test),
	KUNIT_CASE(tipd_debugfs_lifecycle_and_err_ptr_test),
	{}
};

static struct kunit_suite tipd_debugfs_test_suite = {
	.name = "tipd_debugfs",
	.test_cases = tipd_debugfs_test_cases,
};

kunit_test_suite(tipd_debugfs_test_suite);
#endif /* IS_ENABLED(CONFIG_TYPEC_TIPD_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT) */
