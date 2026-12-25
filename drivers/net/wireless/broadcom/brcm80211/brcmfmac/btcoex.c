// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2013 Broadcom Corporation
 */
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/netdevice.h>
#include <net/cfg80211.h>
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <linux/completion.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#endif

#include <brcmu_wifi.h>
#include <brcmu_utils.h>
#include <defs.h>
#include "core.h"
#include "bus.h"
#include "debug.h"
#include "fwil.h"
#include "fwil_types.h"
#include "btcoex.h"
#include "p2p.h"
#include "cfg80211.h"

/* T1 start SCO/eSCO priority suppression */
#define BRCMF_BTCOEX_OPPR_WIN_TIME   msecs_to_jiffies(2000)

/* BT registers values during DHCP */
#define BRCMF_BT_DHCP_REG50 0x8022
#define BRCMF_BT_DHCP_REG51 0
#define BRCMF_BT_DHCP_REG64 0
#define BRCMF_BT_DHCP_REG65 0
#define BRCMF_BT_DHCP_REG71 0
#define BRCMF_BT_DHCP_REG66 0x2710
#define BRCMF_BT_DHCP_REG41 0x33
#define BRCMF_BT_DHCP_REG68 0x190

/* number of samples for SCO detection */
#define BRCMF_BT_SCO_SAMPLES 12

/**
* enum brcmf_btcoex_state - BT coex DHCP state machine states
* @BRCMF_BT_DHCP_IDLE: DCHP is idle
* @BRCMF_BT_DHCP_START: DHCP started, wait before
*	boosting wifi priority
* @BRCMF_BT_DHCP_OPPR_WIN: graceful DHCP opportunity ended,
*	boost wifi priority
* @BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT: wifi priority boost end,
*	restore defaults
*/
enum brcmf_btcoex_state {
	BRCMF_BT_DHCP_IDLE,
	BRCMF_BT_DHCP_START,
	BRCMF_BT_DHCP_OPPR_WIN,
	BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT
};

/**
 * struct brcmf_btcoex_info - BT coex related information
 * @lock: serializes state machine, firmware register save/restore, and teardown
 * @stopping: set during detach to prevent re-arming timer or work
 * @vif: interface for which request was done.
 * @timer: timer for DHCP state machine
 * @timeout: configured timeout.
 * @timer_on: DHCP timer active (protected by @lock)
 * @dhcp_done: DHCP finished before T1/T2 timer expiration
 * @bt_state: DHCP state machine state
 * @work: DHCP state machine work
 * @cfg: driver private data for cfg80211 interface
 * @reg66: saved value of btc_params 66
 * @reg41: saved value of btc_params 41
 * @reg68: saved value of btc_params 68
 * @saved_regs_part1: flag indicating regs 66,41,68
 *	have been saved
 * @reg50: saved value of btc_params 50
 * @reg51: saved value of btc_params 51
 * @reg64: saved value of btc_params 64
 * @reg65: saved value of btc_params 65
 * @reg71: saved value of btc_params 71
 * @saved_regs_part2: flag indicating regs 50,51,64,65,71
 *	have been saved
 */
struct brcmf_btcoex_info {
	struct mutex lock; /* serializes state machine and teardown */
	bool stopping;
	struct brcmf_cfg80211_vif *vif;
	struct timer_list timer;
	unsigned long timeout;
	bool timer_on;
	bool dhcp_done;
	enum brcmf_btcoex_state bt_state;
	struct work_struct work;
	struct brcmf_cfg80211_info *cfg;
	u32 reg66;
	u32 reg41;
	u32 reg68;
	bool saved_regs_part1;
	u32 reg50;
	u32 reg51;
	u32 reg64;
	u32 reg65;
	u32 reg71;
	bool saved_regs_part2;
};

static bool brcmf_btcoex_can_access_fw(struct brcmf_if *ifp)
{
	return !ifp->drvr || !ifp->drvr->bus_if ||
	       ifp->drvr->bus_if->state == BRCMF_BUS_UP;
}

/**
 * brcmf_btcoex_params_write() - write btc_params firmware variable
 * @ifp: interface
 * @addr: btc_params register number
 * @data: data to write
 */
static s32 brcmf_btcoex_params_write(struct brcmf_if *ifp, u32 addr, u32 data)
{
	struct {
		__le32 addr;
		__le32 data;
	} reg_write;

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(brcmf_btcoex_params_write, ifp, addr, data);
#endif
	reg_write.addr = cpu_to_le32(addr);
	reg_write.data = cpu_to_le32(data);
	return brcmf_fil_iovar_data_set(ifp, "btc_params",
					&reg_write, sizeof(reg_write));
}

/**
 * brcmf_btcoex_params_read() - read btc_params firmware variable
 * @ifp: interface
 * @addr: btc_params register number
 * @data: read data
 */
static s32 brcmf_btcoex_params_read(struct brcmf_if *ifp, u32 addr, u32 *data)
{
	*data = addr;

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(brcmf_btcoex_params_read, ifp, addr, data);
#endif
	return brcmf_fil_iovar_int_query(ifp, "btc_params", data);
}

