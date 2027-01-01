// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irq_sim.h>
#include <linux/irqdomain.h>
#include <linux/kthread.h>
#include <linux/msi.h>
#include <linux/pci.h>
#include <linux/sched/task.h>
#include <linux/unaligned.h>

#include <net/sch_generic.h>

#include "mt7932.h"

struct mt_link_loss_test {
	struct mt7932 m;
	u8 *packet;
	struct mt7932_event event;
	unsigned int ended, recovered;
};

static void mt_link_loss_test_release(struct device *dev)
{
	/* The enclosing synthetic PCI device is owned by KUnit. */
}

static void mt_link_loss_test_disconnect_work(struct work_struct *work)
{
	struct mt_link_loss_test *ctx = container_of(work, struct mt_link_loss_test,
						     m.disconnect_work);

	ctx->ended++;
}

static void mt_link_loss_test_recover_work(struct work_struct *work)
{
	struct mt_link_loss_test *ctx = container_of(work, struct mt_link_loss_test,
						     m.recover_work);

	ctx->recovered++;
}

static void mt_link_loss_test_nop_work(struct work_struct *work)
{
}

static void mt_link_loss_test_cleanup(void *data)
{
	struct mt7932 *m = data;

	cancel_work_sync(&m->scan_finish_work);
	cancel_work_sync(&m->cal_work);
	cancel_work_sync(&m->recover_work);
	cancel_work_sync(&m->disconnect_work);
	if (m->wiphy) {
		wiphy_free(m->wiphy);
		m->wiphy = NULL;
	}
	free_netdev(m->netdev);
	put_device(&m->pdev->dev);
}

static int mt_link_loss_test_init(struct kunit *test)
{
	static const struct cfg80211_ops wiphy_ops = {};
	struct mt_link_loss_test *ctx;
	struct mt7932 *m;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->packet = kunit_kzalloc(test, 36 + MT7932_BEACON_TIMEOUT_LENGTH, GFP_KERNEL);
	if (!ctx->packet)
		return -ENOMEM;
	m = &ctx->m;
	m->pdev = kunit_kzalloc(test, sizeof(*m->pdev), GFP_KERNEL);
	if (!m->pdev)
		return -ENOMEM;
	device_initialize(&m->pdev->dev);
	m->pdev->dev.release = mt_link_loss_test_release;
	ret = dev_set_name(&m->pdev->dev, "mt7932-link-loss-test");
	if (ret) {
		put_device(&m->pdev->dev);
		return ret;
	}
	INIT_WORK(&m->disconnect_work, mt_link_loss_test_disconnect_work);
	INIT_WORK(&m->recover_work, mt_link_loss_test_recover_work);
	INIT_WORK(&m->cal_work, mt_link_loss_test_nop_work);
	INIT_WORK(&m->scan_finish_work, mt_link_loss_test_nop_work);
	mutex_init(&m->command_mutex);
	init_completion(&m->scan_done);
	m->wiphy = wiphy_new(&wiphy_ops, sizeof(m));
	if (!m->wiphy) {
		put_device(&m->pdev->dev);
		return -ENOMEM;
	}
	*(struct mt7932 **)wiphy_priv(m->wiphy) = m;
	m->netdev = alloc_etherdev(sizeof(m));
	if (!m->netdev) {
		wiphy_free(m->wiphy);
		m->wiphy = NULL;
		put_device(&m->pdev->dev);
		return -ENOMEM;
	}
	ret = kunit_add_action_or_reset(test, mt_link_loss_test_cleanup, m);
	if (ret)
		return ret;
	*(struct mt7932 **)netdev_priv(m->netdev) = m;
	spin_lock_init(&m->response_lock);
	spin_lock_init(&m->data_lock);
	init_completion(&m->disconnect_done);
	m->interface_registered = true;
	m->connected = true;
	m->peer_valid = true;
	/* Published as probe publishes it, for the handler's acquire. */
	smp_store_release(&m->data_ready, true);
	netif_carrier_on(m->netdev);
	netif_start_queue(m->netdev);
	ctx->event.eid = MT7932_EID_BEACON_TIMEOUT;
	ctx->event.packet = ctx->packet;
	ctx->event.length = 36 + MT7932_BEACON_TIMEOUT_LENGTH;
	test->priv = ctx;
	return 0;
}