static void brcmf_btcoex_notify_stopped(struct brcmf_cfg80211_vif *vif)
{
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(brcmf_btcoex_notify_stopped, vif);
#endif
	cfg80211_crit_proto_stopped(&vif->wdev, GFP_KERNEL);
}

/**
 * brcmf_btcoex_boost_wifi() - control BT SCO/eSCO parameters
 * @btci: BT coex info
 * @trump_sco:
 *	true - set SCO/eSCO parameters for compatibility
 *		during DHCP window
 *	false - restore saved parameter values
 *
 * Enhanced BT COEX settings for eSCO compatibility during DHCP window
 */
static void brcmf_btcoex_boost_wifi(struct brcmf_btcoex_info *btci,
				    bool trump_sco)
{
	struct brcmf_if *ifp = btci->cfg && btci->cfg->pub ?
			       brcmf_get_ifp(btci->cfg->pub, 0) : NULL;

	if (!ifp || !brcmf_btcoex_can_access_fw(ifp)) {
		if (!trump_sco)
			btci->saved_regs_part2 = false;
		return;
	}

	if (trump_sco && !btci->saved_regs_part2) {
		u32 reg50, reg51, reg64, reg65, reg71;

		/* this should reduce eSCO agressive
		 * retransmit w/o breaking it
		 */

		/* save current */
		brcmf_dbg(INFO, "new SCO/eSCO coex algo {save & override}\n");
		if (brcmf_btcoex_params_read(ifp, 50, &reg50) ||
		    brcmf_btcoex_params_read(ifp, 51, &reg51) ||
		    brcmf_btcoex_params_read(ifp, 64, &reg64) ||
		    brcmf_btcoex_params_read(ifp, 65, &reg65) ||
		    brcmf_btcoex_params_read(ifp, 71, &reg71)) {
			brcmf_err("failed to save btcoex part2 params\n");
			return;
		}

		btci->reg50 = reg50;
		btci->reg51 = reg51;
		btci->reg64 = reg64;
		btci->reg65 = reg65;
		btci->reg71 = reg71;
		btci->saved_regs_part2 = true;
		brcmf_dbg(INFO,
			  "saved bt_params[50,51,64,65,71]: 0x%x 0x%x 0x%x 0x%x 0x%x\n",
			  btci->reg50, btci->reg51, btci->reg64,
			  btci->reg65, btci->reg71);

		/* pacify the eSco   */
		brcmf_btcoex_params_write(ifp, 50, BRCMF_BT_DHCP_REG50);
		brcmf_btcoex_params_write(ifp, 51, BRCMF_BT_DHCP_REG51);
		brcmf_btcoex_params_write(ifp, 64, BRCMF_BT_DHCP_REG64);
		brcmf_btcoex_params_write(ifp, 65, BRCMF_BT_DHCP_REG65);
		brcmf_btcoex_params_write(ifp, 71, BRCMF_BT_DHCP_REG71);

	} else if (!trump_sco && btci->saved_regs_part2) {
		/* restore previously saved bt params */
		brcmf_dbg(INFO, "Do new SCO/eSCO coex algo {restore}\n");
		brcmf_btcoex_params_write(ifp, 50, btci->reg50);
		brcmf_btcoex_params_write(ifp, 51, btci->reg51);
		brcmf_btcoex_params_write(ifp, 64, btci->reg64);
		brcmf_btcoex_params_write(ifp, 65, btci->reg65);
		brcmf_btcoex_params_write(ifp, 71, btci->reg71);

		brcmf_dbg(INFO,
			  "restored bt_params[50,51,64,65,71]: 0x%x 0x%x 0x%x 0x%x 0x%x\n",
			  btci->reg50, btci->reg51, btci->reg64,
			  btci->reg65, btci->reg71);

		btci->saved_regs_part2 = false;
	} else if (!trump_sco) {
		brcmf_dbg(INFO, "attempted to restore not saved BTCOEX params\n");
	}
}

/**
 * brcmf_btcoex_is_sco_active() - check if SCO/eSCO is active
 * @ifp: interface
 *
 * return: true if SCO/eSCO session is active
 */
static bool brcmf_btcoex_is_sco_active(struct brcmf_if *ifp)
{
	int ioc_res = 0;
	bool res = false;
	int sco_id_cnt = 0;
	u32 param27;
	int i;

	for (i = 0; i < BRCMF_BT_SCO_SAMPLES; i++) {
		ioc_res = brcmf_btcoex_params_read(ifp, 27, &param27);

		if (ioc_res < 0) {
			brcmf_err("ioc read btc params error\n");
			break;
		}

		brcmf_dbg(INFO, "sample[%d], btc_params 27:%x\n", i, param27);

		if ((param27 & 0x6) == 2) { /* count both sco & esco  */
			sco_id_cnt++;
		}

		if (sco_id_cnt > 2) {
			brcmf_dbg(INFO,
				  "sco/esco detected, pkt id_cnt:%d samples:%d\n",
				  sco_id_cnt, i);
			res = true;
			break;
		}
	}
	brcmf_dbg(TRACE, "exit: result=%d\n", res);
	return res;
}

/*
 * btcmf_btcoex_save_part1() - save first step parameters.
 */