/* One beacon timeout for BSS @bss with @reason; returns whether it ended the link. */
static bool mt_link_loss_test_event(struct mt_link_loss_test *ctx, u8 bss, u8 reason)
{
	struct mt7932 *m = &ctx->m;
	unsigned int ended = ctx->ended;
	unsigned long flags;

	ctx->packet[36] = bss;
	ctx->packet[37] = reason;
	put_unaligned_le16(WLAN_REASON_DEAUTH_LEAVING, ctx->packet + 38);
	spin_lock_irqsave(&m->response_lock, flags);
	mt_beacon_timeout_event(m, &ctx->event);
	spin_unlock_irqrestore(&m->response_lock, flags);
	flush_work(&m->disconnect_work);
	return ctx->ended != ended;
}

static void mt_link_loss_test_heard(struct mt7932 *m, unsigned long ago)
{
	m->station_rx_packets = 1;
	m->station_rx_time = jiffies - ago;
}

static void mt_beacon_loss_span_test(struct kunit *test)
{
	/* Seven beacon intervals: 100 TU is 102.4 ms. */
	KUNIT_EXPECT_EQ(test, mt7932_beacon_loss_ms(100), 717U);
	KUNIT_EXPECT_EQ(test, mt7932_beacon_loss_ms(1), 8U);
	KUNIT_EXPECT_EQ(test, mt7932_beacon_loss_ms(1000), 7168U);
	/* An unknown interval gives no span: no frame keeps the link. */
	KUNIT_EXPECT_EQ(test, mt7932_beacon_loss_ms(0), 0U);
}

static void mt_beacon_timeout_ends_connection_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;

	/* Nothing received since the association: the link is gone. */
	KUNIT_EXPECT_TRUE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_FALSE(test, m->connected);
	KUNIT_EXPECT_TRUE(test, m->disconnecting);
	/* The worker asks the firmware to leave, then reports as from the AP. */
	KUNIT_EXPECT_FALSE(test, m->disconnect_seen);
	KUNIT_EXPECT_FALSE(test, m->disconnect_event_received);
	KUNIT_EXPECT_FALSE(test, m->disconnect_local);
	KUNIT_EXPECT_EQ(test, m->disconnect_reason, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY);
	KUNIT_EXPECT_FALSE(test, netif_carrier_ok(m->netdev));
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	/* One end per connection: a second report while it ends changes nothing. */
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_EQ(test, ctx->ended, 1U);
}

static void mt_beacon_timeout_recent_rx_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;

	/* A frame from the AP within the beacon-loss span keeps the link, whatever
	 * cause the firmware gives...
	 */
	m->station_beacon_tu = 100;
	mt_link_loss_test_heard(m, 0);
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 0x0e));
	KUNIT_EXPECT_TRUE(test, m->connected);
	KUNIT_EXPECT_TRUE(test, netif_carrier_ok(m->netdev));
	/* ...but not without a known beacon interval. */
	m->station_beacon_tu = 0;
	KUNIT_EXPECT_TRUE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_FALSE(test, m->connected);
}

static void mt_beacon_timeout_stale_rx_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;

	/* The last frame came before the span: the link is gone. */
	ctx->m.station_beacon_tu = 100;
	mt_link_loss_test_heard(&ctx->m, msecs_to_jiffies(mt7932_beacon_loss_ms(100)) + 1);
	KUNIT_EXPECT_TRUE(test, mt_link_loss_test_event(ctx, 0, 0));
	KUNIT_EXPECT_FALSE(test, ctx->m.connected);
}

static void mt_beacon_timeout_ignored_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;

	/* Another BSS's AP (AWDL's is 1). */
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 1, 3));
	KUNIT_EXPECT_TRUE(test, m->connected);
	/* A short event. */
	ctx->event.length--;
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_TRUE(test, m->connected);
	ctx->event.length++;
	/* A connection that is already ending, or none. */
	m->disconnecting = true;
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	m->disconnecting = false;
	m->stopping = true;
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	m->stopping = false;
	m->connected = false;
	KUNIT_EXPECT_FALSE(test, mt_link_loss_test_event(ctx, 0, 3));
	KUNIT_EXPECT_FALSE(test, m->disconnecting);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0U);
}

static unsigned int mt_link_loss_test_recover(struct mt_link_loss_test *ctx)
{
	mt_request_recovery(&ctx->m, "test");
	flush_work(&ctx->m.recover_work);
	return ctx->recovered;
}