static int btcmf_btcoex_save_part1(struct brcmf_btcoex_info *btci)
{
	struct brcmf_if *ifp;
	u32 reg66, reg41, reg68;

	if (!btci->vif || !btci->vif->ifp)
		return -ENODEV;
	ifp = btci->vif->ifp;

	if (!btci->saved_regs_part1) {
		/* Retrieve and save original reg value */
		if (brcmf_btcoex_params_read(ifp, 66, &reg66) ||
		    brcmf_btcoex_params_read(ifp, 41, &reg41) ||
		    brcmf_btcoex_params_read(ifp, 68, &reg68)) {
			brcmf_err("failed to save btcoex part1 params\n");
			return -EIO;
		}
		btci->reg66 = reg66;
		btci->reg41 = reg41;
		btci->reg68 = reg68;
		btci->saved_regs_part1 = true;
		brcmf_dbg(INFO,
			  "saved btc_params regs (66,41,68) 0x%x 0x%x 0x%x\n",
			  btci->reg66, btci->reg41,
			  btci->reg68);
	}

	return 0;
}

/*
 * brcmf_btcoex_restore_part1() - restore first step parameters.
 */
static void brcmf_btcoex_restore_part1(struct brcmf_btcoex_info *btci)
{
	struct brcmf_if *ifp;

	if (btci->saved_regs_part1) {
		btci->saved_regs_part1 = false;
		if (!btci->vif || !btci->vif->ifp ||
		    !brcmf_btcoex_can_access_fw(btci->vif->ifp))
			return;
		ifp = btci->vif->ifp;
		brcmf_btcoex_params_write(ifp, 66, btci->reg66);
		brcmf_btcoex_params_write(ifp, 41, btci->reg41);
		brcmf_btcoex_params_write(ifp, 68, btci->reg68);
		brcmf_dbg(INFO,
			  "restored btc_params regs {66,41,68} 0x%x 0x%x 0x%x\n",
			  btci->reg66, btci->reg41,
			  btci->reg68);
	}
}

/*
 * brcmf_btcoex_reset_idle_locked() - stop timer, restore firmware parameters,
 * and return the state machine to IDLE while holding btci->lock.
 */
static void brcmf_btcoex_reset_idle_locked(struct brcmf_btcoex_info *btci,
					   bool notify)
{
	lockdep_assert_held(&btci->lock);

	if (btci->timer_on) {
		btci->timer_on = false;
		timer_delete_sync(&btci->timer);
	}
	brcmf_btcoex_boost_wifi(btci, false);
	if (notify && btci->vif)
		brcmf_btcoex_notify_stopped(btci->vif);
	brcmf_btcoex_restore_part1(btci);
	btci->vif = NULL;
	btci->dhcp_done = false;
	btci->bt_state = BRCMF_BT_DHCP_IDLE;
}

/*
 * brcmf_btcoex_timerfunc() - BT coex timer callback
 */
static void brcmf_btcoex_timerfunc(struct timer_list *t)
{
	struct brcmf_btcoex_info *bt_local = timer_container_of(bt_local, t,
								timer);
	brcmf_dbg(TRACE, "enter\n");

	schedule_work(&bt_local->work);
}

/**
 * brcmf_btcoex_handler() - BT coex state machine work handler
 * @work: work
 */
static void brcmf_btcoex_handler(struct work_struct *work)
{
	struct brcmf_btcoex_info *btci;

	btci = container_of(work, struct brcmf_btcoex_info, work);

	mutex_lock(&btci->lock);
	if (btci->stopping || btci->bt_state == BRCMF_BT_DHCP_IDLE)
		goto out;

	if (btci->timer_on) {
		btci->timer_on = false;
		timer_delete_sync(&btci->timer);
	}

	switch (btci->bt_state) {
	case BRCMF_BT_DHCP_START:
		if (btci->dhcp_done) {
			brcmf_dbg(INFO, "DHCP done before T1 start\n");
			goto idle;
		}
		/* DHCP started provide OPPORTUNITY window
		 * to get DHCP address
		 */
		brcmf_dbg(INFO, "DHCP started\n");
		btci->bt_state = BRCMF_BT_DHCP_OPPR_WIN;
		if (btci->timeout < BRCMF_BTCOEX_OPPR_WIN_TIME) {
			mod_timer(&btci->timer, jiffies + btci->timeout);
			btci->timeout = 0;
		} else {
			btci->timeout -= BRCMF_BTCOEX_OPPR_WIN_TIME;
			mod_timer(&btci->timer,
				  jiffies + BRCMF_BTCOEX_OPPR_WIN_TIME);
		}
		btci->timer_on = true;
		break;

	case BRCMF_BT_DHCP_OPPR_WIN:
		if (btci->dhcp_done || !btci->timeout) {
			brcmf_dbg(INFO, "DHCP done before T1 expiration\n");
			goto idle;
		}

		/* DHCP is not over yet, start lowering BT priority */
		brcmf_dbg(INFO, "DHCP T1:%d expired\n",
			  jiffies_to_msecs(BRCMF_BTCOEX_OPPR_WIN_TIME));
		brcmf_btcoex_boost_wifi(btci, true);

		btci->bt_state = BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT;
		mod_timer(&btci->timer, jiffies + btci->timeout);
		btci->timer_on = true;
		break;

	case BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT:
		if (btci->dhcp_done)
			brcmf_dbg(INFO, "DHCP done before T2 expiration\n");
		else
			brcmf_dbg(INFO, "DHCP T2:%d expired\n",
				  BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT);

		goto idle;

	default:
		brcmf_err("invalid state=%d !!!\n", btci->bt_state);
		goto idle;
	}

out:
	mutex_unlock(&btci->lock);
	return;

idle:
	brcmf_btcoex_reset_idle_locked(btci, true);
	mutex_unlock(&btci->lock);
}

/**
 * brcmf_btcoex_attach() - initialize BT coex data
 * @cfg: driver private cfg80211 data
 *
 * return: 0 on success
 */
int brcmf_btcoex_attach(struct brcmf_cfg80211_info *cfg)
{
	struct brcmf_btcoex_info *btci;

	brcmf_dbg(TRACE, "enter\n");

	btci = kzalloc_obj(*btci);
	if (!btci)
		return -ENOMEM;

	mutex_init(&btci->lock);
	btci->stopping = false;
	btci->bt_state = BRCMF_BT_DHCP_IDLE;

	/* Set up timer for BT  */
	btci->timer_on = false;
	btci->timeout = BRCMF_BTCOEX_OPPR_WIN_TIME;
	timer_setup(&btci->timer, brcmf_btcoex_timerfunc, 0);
	btci->cfg = cfg;
	btci->saved_regs_part1 = false;
	btci->saved_regs_part2 = false;

	INIT_WORK(&btci->work, brcmf_btcoex_handler);

	cfg->btcoex = btci;
	return 0;
}

/**
 * brcmf_btcoex_stop() - quiesce BT coex before interface teardown
 * @cfg: driver private cfg80211 data
 *
 * Permanently prevents new sessions, shuts down the timer and work item, and
 * clears saved state and btci->vif before interfaces are freed.
 */
void brcmf_btcoex_stop(struct brcmf_cfg80211_info *cfg)
{
	struct brcmf_btcoex_info *btci;

	brcmf_dbg(TRACE, "enter\n");

	if (!cfg || !cfg->btcoex)
		return;
	btci = cfg->btcoex;

	mutex_lock(&btci->lock);
	btci->stopping = true;
	mutex_unlock(&btci->lock);

	timer_shutdown_sync(&btci->timer);
	cancel_work_sync(&btci->work);

	mutex_lock(&btci->lock);
	brcmf_btcoex_reset_idle_locked(btci, false);
	mutex_unlock(&btci->lock);
}

/**
 * brcmf_btcoex_vif_removed() - detach BT coex state from a removed vif
 * @cfg: driver private cfg80211 data
 * @vif: virtual interface about to be freed
 */
void brcmf_btcoex_vif_removed(struct brcmf_cfg80211_info *cfg,
			      struct brcmf_cfg80211_vif *vif)
{
	struct brcmf_btcoex_info *btci;

	if (!cfg || !cfg->btcoex || !vif)
		return;
	btci = cfg->btcoex;

	mutex_lock(&btci->lock);
	if (btci->vif == vif)
		brcmf_btcoex_reset_idle_locked(btci, true);
	mutex_unlock(&btci->lock);
}

/**
 * brcmf_btcoex_detach - clean BT coex data
 * @cfg: driver private cfg80211 data
 */
void brcmf_btcoex_detach(struct brcmf_cfg80211_info *cfg)
{
	struct brcmf_btcoex_info *btci;

	brcmf_dbg(TRACE, "enter\n");

	if (!cfg || !cfg->btcoex)
		return;

	brcmf_btcoex_stop(cfg);

	btci = cfg->btcoex;
	cfg->btcoex = NULL;
	mutex_destroy(&btci->lock);
	kfree(btci);
}

static void brcmf_btcoex_dhcp_start(struct brcmf_btcoex_info *btci)
{
	struct brcmf_if *ifp;

	lockdep_assert_held(&btci->lock);

	if (!btci->vif || !btci->vif->ifp)
		return;
	ifp = btci->vif->ifp;

	if (!btcmf_btcoex_save_part1(btci)) {
		/* set new regs values */
		brcmf_btcoex_params_write(ifp, 66, BRCMF_BT_DHCP_REG66);
		brcmf_btcoex_params_write(ifp, 41, BRCMF_BT_DHCP_REG41);
		brcmf_btcoex_params_write(ifp, 68, BRCMF_BT_DHCP_REG68);
	}
	btci->dhcp_done = false;
	btci->bt_state = BRCMF_BT_DHCP_START;
	schedule_work(&btci->work);
	brcmf_dbg(TRACE, "enable BT DHCP Timer\n");
}

static void brcmf_btcoex_dhcp_end(struct brcmf_btcoex_info *btci)
{
	lockdep_assert_held(&btci->lock);

	/* Stop any bt timer and restore defaults because DHCP is done */
	btci->dhcp_done = true;
	brcmf_btcoex_reset_idle_locked(btci, true);
}

/*
 * brcmf_btcoex_set_mode - set BT coex mode
 * @mode: Wifi-Bluetooth coexistence mode
 *
 * return: 0 on success
 */