static void mt_recovery_request_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	int restarts = mt_restart_count();

	/* Probe's own failure path settles a radio that never finished it. */
	KUNIT_EXPECT_EQ(test, mt_link_loss_test_recover(ctx), 0U);
	m->ready = true;
	m->stopping = true;
	KUNIT_EXPECT_EQ(test, mt_link_loss_test_recover(ctx), 0U);
	m->stopping = false;
	KUNIT_EXPECT_EQ(test, mt_restart_count(), restarts);
	KUNIT_EXPECT_FALSE(test, mt_restart_done(m));
	/* One reset per binding, however many latches ask for it, and counted once. */
	KUNIT_EXPECT_EQ(test, mt_link_loss_test_recover(ctx), 1U);
	KUNIT_EXPECT_EQ(test, mt_link_loss_test_recover(ctx), 1U);
	KUNIT_EXPECT_EQ(test, mt_restart_count(), restarts + 1);
	/* The binding the restart brings up says it is back, once. */
	KUNIT_EXPECT_TRUE(test, mt_restart_done(m));
	KUNIT_EXPECT_FALSE(test, mt_restart_done(m));
}

struct mt_retire_irq_sim {
	struct mt7932 *m;
	struct irq_domain *sim_domain;
	struct irq_domain *msi_parent;
	struct fwnode_handle *fwnode;
	void *devres_group;
	int virq_legacy;
	int virq_msix;
	int requested_irq;
	bool msi_allocated;
	bool dev_added;
	bool inject_cal;
	struct completion irq_entered;
	struct completion irq_proceed;
	struct completion irq_exited;
	struct completion helper_done;
	struct task_struct *helper;
	bool helper_started;
	atomic_t retire_done;
	atomic_t returned_early;
};

static int mt_retire_test_request_ok(struct mt7932 *m, u8 cid, bool runtime,
				     bool set, bool wait, const void *payload,
				     size_t length)
{
	return 0;
}

static const struct irq_domain_ops mt_retire_msi_parent_domain_ops = {};

static int mt_retire_msi_alloc_irqs(struct irq_domain *domain,
				    struct device *dev, int nvec)
{
	struct msi_desc *desc;
	int virq = (int)(uintptr_t)domain->parent->host_data;

	msi_for_each_desc(desc, dev, MSI_DESC_NOTASSOCIATED)
		desc->irq = virq;
	return 0;
}

static void mt_retire_msi_free_irqs(struct irq_domain *domain,
				    struct device *dev)
{
	struct msi_desc *desc;

	msi_for_each_desc(desc, dev, MSI_DESC_ASSOCIATED)
		desc->irq = 0;
}

static bool mt_retire_init_dev_msi_info(struct device *dev,
					struct irq_domain *domain,
					struct irq_domain *real_parent,
					struct msi_domain_info *info)
{
	info->flags |= MSI_FLAG_USE_DEF_DOM_OPS |
		       MSI_FLAG_USE_DEF_CHIP_OPS |
		       MSI_FLAG_ALLOC_SIMPLE_MSI_DESCS |
		       MSI_FLAG_FREE_MSI_DESCS;
	info->ops->domain_alloc_irqs = mt_retire_msi_alloc_irqs;
	info->ops->domain_free_irqs = mt_retire_msi_free_irqs;
	return true;
}

static const struct msi_parent_ops mt_retire_msi_parent_ops = {
	.supported_flags = MSI_GENERIC_FLAGS_MASK,
	.prefix = "MT-KUNIT-",
	.init_dev_msi_info = mt_retire_init_dev_msi_info,
};

static void mt_retire_write_msi_msg(struct msi_desc *desc, struct msi_msg *msg)
{
}

static irqreturn_t mt_retire_sim_irq_thread(int irq, void *data)
{
	struct mt_retire_irq_sim *sim = data;

	complete(&sim->irq_entered);
	wait_for_completion_timeout(&sim->irq_proceed, msecs_to_jiffies(2000));
	if (sim->inject_cal) {
		unsigned long flags;

		spin_lock_irqsave(&sim->m->response_lock, flags);
		sim->m->cal_request_count++;
		spin_unlock_irqrestore(&sim->m->response_lock, flags);
	}
	complete(&sim->irq_exited);
	return IRQ_HANDLED;
}

static int mt_retire_sim_release_thread(void *data)
{
	struct mt_retire_irq_sim *sim = data;

	msleep(40);
	if (atomic_read(&sim->retire_done))
		atomic_set(&sim->returned_early, 1);
	complete(&sim->irq_proceed);
	complete(&sim->helper_done);
	return 0;
}

static void mt_retire_irq_sim_cleanup(void *data)
{
	struct mt_retire_irq_sim *sim = data;
	struct pci_dev *pdev = sim->m->pdev;

	complete_all(&sim->irq_proceed);
	if (sim->helper_started) {
		wait_for_completion_timeout(&sim->helper_done,
					    msecs_to_jiffies(5000));
		kthread_stop_put(sim->helper);
		sim->helper = NULL;
		sim->helper_started = false;
	}
	if (sim->requested_irq > 0) {
		free_irq(sim->requested_irq, sim);
		sim->requested_irq = 0;
	}
	pdev->msix_enabled = 0;
	pdev->msi_enabled = 0;
	pdev->irq = 0;
	if (sim->msi_allocated) {
		platform_device_msi_free_irqs_all(&pdev->dev);
		sim->msi_allocated = false;
	}
	if (sim->devres_group) {
		devres_release_group(&pdev->dev, sim->devres_group);
		sim->devres_group = NULL;
	}
	pdev->dev.msi.domain = NULL;
	if (sim->dev_added) {
		device_del(&pdev->dev);
		sim->dev_added = false;
	}
	if (sim->msi_parent) {
		irq_domain_remove(sim->msi_parent);
		sim->msi_parent = NULL;
	}
	if (sim->fwnode) {
		irq_domain_free_fwnode(sim->fwnode);
		sim->fwnode = NULL;
	}
	if (sim->virq_msix > 0) {
		irq_dispose_mapping(sim->virq_msix);
		sim->virq_msix = 0;
	}
	if (sim->virq_legacy > 0) {
		irq_dispose_mapping(sim->virq_legacy);
		sim->virq_legacy = 0;
	}
	if (sim->sim_domain) {
		irq_domain_remove_sim(sim->sim_domain);
		sim->sim_domain = NULL;
	}
}

static struct mt_retire_irq_sim *mt_retire_irq_sim_setup(struct kunit *test,
							 struct mt7932 *m,
							 bool msix,
							 bool inject_cal)
{
	struct mt_retire_irq_sim *sim;
	struct irq_domain_info dinfo = {};
	int active_irq, ret;

	sim = kunit_kzalloc(test, sizeof(*sim), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sim);
	sim->m = m;
	sim->inject_cal = inject_cal;
	init_completion(&sim->irq_entered);
	init_completion(&sim->irq_proceed);
	init_completion(&sim->irq_exited);
	init_completion(&sim->helper_done);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test,
						  mt_retire_irq_sim_cleanup,
						  sim));

	sim->sim_domain = irq_domain_create_sim(NULL, 2);
	KUNIT_ASSERT_FALSE(test, IS_ERR(sim->sim_domain));
	sim->virq_legacy = irq_create_mapping(sim->sim_domain, 0);
	sim->virq_msix = irq_create_mapping(sim->sim_domain, 1);
	KUNIT_ASSERT_GT(test, sim->virq_legacy, 0);
	KUNIT_ASSERT_GT(test, sim->virq_msix, 0);
	KUNIT_ASSERT_NE(test, sim->virq_legacy, sim->virq_msix);

	m->pdev->irq = sim->virq_legacy;
	if (msix) {
		sim->fwnode = irq_domain_alloc_named_fwnode("mt7932-kunit-msi");
		KUNIT_ASSERT_NOT_NULL(test, sim->fwnode);
		dinfo.fwnode = sim->fwnode;
		dinfo.ops = &mt_retire_msi_parent_domain_ops;
		dinfo.host_data = (void *)(uintptr_t)sim->virq_msix;
		sim->msi_parent =
			msi_create_parent_irq_domain(&dinfo,
						     &mt_retire_msi_parent_ops);
		KUNIT_ASSERT_NOT_NULL(test, sim->msi_parent);

		ret = device_add(&m->pdev->dev);
		KUNIT_ASSERT_EQ(test, ret, 0);
		sim->dev_added = true;

		sim->devres_group = devres_open_group(&m->pdev->dev, NULL,
						      GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, sim->devres_group);
		m->pdev->dev.msi.domain = sim->msi_parent;
		ret = platform_device_msi_init_and_alloc_irqs(&m->pdev->dev, 1,
							      mt_retire_write_msi_msg);
		KUNIT_ASSERT_EQ(test, ret, 0);
		sim->msi_allocated = true;
		m->pdev->msix_enabled = 1;
		KUNIT_ASSERT_EQ(test, pci_irq_vector(m->pdev, 0),
				sim->virq_msix);
		active_irq = sim->virq_msix;
	} else {
		KUNIT_ASSERT_EQ(test, pci_irq_vector(m->pdev, 0),
				sim->virq_legacy);
		active_irq = sim->virq_legacy;
	}

	ret = request_threaded_irq(active_irq, NULL, mt_retire_sim_irq_thread,
				   IRQF_ONESHOT, "mt7932-retire-kunit", sim);
	KUNIT_ASSERT_EQ(test, ret, 0);
	sim->requested_irq = active_irq;
	return sim;
}