int brcmf_btcoex_set_mode(struct brcmf_cfg80211_vif *vif,
			  enum brcmf_btcoex_mode mode, u16 duration)
{
	struct brcmf_cfg80211_info *cfg = wiphy_to_cfg(vif->wdev.wiphy);
	struct brcmf_btcoex_info *btci = cfg->btcoex;
	struct brcmf_if *ifp;
	int err = 0;

	if (!btci || !cfg->pub)
		return -ENODEV;

	mutex_lock(&btci->lock);
	if (btci->stopping) {
		err = -ENODEV;
		goto out;
	}

	ifp = brcmf_get_ifp(cfg->pub, 0);
	if (!ifp) {
		err = -ENODEV;
		goto out;
	}

	switch (mode) {
	case BRCMF_BTCOEX_DISABLED:
		brcmf_dbg(INFO, "DHCP session starts\n");
		if (!vif->ifp) {
			err = -ENODEV;
			goto out;
		}
		if (btci->bt_state != BRCMF_BT_DHCP_IDLE) {
			err = -EBUSY;
			goto out;
		}
		/* Start BT timer only for SCO connection */
		if (brcmf_btcoex_is_sco_active(ifp)) {
			btci->timeout = msecs_to_jiffies(duration);
			btci->vif = vif;
			brcmf_btcoex_dhcp_start(btci);
		}
		break;

	case BRCMF_BTCOEX_ENABLED:
		brcmf_dbg(INFO, "DHCP session ends\n");
		if (btci->bt_state != BRCMF_BT_DHCP_IDLE &&
		    vif == btci->vif) {
			brcmf_btcoex_dhcp_end(btci);
		}
		break;
	default:
		brcmf_dbg(INFO, "Unknown mode, ignored\n");
	}

out:
	mutex_unlock(&btci->lock);
	return err;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
struct brcmf_btcoex_test_reg_write {
	u32 addr;
	u32 data;
};

struct brcmf_btcoex_test_ctx {
	struct wiphy *wiphy;
	struct brcmf_pub *pub;
	struct brcmf_cfg80211_info cfg;
	struct brcmf_cfg80211_vif vif;
	struct brcmf_if ifp;
	struct brcmf_btcoex_info btci;
	bool work_disabled;
	bool fail_reads;
	bool check_idle_ordering;
	bool saw_premature_idle;
	bool saw_unlocked_callback;
	unsigned int read_calls;
	unsigned int write_calls;
	unsigned int stopped_calls;
	struct brcmf_btcoex_test_reg_write writes[32];
};

static const struct cfg80211_ops brcmf_btcoex_test_cfg_ops;

static s32 brcmf_btcoex_test_params_read(struct brcmf_if *ifp, u32 addr,
					 u32 *data)
{
	struct kunit *test = kunit_get_current_test();
	struct brcmf_btcoex_test_ctx *ctx = test->priv;

	ctx->read_calls++;
	if (ctx->fail_reads)
		return -EIO;
	*data = 0x1000U + addr;
	return 0;
}

static s32 brcmf_btcoex_test_params_write(struct brcmf_if *ifp, u32 addr,
					  u32 data)
{
	struct kunit *test = kunit_get_current_test();
	struct brcmf_btcoex_test_ctx *ctx = test->priv;

	if (ctx->check_idle_ordering) {
		struct brcmf_btcoex_info *btci = ctx->cfg.btcoex;

		if (btci->bt_state == BRCMF_BT_DHCP_IDLE || !btci->vif)
			ctx->saw_premature_idle = true;
		if (!mutex_is_locked(&btci->lock))
			ctx->saw_unlocked_callback = true;
	}
	if (ctx->write_calls < ARRAY_SIZE(ctx->writes)) {
		ctx->writes[ctx->write_calls].addr = addr;
		ctx->writes[ctx->write_calls].data = data;
	}
	ctx->write_calls++;
	return 0;
}

static void brcmf_btcoex_test_notify_stopped(struct brcmf_cfg80211_vif *vif)
{
	struct kunit *test = kunit_get_current_test();
	struct brcmf_btcoex_test_ctx *ctx = test->priv;

	if (ctx->check_idle_ordering) {
		struct brcmf_btcoex_info *btci = ctx->cfg.btcoex;

		if (btci->bt_state == BRCMF_BT_DHCP_IDLE || !btci->vif)
			ctx->saw_premature_idle = true;
		if (!mutex_is_locked(&btci->lock))
			ctx->saw_unlocked_callback = true;
	}
	ctx->stopped_calls++;
}

static void brcmf_btcoex_test_cleanup_wiphy(void *data)
{
	wiphy_free(data);
}

static void brcmf_btcoex_test_cleanup_timer(void *data)
{
	struct brcmf_btcoex_test_ctx *ctx = data;
	struct brcmf_btcoex_info *btci = &ctx->btci;

	timer_shutdown_sync(&btci->timer);
	if (ctx->work_disabled) {
		enable_work(&btci->work);
		ctx->work_disabled = false;
	}
	cancel_work_sync(&btci->work);
	mutex_destroy(&btci->lock);
}

static struct brcmf_btcoex_test_ctx *brcmf_btcoex_test_setup(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	ctx->wiphy = wiphy_new_nm(&brcmf_btcoex_test_cfg_ops,
				  sizeof(*ctx->pub), "btcoex-test");
	KUNIT_ASSERT_NOT_NULL(test, ctx->wiphy);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_btcoex_test_cleanup_wiphy,
						  ctx->wiphy),
			0);

	ctx->pub = wiphy_priv(ctx->wiphy);
	ctx->pub->wiphy = ctx->wiphy;
	ctx->pub->config = &ctx->cfg;
	ctx->pub->if2bss[0] = 0;
	ctx->pub->iflist[0] = &ctx->ifp;
	ctx->ifp.drvr = ctx->pub;
	ctx->ifp.vif = &ctx->vif;
	ctx->cfg.wiphy = ctx->wiphy;
	ctx->cfg.pub = ctx->pub;
	ctx->cfg.btcoex = &ctx->btci;
	ctx->vif.ifp = &ctx->ifp;
	ctx->vif.wdev.wiphy = ctx->wiphy;

	mutex_init(&ctx->btci.lock);
	ctx->btci.stopping = false;
	ctx->btci.cfg = &ctx->cfg;
	ctx->btci.bt_state = BRCMF_BT_DHCP_IDLE;
	timer_setup(&ctx->btci.timer, brcmf_btcoex_timerfunc, 0);
	INIT_WORK(&ctx->btci.work, brcmf_btcoex_handler);
	disable_work(&ctx->btci.work);
	ctx->work_disabled = true;

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_btcoex_test_cleanup_timer,
						  ctx),
			0);

	test->priv = ctx;
	kunit_activate_static_stub(test, brcmf_btcoex_params_read,
				   brcmf_btcoex_test_params_read);
	kunit_activate_static_stub(test, brcmf_btcoex_params_write,
				   brcmf_btcoex_test_params_write);
	kunit_activate_static_stub(test, brcmf_btcoex_notify_stopped,
				   brcmf_btcoex_test_notify_stopped);
	return ctx;
}