static void mt_retire_run_with_inflight_irq(struct kunit *test,
					    struct mt7932 *m,
					    struct mt_retire_irq_sim *sim)
{
	struct task_struct *helper;

	kunit_activate_static_stub(test, mt_request, mt_retire_test_request_ok);
	m->connected = false;
	m->disconnecting = true;
	m->disconnect_seen = true;
	m->roam_moving = true;
	m->peer_valid = true;
	m->link_failed = false;
	m->cal_request_count = 0;

	KUNIT_ASSERT_EQ(test,
			irq_set_irqchip_state(sim->requested_irq,
					      IRQCHIP_STATE_PENDING, true),
			0);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&sim->irq_entered,
						    msecs_to_jiffies(2000)),
			0UL);

	helper = kthread_create(mt_retire_sim_release_thread, sim,
				"mt7932-retire-rel");
	KUNIT_ASSERT_FALSE(test, IS_ERR(helper));
	get_task_struct(helper);
	sim->helper = helper;
	sim->helper_started = true;
	wake_up_process(helper);

	mt_disconnect_work(&m->disconnect_work);
	atomic_set(&sim->retire_done, 1);

	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&sim->irq_exited,
						    msecs_to_jiffies(2000)),
			0UL);
}

/*
 * Under MSI-X, pdev->irq stays at the legacy INTx vector while the threaded
 * handler runs on pci_irq_vector(pdev, 0). Connection retirement must
 * synchronize with the active MSI-X vector so an in-flight calibration
 * request is observed before releasing peer ownership.
 */
static void mt_retire_syncs_msix_vector_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	struct mt_retire_irq_sim *sim;

	sim = mt_retire_irq_sim_setup(test, m, true, true);
	mt_retire_run_with_inflight_irq(test, m, sim);

	KUNIT_EXPECT_EQ(test, atomic_read(&sim->returned_early), 0);
	KUNIT_EXPECT_TRUE(test, m->link_failed);
	KUNIT_EXPECT_TRUE(test, m->peer_valid);
	KUNIT_EXPECT_FALSE(test, m->disconnecting);
}

/*
 * Positive controls: a clean MSI-X retire joins the IRQ thread and releases
 * peers, and legacy INTx fallback still synchronizes with pdev->irq.
 */
static void mt_retire_msix_clean_and_intx_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	struct mt_retire_irq_sim *sim;

	sim = mt_retire_irq_sim_setup(test, m, true, false);
	mt_retire_run_with_inflight_irq(test, m, sim);
	KUNIT_EXPECT_EQ(test, atomic_read(&sim->returned_early), 0);
	KUNIT_EXPECT_FALSE(test, m->link_failed);
	KUNIT_EXPECT_FALSE(test, m->peer_valid);
	KUNIT_EXPECT_FALSE(test, m->disconnecting);
	kunit_release_action(test, mt_retire_irq_sim_cleanup, sim);

	sim = mt_retire_irq_sim_setup(test, m, false, true);
	mt_retire_run_with_inflight_irq(test, m, sim);
	KUNIT_EXPECT_EQ(test, atomic_read(&sim->returned_early), 0);
	KUNIT_EXPECT_TRUE(test, m->link_failed);
	KUNIT_EXPECT_TRUE(test, m->peer_valid);
	KUNIT_EXPECT_FALSE(test, m->disconnecting);
}