static void brcmf_btcoex_short_timeout_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;
	const unsigned long short_jiffies = max_t(unsigned long, 1,
						  BRCMF_BTCOEX_OPPR_WIN_TIME / 4);
	unsigned long before, after;

	btci->vif = &ctx->vif;
	btci->bt_state = BRCMF_BT_DHCP_START;
	btci->timeout = short_jiffies;
	btci->timer.expires = 0x1234UL;
	btci->dhcp_done = false;

	before = jiffies;
	brcmf_btcoex_handler(&btci->work);
	after = jiffies;

	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_OPPR_WIN);
	KUNIT_EXPECT_TRUE(test, btci->timer_on);
	KUNIT_EXPECT_TRUE(test, time_after_eq(btci->timer.expires,
					      before + short_jiffies));
	KUNIT_EXPECT_TRUE(test, time_before_eq(btci->timer.expires,
					       after + short_jiffies + 1));
	KUNIT_EXPECT_EQ(test, (unsigned long)btci->timeout, 0UL);

	/* Expiring the single short window must end directly in IDLE. */
	brcmf_btcoex_handler(&btci->work);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, ctx->stopped_calls, 1U);
}

static void brcmf_btcoex_dhcp_end_race_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;

	mutex_lock(&btci->lock);
	btci->vif = &ctx->vif;
	btci->timeout = BRCMF_BTCOEX_OPPR_WIN_TIME * 2;
	brcmf_btcoex_dhcp_start(btci);

	/* DHCP ends before the queued worker has run (timer_on is still false). */
	brcmf_btcoex_dhcp_end(btci);
	mutex_unlock(&btci->lock);

	brcmf_btcoex_handler(&btci->work);

	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, ctx->stopped_calls, 1U);
}

static void brcmf_btcoex_read_error_no_corrupt_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;

	ctx->fail_reads = true;
	btci->vif = &ctx->vif;

	btcmf_btcoex_save_part1(btci);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	brcmf_btcoex_restore_part1(btci);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);

	brcmf_btcoex_boost_wifi(btci, true);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);

	brcmf_btcoex_boost_wifi(btci, false);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);
}

static void brcmf_btcoex_boost_idempotent_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;

	brcmf_btcoex_boost_wifi(btci, true);
	KUNIT_EXPECT_TRUE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 5U);

	/* A second boost must not restore saved registers or clear state. */
	brcmf_btcoex_boost_wifi(btci, true);
	KUNIT_EXPECT_TRUE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 5U);

	brcmf_btcoex_boost_wifi(btci, false);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 10U);
}

static void brcmf_btcoex_timeout_width_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;
	const unsigned long large_jiffies = (unsigned long)U16_MAX + 1234UL;

	btci->timeout = large_jiffies;
	KUNIT_EXPECT_EQ(test, (unsigned long)btci->timeout, large_jiffies);
}