/* Synthetic MMIO and one real netdev queue. Reuse the link-loss fixture. */
static void mt_credit_setup(struct kunit *test, struct mt7932 *m)
{
	struct mt7932_ring *q = &m->tx[0];

	m->bar = (__force void __iomem *)kunit_kzalloc(test, 64, GFP_KERNEL);
	q->count = 4;
	q->desc = kunit_kcalloc(test, q->count, sizeof(*q->desc), GFP_KERNEL);
	m->data_headers = kunit_kzalloc(test, q->count * 64, GFP_KERNEL);
	m->data_payloads = kunit_kzalloc(test, q->count * 4096, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, m->bar);
	KUNIT_ASSERT_NOT_NULL(test, q->desc);
	KUNIT_ASSERT_NOT_NULL(test, m->data_headers);
	KUNIT_ASSERT_NOT_NULL(test, m->data_payloads);
	rcu_assign_pointer(netdev_get_tx_queue(m->netdev, 0)->qdisc, &noop_qdisc);
	m->rf_ready = true;
	m->ready = true;
	m->bss_active = true;
	m->peer_wtbl = 4;
}

static void mt_credit_submit(struct kunit *test, struct mt7932 *m, u16 type, bool more)
{
	struct sk_buff *skb = alloc_skb(74, GFP_KERNEL);
	bool old;
	netdev_tx_t ret;
	u8 *eth;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	eth = skb_put_zero(skb, 74);
	eth[0] = type == ETH_P_IPV6 ? 0x33 : 0x02;
	put_unaligned_be16(type, eth + 12);
	local_bh_disable();
	old = netdev_xmit_more();
	netdev_xmit_set_more(more);
	ret = mt_net_xmit(skb, m->netdev);
	netdev_xmit_set_more(old);
	local_bh_enable();
	if (ret == NETDEV_TX_BUSY)
		kfree_skb(skb);
	KUNIT_ASSERT_EQ(test, ret, NETDEV_TX_OK);
}

static void mt_credit_free(struct mt7932 *m, u16 first, u16 second)
{
	u8 pkt[12] = {};

	put_unaligned_le16(sizeof(pkt), pkt);
	put_unaligned_le16(2, pkt + 2);
	put_unaligned_le16(first, pkt + 8);
	put_unaligned_le16(second, pkt + 10);
	mt_data_complete(m, pkt, sizeof(pkt));
}

/* Only slots zero and one will be published. The previous lap still owns
 * a run of DMA-retired tokens at the far end of the ring.
 */
static void mt_credit_fill(struct mt7932 *m)
{
	struct mt7932_ring *q = &m->tx[0];
	unsigned int i;
	unsigned long flags;

	q->count = ARRAY_SIZE(m->data_live);
	spin_lock_irqsave(&m->data_lock, flags);
	for (i = q->count - MT7932_TX_TOKEN_LIMIT + 1; i < q->count; i++) {
		mt_data_charge_locked(m, i);
		m->data_retired[i] = true;
	}
	spin_unlock_irqrestore(&m->data_lock, flags);
}

static void mt_credit_window_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	struct mt7932_ring *q = &m->tx[0];
	unsigned int i;

	mt_credit_setup(test, m);
	mt_credit_fill(m);
	mt_credit_submit(test, m, ETH_P_IP, true);
	KUNIT_EXPECT_EQ(test, mt_read(m, 8), 1U);
	q->desc[0].control = cpu_to_le32(DONE);
	mt_data_clean(m);
	KUNIT_EXPECT_EQ(test, q->queued, 0);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	m->hif_suspended = true;
	mt_data_clean(m);
	m->hif_suspended = false;
	mt_data_clean(m);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	mt_credit_free(m, 1, 512);
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, MT7932_TX_TOKEN_LIMIT);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	mt_credit_free(m, 0, 0);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(m->netdev));
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, MT7932_TX_TOKEN_LIMIT - 1);
	mt_credit_free(m, 0, 1);
	KUNIT_EXPECT_EQ(test, m->tx_released, 1ULL);
	for (i = q->count - MT7932_TX_TOKEN_LIMIT + 1; i < q->count; i++)
		mt_credit_free(m, i, i);
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, 0U);
}

#if IS_ENABLED(CONFIG_MT7932_AWDL_KUNIT_TEST)
static void mt_credit_mixed_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	struct net_device *other;
	struct sk_buff *skb;
	u8 *eth;

	mt_credit_setup(test, m);
	mt_credit_fill(m);
	other = alloc_etherdev(sizeof(m));
	KUNIT_ASSERT_NOT_NULL(test, other);
	m->awdl.netdev = other;
	*(struct mt7932 **)netdev_priv(other) = m;
	rcu_assign_pointer(netdev_get_tx_queue(other, 0)->qdisc, &noop_qdisc);
	m->awdl.active = true;
	m->awdl.sync_enabled = true;
	m->awdl.slot_open = true;
	m->awdl.bmc_wtbl = 7;
	other->watchdog_timeo = 5 * HZ;
	netif_stop_queue(other);
	WRITE_ONCE(netdev_get_tx_queue(other, 0)->trans_start,
		   jiffies - other->watchdog_timeo - 1);
	m->awdl.slot_open = false;
	mt_credit_submit(test, m, ETH_P_IP, true);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(other));
	m->awdl.slot_open = true;
	mt_data_timeout(other, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 0U);
	skb = alloc_skb(74, GFP_KERNEL);
	if (!skb) {
		KUNIT_FAIL(test, "skb allocation");
		goto out;
	}
	eth = skb_put_zero(skb, 74);
	eth[0] = 0x33;
	put_unaligned_be16(ETH_P_IPV6, eth + 12);
	if (mt_awdl_xmit(skb, other) != NETDEV_TX_BUSY) {
		KUNIT_FAIL(test, "AWDL bypassed shared limit");
		goto out;
	}
	mt_credit_free(m, 0, 0);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(other));
	if (mt_awdl_xmit(skb, other) == NETDEV_TX_BUSY)
		kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, MT7932_TX_TOKEN_LIMIT);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(other));
	m->awdl.slot_open = false;
	mt_credit_free(m, 1, 1);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(m->netdev));
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(other));
out:
	m->awdl.netdev = NULL;
	free_netdev(other);
}
#endif

static void mt_credit_token_first_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	u8 packet[40] = {};
	struct mt7932_event event = { .packet = packet, .length = sizeof(packet) };

	mt_credit_setup(test, m);
	m->bss_absent = true;
	m->bss_quota = 1;
	mt_credit_submit(test, m, ETH_P_PAE, false);
	KUNIT_EXPECT_EQ(test, m->bss_quota, 0);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	mt_credit_free(m, 0, 0);
	KUNIT_EXPECT_TRUE(test, m->data_live[0]);
	KUNIT_EXPECT_FALSE(test, m->data_token[0]);
	m->tx[0].desc[0].control = cpu_to_le32(DONE);
	mt_data_clean(m);
	KUNIT_EXPECT_FALSE(test, m->data_live[0]);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	spin_lock_bh(&m->response_lock);
	mt_bss_presence(m, &event);
	spin_unlock_bh(&m->response_lock);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(m->netdev));
}

static void mt_credit_late_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	u8 pkt[12] = {};

	mt_credit_setup(test, m);
	mt_credit_submit(test, m, ETH_P_IPV6, false);
	m->connected = false;
	m->disconnecting = true;
	netif_stop_queue(m->netdev);
	/* A truncated TX_FREE must not partially settle even a valid ID. */
	put_unaligned_le16(sizeof(pkt), pkt);
	put_unaligned_le16(3, pkt + 2);
	mt_data_complete(m, pkt, sizeof(pkt));
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, 1U);
	mt_credit_free(m, 0, 1);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(m->netdev));
	KUNIT_EXPECT_TRUE(test, m->data_live[0]);
}

static void mt_credit_missing_reset_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;

	mt_credit_setup(test, m);
	/* Lose token zero. Other slots keep returning until wrap. */
	mt_credit_submit(test, m, ETH_P_IP, false);
	m->tx[0].desc[0].control = cpu_to_le32(DONE);
	mt_data_clean(m);
	for (unsigned int i = 1; i < m->tx[0].count; i++) {
		mt_credit_submit(test, m, ETH_P_IP, true);
		m->tx[0].desc[i].control = cpu_to_le32(DONE);
		mt_credit_free(m, i, i);
	}
	KUNIT_ASSERT_TRUE(test, netif_queue_stopped(m->netdev));
	KUNIT_ASSERT_EQ(test, m->tx[0].queued, 0);
	KUNIT_ASSERT_EQ(test, m->tx_tokens_pending, 1U);
	m->netdev->watchdog_timeo = 5 * HZ;
	mt_data_timeout(m->netdev, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 0U);
	m->tx_progress = jiffies - m->netdev->watchdog_timeo - 1;
	m->idle.filtering = true;
	mt_data_timeout(m->netdev, 0);
	m->idle.filtering = false;
	m->hif_suspended = true;
	mt_data_timeout(m->netdev, 0);
	m->hif_suspended = false;
	m->bss_absent = true;
	mt_data_timeout(m->netdev, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 0U);
	m->bss_absent = false;
	mt_data_timeout(m->netdev, 0);
	mt_data_timeout(m->netdev, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 1U);
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, 1U);
	KUNIT_EXPECT_TRUE(test, m->data_token[0]);
	m->stopping = true;
	mt_data_reset(m);
	mt_credit_free(m, 0, 0);
	KUNIT_EXPECT_FALSE(test, m->data_ready);
	KUNIT_EXPECT_FALSE(test, m->data_live[0]);
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, 0U);
	KUNIT_EXPECT_EQ(test, m->tx_released, 3ULL);
	KUNIT_EXPECT_TRUE(test, mt_restart_done(m));
}