static void brcmf_btcoex_detach_after_vif_free_no_uaf_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_cfg80211_vif *dyn_vif;
	struct brcmf_if *dyn_ifp;
	struct brcmf_btcoex_info *btci;
	unsigned int writes_after_stop;

	/* Use real kmalloc allocations so KASAN / SLUB_DEBUG trap any UAF. */
	dyn_vif = kzalloc_obj(*dyn_vif);
	KUNIT_ASSERT_NOT_NULL(test, dyn_vif);
	dyn_ifp = kzalloc_obj(*dyn_ifp);
	KUNIT_ASSERT_NOT_NULL(test, dyn_ifp);

	dyn_ifp->drvr = ctx->pub;
	dyn_ifp->vif = dyn_vif;
	dyn_vif->ifp = dyn_ifp;
	dyn_vif->wdev.wiphy = ctx->wiphy;
	ctx->pub->iflist[0] = dyn_ifp;

	/* Attach a real heap-allocated btcoex instance for detach testing. */
	ctx->cfg.btcoex = NULL;
	KUNIT_ASSERT_EQ(test, brcmf_btcoex_attach(&ctx->cfg), 0);
	btci = ctx->cfg.btcoex;
	disable_work(&btci->work);

	KUNIT_ASSERT_EQ(test,
			brcmf_btcoex_set_mode(dyn_vif, BRCMF_BTCOEX_DISABLED,
					      5000),
			0);
	brcmf_btcoex_handler(&btci->work);
	brcmf_btcoex_handler(&btci->work);
	KUNIT_ASSERT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT);
	KUNIT_ASSERT_TRUE(test, btci->saved_regs_part1);
	KUNIT_ASSERT_TRUE(test, btci->saved_regs_part2);
	KUNIT_ASSERT_PTR_EQ(test, btci->vif, dyn_vif);

	/* Re-enable work before stop so cancel_work_sync exercises real drain. */
	enable_work(&btci->work);
	brcmf_btcoex_stop(&ctx->cfg);

	KUNIT_EXPECT_TRUE(test, btci->stopping);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_NULL(test, btci->vif);
	writes_after_stop = ctx->write_calls;

	/* set_mode() during detach must refuse re-arming. */
	KUNIT_EXPECT_EQ(test,
			brcmf_btcoex_set_mode(dyn_vif, BRCMF_BTCOEX_DISABLED,
					      5000),
			-ENODEV);
	KUNIT_EXPECT_NULL(test, btci->vif);

	/* Free vif and ifp before brcmf_btcoex_detach() as brcmf_detach() does. */
	ctx->pub->iflist[0] = NULL;
	kfree(dyn_vif);
	kfree(dyn_ifp);

	brcmf_btcoex_detach(&ctx->cfg);
	KUNIT_EXPECT_NULL(test, ctx->cfg.btcoex);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, writes_after_stop);
}

static void brcmf_btcoex_vif_removed_no_uaf_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;
	struct brcmf_cfg80211_vif *sec_vif;
	struct brcmf_if *sec_ifp;
	unsigned int writes_after_remove;

	sec_vif = kzalloc_obj(*sec_vif);
	KUNIT_ASSERT_NOT_NULL(test, sec_vif);
	sec_ifp = kzalloc_obj(*sec_ifp);
	KUNIT_ASSERT_NOT_NULL(test, sec_ifp);

	sec_ifp->drvr = ctx->pub;
	sec_ifp->ifidx = 1;
	sec_ifp->bsscfgidx = 1;
	sec_ifp->vif = sec_vif;
	sec_vif->ifp = sec_ifp;
	sec_vif->wdev.wiphy = ctx->wiphy;
	ctx->pub->iflist[1] = sec_ifp;

	KUNIT_ASSERT_EQ(test,
			brcmf_btcoex_set_mode(sec_vif, BRCMF_BTCOEX_DISABLED,
					      5000),
			0);
	brcmf_btcoex_handler(&btci->work);
	brcmf_btcoex_handler(&btci->work);
	KUNIT_ASSERT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT);
	KUNIT_ASSERT_PTR_EQ(test, btci->vif, sec_vif);

	/* Removing an unrelated vif must leave the active session intact. */
	brcmf_btcoex_vif_removed(&ctx->cfg, &ctx->vif);
	KUNIT_EXPECT_PTR_EQ(test, btci->vif, sec_vif);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT);

	/* Removing the active secondary vif must restore regs and clear vif. */
	brcmf_btcoex_vif_removed(&ctx->cfg, sec_vif);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->stopped_calls, 1U);
	writes_after_remove = ctx->write_calls;

	/* Free secondary vif/ifp, then run a late handler; must not UAF. */
	ctx->pub->iflist[1] = NULL;
	kfree(sec_vif);
	kfree(sec_ifp);

	brcmf_btcoex_handler(&btci->work);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, ctx->stopped_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, writes_after_remove);

	/* Subsequent session on primary vif must still work cleanly. */
	KUNIT_EXPECT_EQ(test,
			brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_DISABLED,
					      5000),
			0);
	KUNIT_EXPECT_PTR_EQ(test, btci->vif, &ctx->vif);
	KUNIT_EXPECT_EQ(test,
			brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_ENABLED,
					      0),
			0);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
}

static void brcmf_btcoex_stop_bus_down_skips_fw_writes_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;
	struct brcmf_bus bus = { .state = BRCMF_BUS_DOWN };

	btci->vif = &ctx->vif;
	btci->bt_state = BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT;
	btci->saved_regs_part1 = true;
	btci->saved_regs_part2 = true;
	ctx->pub->bus_if = &bus;

	brcmf_btcoex_stop(&ctx->cfg);

	KUNIT_EXPECT_TRUE(test, btci->stopping);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_EQ(test, ctx->write_calls, 0U);
	ctx->pub->bus_if = NULL;
}

static void brcmf_btcoex_handler_holds_state_until_restore_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;

	KUNIT_ASSERT_EQ(test,
			brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_DISABLED,
					      5000),
			0);
	brcmf_btcoex_handler(&btci->work);
	brcmf_btcoex_handler(&btci->work);
	KUNIT_ASSERT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_FLAG_FORCE_TIMEOUT);

	ctx->check_idle_ordering = true;
	brcmf_btcoex_handler(&btci->work);
	ctx->check_idle_ordering = false;

	KUNIT_EXPECT_FALSE(test, ctx->saw_premature_idle);
	KUNIT_EXPECT_FALSE(test, ctx->saw_unlocked_callback);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
}

struct brcmf_btcoex_stress_work {
	struct work_struct work;
	struct kunit *test;
	struct brcmf_btcoex_test_ctx *ctx;
	struct completion done;
	int iterations;
};

static void brcmf_btcoex_stress_worker(struct work_struct *w)
{
	struct brcmf_btcoex_stress_work *sw =
		container_of(w, struct brcmf_btcoex_stress_work, work);
	struct kunit *saved = current->kunit_test;
	struct brcmf_btcoex_test_ctx *ctx = sw->ctx;
	struct brcmf_btcoex_info *btci = &ctx->btci;
	int i;

	current->kunit_test = sw->test;
	for (i = 0; i < sw->iterations; i++) {
		brcmf_btcoex_handler(&btci->work);
		brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_ENABLED, 0);
	}
	current->kunit_test = saved;
	complete(&sw->done);
}

static void brcmf_btcoex_concurrent_set_mode_handler_test(struct kunit *test)
{
	struct brcmf_btcoex_test_ctx *ctx = brcmf_btcoex_test_setup(test);
	struct brcmf_btcoex_info *btci = &ctx->btci;
	struct brcmf_btcoex_stress_work sw;
	struct brcmf_bus bus = { .state = BRCMF_BUS_DOWN };
	int i;

	/* Part 1: race set_mode(DISABLED/ENABLED) against handler under lock. */
	INIT_WORK_ONSTACK(&sw.work, brcmf_btcoex_stress_worker);
	sw.test = test;
	sw.ctx = ctx;
	init_completion(&sw.done);
	sw.iterations = 200;

	schedule_work(&sw.work);
	for (i = 0; i < 200; i++) {
		brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_DISABLED, 100);
		brcmf_btcoex_handler(&btci->work);
		brcmf_btcoex_set_mode(&ctx->vif, BRCMF_BTCOEX_ENABLED, 0);
	}
	wait_for_completion(&sw.done);
	flush_work(&sw.work);
	destroy_work_on_stack(&sw.work);

	brcmf_btcoex_vif_removed(&ctx->cfg, &ctx->vif);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part1);
	KUNIT_EXPECT_FALSE(test, btci->saved_regs_part2);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);

	/*
	 * Part 2: exercise real timerfunc -> system_wq scheduling racing with
	 * brcmf_btcoex_stop() under DEBUG_OBJECTS_WORK and PROVE_LOCKING.
	 */
	ctx->pub->bus_if = &bus;
	enable_work(&btci->work);
	ctx->work_disabled = false;
	mutex_lock(&btci->lock);
	btci->vif = &ctx->vif;
	btci->bt_state = BRCMF_BT_DHCP_START;
	btci->timeout = 1;
	mutex_unlock(&btci->lock);

	brcmf_btcoex_timerfunc(&btci->timer);
	brcmf_btcoex_stop(&ctx->cfg);

	KUNIT_EXPECT_TRUE(test, btci->stopping);
	KUNIT_EXPECT_EQ(test, btci->bt_state, BRCMF_BT_DHCP_IDLE);
	KUNIT_EXPECT_NULL(test, btci->vif);
	KUNIT_EXPECT_FALSE(test, btci->timer_on);
	ctx->pub->bus_if = NULL;
}

static struct kunit_case brcmf_btcoex_test_cases[] = {
	KUNIT_CASE(brcmf_btcoex_short_timeout_test),
	KUNIT_CASE(brcmf_btcoex_dhcp_end_race_test),
	KUNIT_CASE(brcmf_btcoex_read_error_no_corrupt_test),
	KUNIT_CASE(brcmf_btcoex_boost_idempotent_test),
	KUNIT_CASE(brcmf_btcoex_timeout_width_test),
	KUNIT_CASE(brcmf_btcoex_detach_after_vif_free_no_uaf_test),
	KUNIT_CASE(brcmf_btcoex_vif_removed_no_uaf_test),
	KUNIT_CASE(brcmf_btcoex_stop_bus_down_skips_fw_writes_test),
	KUNIT_CASE(brcmf_btcoex_handler_holds_state_until_restore_test),
	KUNIT_CASE(brcmf_btcoex_concurrent_set_mode_handler_test),
	{}
};

static struct kunit_suite brcmf_btcoex_test_suite = {
	.name = "brcmfmac-btcoex",
	.test_cases = brcmf_btcoex_test_cases,
};

kunit_test_suite(brcmf_btcoex_test_suite);
#endif