/* A long absence with a full window isn't a stall. A real stall still is one. */
static void mt_credit_absence_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	u8 packet[40] = {};
	struct mt7932_event event = { .packet = packet, .length = sizeof(packet) };
	unsigned long timeo = 5 * HZ;

	mt_credit_setup(test, m);
	mt_credit_fill(m);
	mt_credit_submit(test, m, ETH_P_IP, false);
	KUNIT_ASSERT_TRUE(test, netif_queue_stopped(m->netdev));
	m->netdev->watchdog_timeo = timeo;
	/* Full just before an absence that lasted longer than the watchdog's time. */
	m->bss_absent = true;
	m->bss_absent_since = jiffies - timeo - 1;
	m->tx_progress = m->bss_absent_since;
	spin_lock_bh(&m->response_lock);
	mt_bss_presence(m, &event);
	spin_unlock_bh(&m->response_lock);
	mt_data_timeout(m->netdev, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 0U);
	/* No progress for longer than that, and only half a second of absence in it. */
	m->bss_absent = true;
	m->bss_absent_since = jiffies - HZ / 2;
	m->tx_progress = jiffies - timeo - HZ;
	spin_lock_bh(&m->response_lock);
	mt_bss_presence(m, &event);
	spin_unlock_bh(&m->response_lock);
	mt_data_timeout(m->netdev, 0);
	flush_work(&m->recover_work);
	KUNIT_EXPECT_EQ(test, ctx->recovered, 1U);
	KUNIT_EXPECT_TRUE(test, mt_restart_done(m));
}

static void mt_credit_wrap_test(struct kunit *test)
{
	struct mt_link_loss_test *ctx = test->priv;
	struct mt7932 *m = &ctx->m;
	unsigned int i;

	mt_credit_setup(test, m);
	for (i = 0; i < 4096; i++) {
		unsigned int slot = i % m->tx[0].count;

		mt_credit_submit(test, m, ETH_P_IP, false);
		if (i & 1)
			mt_credit_free(m, slot, slot);
		m->tx[0].desc[slot].control = cpu_to_le32(DONE);
		mt_data_clean(m);
		if (!(i & 1))
			mt_credit_free(m, slot, slot);
		KUNIT_ASSERT_FALSE(test, netif_queue_stopped(m->netdev));
		KUNIT_ASSERT_FALSE(test, m->data_live[slot]);
	}
	KUNIT_EXPECT_EQ(test, m->tx_tokens_pending, 0U);
	KUNIT_EXPECT_EQ(test, m->tx_released, 4096ULL);
}

static struct kunit_case mt_link_loss_test_cases[] = {
	KUNIT_CASE(mt_credit_window_test),
#if IS_ENABLED(CONFIG_MT7932_AWDL_KUNIT_TEST)
	KUNIT_CASE(mt_credit_mixed_test),
#endif
	KUNIT_CASE(mt_credit_token_first_test),
	KUNIT_CASE(mt_credit_late_test),
	KUNIT_CASE(mt_credit_missing_reset_test),
	KUNIT_CASE(mt_credit_absence_test),
	KUNIT_CASE(mt_credit_wrap_test),
	KUNIT_CASE(mt_beacon_loss_span_test),
	KUNIT_CASE(mt_beacon_timeout_ends_connection_test),
	KUNIT_CASE(mt_beacon_timeout_recent_rx_test),
	KUNIT_CASE(mt_beacon_timeout_stale_rx_test),
	KUNIT_CASE(mt_beacon_timeout_ignored_test),
	KUNIT_CASE(mt_recovery_request_test),
	KUNIT_CASE(mt_retire_syncs_msix_vector_test),
	KUNIT_CASE(mt_retire_msix_clean_and_intx_test),
	{}
};

static struct kunit_suite mt_link_loss_test_suite = {
	.name = "mt7932-link-loss",
	.init = mt_link_loss_test_init,
	.test_cases = mt_link_loss_test_cases,
};

kunit_test_suite(mt_link_loss_test_suite);
