// SPDX-License-Identifier: GPL-2.0-only
//
// Apple SoCs MCA driver
//
// Copyright (C) The Asahi Linux Contributors
//
// The MCA peripheral is made up of a number of identical units called clusters.
// Each cluster has its separate clock parent, SYNC signal generator, carries
// four SERDES units and has a dedicated I2S port on the SoC's periphery.
//
// The clusters can operate independently, or can be combined together in a
// configurable manner. We mostly treat them as self-contained independent
// units and don't configure any cross-cluster connections except for the I2S
// ports. The I2S ports can be routed to any of the clusters (irrespective
// of their native cluster). We map this onto ASoC's (DPCM) notion of backend
// and frontend DAIs. The 'cluster guts' are frontends which are dynamically
// routed to backend I2S ports.
//
// DAI references in devicetree are resolved to backends. The routing between
// frontends and backends is determined by the machine driver in the DAPM paths
// it supplies.

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/dma/apple-admac.h>
#include <linux/dma-mapping.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/of_dma.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/dmaengine_pcm.h>
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/static_stub.h>
#endif

#define USE_RXB_FOR_CAPTURE

/* Relative to cluster base */
#define REG_STATUS		0x0
#define STATUS_MCLK_EN		BIT(0)
#define REG_MCLK_CONF		0x4
#define MCLK_CONF_DIV		GENMASK(11, 8)

#define REG_SYNCGEN_STATUS	0x100
#define SYNCGEN_STATUS_EN	BIT(0)
#define REG_SYNCGEN_MCLK_SEL	0x104
#define SYNCGEN_MCLK_SEL	GENMASK(3, 0)
#define SYNCGEN_MCLK_FE_CLK(n)	((n) + 1)
#define SYNCGEN_MCLK_BE_CLK(n)	((n) + 7)
#define REG_SYNCGEN_HI_PERIOD	0x108
#define REG_SYNCGEN_LO_PERIOD	0x10c

#define REG_PORT_ENABLES	0x600
#define PORT_ENABLES_CLOCKS	GENMASK(2, 1)
#define PORT_ENABLES_TX_DATA	BIT(3)
#define REG_PORT_CLOCK_SEL	0x604
#define PORT_CLOCK_SEL		GENMASK(11, 8)
#define REG_PORT_DATA_SEL	0x608
#define PORT_DATA_SEL_TXA(cl)	(1 << ((cl)*2))
#define PORT_DATA_SEL_TXB(cl)	(2 << ((cl)*2))

#define REG_INTSTATE		0x700
#define REG_INTMASK		0x704

/* Bases of serdes units (relative to cluster) */
#define CLUSTER_RXA_OFF	0x200
#define CLUSTER_TXA_OFF	0x300
#define CLUSTER_RXB_OFF	0x400
#define CLUSTER_TXB_OFF	0x500

#define CLUSTER_TX_OFF	CLUSTER_TXA_OFF

#ifndef USE_RXB_FOR_CAPTURE
#define CLUSTER_RX_OFF	CLUSTER_RXA_OFF
#else
#define CLUSTER_RX_OFF	CLUSTER_RXB_OFF
#endif

/* Relative to serdes unit base */
#define REG_SERDES_STATUS	0x00
#define SERDES_STATUS_EN	BIT(0)
#define SERDES_STATUS_RST	BIT(1)
#define REG_TX_SERDES_CONF	0x04
#define REG_RX_SERDES_CONF	0x08
#define SERDES_CONF_NCHANS	GENMASK(3, 0)
#define SERDES_CONF_WIDTH_MASK	GENMASK(8, 4)
#define SERDES_CONF_WIDTH_16BIT 0x40
#define SERDES_CONF_WIDTH_20BIT 0x80
#define SERDES_CONF_WIDTH_24BIT 0xc0
#define SERDES_CONF_WIDTH_32BIT 0x100
#define SERDES_CONF_BCLK_POL	0x400
#define SERDES_CONF_LSB_FIRST	0x800
#define SERDES_CONF_UNK1	BIT(12)
#define SERDES_CONF_UNK2	BIT(13)
#define SERDES_CONF_UNK3	BIT(14)
#define SERDES_CONF_NO_DATA_FEEDBACK	BIT(15)
#define SERDES_CONF_SYNC_SEL	GENMASK(18, 16)
#define REG_TX_SERDES_BITSTART	0x08
#define REG_RX_SERDES_BITSTART	0x0c
#define REG_TX_SERDES_SLOTMASK	0x0c
#define REG_RX_SERDES_SLOTMASK	0x10
#define REG_RX_SERDES_PORT	0x04

/* Relative to switch base */
#define REG_DMA_ADAPTER_A(cl)	(0x8000 * (cl))
#define REG_DMA_ADAPTER_B(cl)	(0x8000 * (cl) + 0x4000)
#define DMA_ADAPTER_TX_LSB_PAD	GENMASK(4, 0)
#define DMA_ADAPTER_TX_NCHANS	GENMASK(6, 5)
#define DMA_ADAPTER_RX_MSB_PAD	GENMASK(12, 8)
#define DMA_ADAPTER_RX_NCHANS	GENMASK(14, 13)
#define DMA_ADAPTER_NCHANS	GENMASK(22, 20)

#define SWITCH_STRIDE	0x8000
#define CLUSTER_STRIDE	0x4000

#define MAX_NCLUSTERS	6

#define APPLE_MCA_FMTBITS (SNDRV_PCM_FMTBIT_S16_LE | \
			   SNDRV_PCM_FMTBIT_S24_LE | \
			   SNDRV_PCM_FMTBIT_S32_LE)

/* Largest PCM buffer: 3 MiB. */
#define MCA_BUFFER_BYTES_MAX (512 * 1024 * 6)

struct mca_fe_hw_cfg {
	unsigned int samp_rate;
	unsigned long bclk_ratio;
	unsigned int tdm_mask;
	unsigned int tdm_slots;
	unsigned int tdm_slot_width;
	unsigned int nchannels;
	unsigned int width;
	int portmask;
	bool valid;
};

struct mca_cluster {
	int no;
	__iomem void *base;
	struct mca_data *host;
	struct device *pd_dev;
	struct clk *clk_parent;

	bool clk_provider;

	bool port_clk_started[SNDRV_PCM_STREAM_LAST + 1];
	bool port_data_started;
	int port_clk_driver; /* The cluster driving this cluster's port */
	bool be_rpm_held[SNDRV_PCM_STREAM_LAST + 1];

	bool clocks_in_use[SNDRV_PCM_STREAM_LAST + 1];
	struct device_link *pd_link;

	/* In case of clock consumer FE */
	int syncgen_in_use;

	/* Directions programmed into hardware via hw_params(), protected by port_mutex */
	int fe_hw_params_in_use;

	/*
	 * Idle parking state for a clock-consumer capture FE (e.g. Speaker Sense).
	 * consumer_substream, consumer_portmask, consumer_syncgen_port,
	 * consumer_parked, consumer_rpm_held, consumer_prepared, and
	 * consumer_hw_cfg are protected by mca->port_mutex. consumer_hw_ready and
	 * consumer_triggered are protected by lock (nested inside mca->port_mutex
	 * and ALSA stream lock).
	 */
	spinlock_t lock;
	struct snd_pcm_substream *consumer_substream;
	int consumer_portmask;
	int consumer_syncgen_port;
	bool consumer_parked;
	bool consumer_rpm_held;
	bool consumer_prepared;
	bool consumer_hw_ready;
	bool consumer_triggered;
	struct mca_fe_hw_cfg consumer_hw_cfg;

	unsigned int bclk_ratio;

	/* DAI format state cached from set_fmt and applied in hw_params */
	bool fmt_set;
	u32 serdes_bclk_pol;
	u32 tx_bitstart;
	u32 rx_bitstart;
	/* BCLKs by which data received on this cluster's port arrives late */
	u32 rx_delay;

	/* Masks etc. picked up via the set_tdm_slot method */
	int tdm_slots;
	int tdm_slot_width;
	unsigned int tdm_tx_mask;
	unsigned int tdm_rx_mask;

	/*
	 * Capture: the byte offset in the buffer up to which the CPU's view
	 * has been synced with what the DMA wrote, and when (see
	 * mca_capture_sync()).
	 */
	size_t capture_synced;
	ktime_t capture_synced_at;

	/* Its registers across a sleep that cuts the power: mca_saved_regs, mca_saved_status */
	u32 saved[32];
	u32 saved_status[6];
	u32 saved_dma[2];
	u32 saved_port[3];
	/*
	 * What was saved:
	 * 1: the port words only (a back end)
	 * 2: the whole cluster including status registers (an active front end)
	 * 3: configuration and DMA adapter only (a front end in SETUP, cluster PD off)
	 */
	u8 saved_kind;
};

struct mca_data {
	struct device *dev;

	__iomem void *switch_base;

	struct device *pd_dev;
	struct reset_control *rstc;
	struct device_link *pd_link;

	/* Mutex for cluster clock, syncgen, FE hw_params, and port state */
	struct mutex port_mutex;

	int nclusters;
	struct mca_cluster clusters[] __counted_by(nclusters);
};

static void mca_modify(struct mca_cluster *cl, int regoffset, u32 mask, u32 val)
{
	__iomem void *ptr = cl->base + regoffset;
	u32 newval;

	newval = (val & mask) | (readl_relaxed(ptr) & ~mask);
	writel_relaxed(newval, ptr);
}

/*
 * Get the cluster of FE or BE DAI
 */
static struct mca_cluster *mca_dai_to_cluster(struct snd_soc_dai *dai)
{
	struct mca_data *mca = snd_soc_dai_get_drvdata(dai);
	/*
	 * FE DAIs are         0 ... nclusters - 1
	 * BE DAIs are nclusters ... 2*nclusters - 1
	 */
	int cluster_no = dai->id % mca->nclusters;

	return &mca->clusters[cluster_no];
}

static bool mca_is_gated_consumer(const struct mca_cluster *cl, int stream)
{
	return cl->fmt_set && !cl->clk_provider &&
	       stream == SNDRV_PCM_STREAM_CAPTURE;
}

/*
 * ASoC holds component-level runtime PM on mca->dev for every open PCM stream
 * and active DAPM path, including a parked clock-consumer capture stream such
 * as Speaker Sense. Manage the base audio_p domain (mca->pd_dev) directly so
 * audio_p (and its parent sio / sio_busif domains) can power down in silence
 * while still waking synchronously whenever hardware registers are accessed.
 */
static int mca_base_pd_get(struct mca_data *mca)
{
	struct device *dev = mca->pd_dev ? mca->pd_dev : mca->dev;

	return pm_runtime_resume_and_get(dev);
}

static void mca_base_pd_put(struct mca_data *mca)
{
	struct device *dev = mca->pd_dev ? mca->pd_dev : mca->dev;

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
}

static bool mca_base_pd_suspended(struct mca_data *mca)
{
	if (mca->pd_dev)
		return pm_runtime_status_suspended(mca->pd_dev);

	return pm_runtime_status_suspended(mca->dev);
}

static void mca_fe_early_trigger_cl(struct mca_cluster *cl, bool is_tx, int cmd)
{
	int serdes_unit = is_tx ? CLUSTER_TX_OFF : CLUSTER_RX_OFF;
	int serdes_conf =
		serdes_unit + (is_tx ? REG_TX_SERDES_CONF : REG_RX_SERDES_CONF);

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_fe_early_trigger_cl, cl, is_tx, cmd);
#endif
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		mca_modify(cl, serdes_conf, SERDES_CONF_SYNC_SEL,
			   FIELD_PREP(SERDES_CONF_SYNC_SEL, 0));
		mca_modify(cl, serdes_conf, SERDES_CONF_SYNC_SEL,
			   FIELD_PREP(SERDES_CONF_SYNC_SEL, 7));
		mca_modify(cl, serdes_unit + REG_SERDES_STATUS,
			   SERDES_STATUS_EN | SERDES_STATUS_RST,
			   SERDES_STATUS_RST);
		/*
		 * The SERDES cluster needs a bit of time to reset itself
		 * and settle before we start poking it. This is... slow...
		 */
		udelay(50);
		WARN_ON(readl_relaxed(cl->base + serdes_unit + REG_SERDES_STATUS) &
			SERDES_STATUS_RST);
		mca_modify(cl, serdes_conf, SERDES_CONF_SYNC_SEL,
			   FIELD_PREP(SERDES_CONF_SYNC_SEL, 0));
		mca_modify(cl, serdes_conf, SERDES_CONF_SYNC_SEL,
			   FIELD_PREP(SERDES_CONF_SYNC_SEL, cl->no + 1));
		/*
		 * ADMAC gets started right after this. This delay seems
		 * to be needed for that to be reliable, e.g. ensure the
		 * clock is stable?
		 */
		udelay(100);
		break;
	default:
		break;
	}
}

/* called before PCM trigger */
static void mca_fe_early_trigger(struct snd_pcm_substream *substream, int cmd,
				 struct snd_soc_dai *dai)
{
	mca_fe_early_trigger_cl(mca_dai_to_cluster(dai),
				substream->stream == SNDRV_PCM_STREAM_PLAYBACK,
				cmd);
}

static int mca_fe_trigger(struct snd_pcm_substream *substream, int cmd,
			  struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	bool is_tx = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
	int serdes_unit = is_tx ? CLUSTER_TX_OFF : CLUSTER_RX_OFF;
	unsigned long flags;

	if (mca_is_gated_consumer(cl, substream->stream)) {
		spin_lock_irqsave(&cl->lock, flags);
		switch (cmd) {
		case SNDRV_PCM_TRIGGER_START:
		case SNDRV_PCM_TRIGGER_RESUME:
		case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
			if (cl->consumer_hw_ready)
				mca_modify(cl, serdes_unit + REG_SERDES_STATUS,
					   SERDES_STATUS_EN | SERDES_STATUS_RST,
					   SERDES_STATUS_EN);
			break;
		case SNDRV_PCM_TRIGGER_STOP:
		case SNDRV_PCM_TRIGGER_SUSPEND:
		case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
			cl->consumer_triggered = false;
			if (cl->consumer_hw_ready)
				mca_modify(cl, serdes_unit + REG_SERDES_STATUS,
					   SERDES_STATUS_EN, 0);
			break;
		default:
			spin_unlock_irqrestore(&cl->lock, flags);
			return -EINVAL;
		}
		spin_unlock_irqrestore(&cl->lock, flags);
		return 0;
	}

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		mca_modify(cl, serdes_unit + REG_SERDES_STATUS,
			   SERDES_STATUS_EN | SERDES_STATUS_RST,
			   SERDES_STATUS_EN);
		break;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		mca_modify(cl, serdes_unit + REG_SERDES_STATUS,
			   SERDES_STATUS_EN, 0);
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

static int mca_fe_get_portmask(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dpcm *dpcm;
	int mask = 0;

	for_each_dpcm_be(fe, substream->stream, dpcm) {
		int no = mca_dai_to_cluster(snd_soc_rtd_to_cpu(dpcm->be, 0))->no;

		mask |= 1 << no;
	}

	return mask;
}

static int mca_fe_enable_clocks(struct mca_cluster *cl)
{
	struct mca_data *mca = cl->host;
	int ret;

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_fe_enable_clocks, cl);
#endif
	if (!cl->clk_provider)
		return -EINVAL;

	ret = clk_prepare_enable(cl->clk_parent);
	if (ret) {
		dev_err(mca->dev,
			"cluster %d: unable to enable clock parent: %d\n",
			cl->no, ret);
		return ret;
	}

	/*
	 * We can't power up the device earlier than this because
	 * the power state driver would error out on seeing the device
	 * as clock-gated.
	 */
	WARN_ON(cl->pd_link);
	cl->pd_link = device_link_add(mca->dev, cl->pd_dev,
				      DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
					      DL_FLAG_RPM_ACTIVE);
	if (!cl->pd_link) {
		dev_err(mca->dev,
			"cluster %d: unable to prop-up power domain\n", cl->no);
		clk_disable_unprepare(cl->clk_parent);
		return -EINVAL;
	}

	writel_relaxed(SYNCGEN_MCLK_FE_CLK(cl->no),
		       cl->base + REG_SYNCGEN_MCLK_SEL);
	mca_modify(cl, REG_SYNCGEN_STATUS, SYNCGEN_STATUS_EN,
		   SYNCGEN_STATUS_EN);
	mca_modify(cl, REG_STATUS, STATUS_MCLK_EN, STATUS_MCLK_EN);

	return 0;
}

static void mca_fe_disable_clocks(struct mca_cluster *cl)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_fe_disable_clocks, cl);
#endif
	mca_modify(cl, REG_SYNCGEN_STATUS, SYNCGEN_STATUS_EN, 0);
	mca_modify(cl, REG_STATUS, STATUS_MCLK_EN, 0);

	if (cl->pd_link) {
		device_link_del(cl->pd_link);
		cl->pd_link = NULL;
	}

	clk_disable_unprepare(cl->clk_parent);
}

static bool mca_fe_clocks_in_use_locked(struct mca_cluster *cl)
{
	struct mca_data *mca = cl->host;
	struct mca_cluster *be_cl;
	int stream, i;

	lockdep_assert_held(&mca->port_mutex);
	for (i = 0; i < mca->nclusters; i++) {
		be_cl = &mca->clusters[i];

		if (be_cl->port_clk_driver != cl->no)
			continue;

		for_each_pcm_streams(stream) {
			if (be_cl->clocks_in_use[stream])
				return true;
		}
	}
	return false;
}

/*
 * An open PCM can get new hw_params with its clocks still running, as they
 * only stop in mca_be_shutdown(). Stop them here so that the new rate can be
 * set, unless a user of the clocks did not get new hw_params as well. The other
 * direction is no user once its hw_params are freed.
 *
 * This powers the cluster down, so also leave the clocks if the other direction
 * has its hw_params, even if none of its back ends uses the clocks now: its
 * registers could be lost.
 */
static int mca_sync_consumers_locked(struct mca_data *mca, bool rollback);

static void mca_fe_release_clocks(struct mca_cluster *cl,
				  struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);
	struct mca_data *mca = cl->host;
	struct snd_soc_dpcm *dpcm;
	enum snd_soc_dpcm_state other = fe->dpcm[!substream->stream].state;
	int stream, i, ports = 0;

	switch (other) {
	case SND_SOC_DPCM_STATE_NEW:
	case SND_SOC_DPCM_STATE_OPEN:
	case SND_SOC_DPCM_STATE_HW_FREE:
	case SND_SOC_DPCM_STATE_CLOSE:
		break;
	default:
		return;
	}

	for_each_dpcm_be(fe, substream->stream, dpcm)
		if (dpcm->be->dpcm[substream->stream].state == SND_SOC_DPCM_STATE_HW_PARAMS)
			ports |= BIT(mca_dai_to_cluster(snd_soc_rtd_to_cpu(dpcm->be, 0))->no);

	guard(mutex)(&mca->port_mutex);

	if (!mca_fe_clocks_in_use_locked(cl))
		return;

	for (i = 0; i < mca->nclusters; i++) {
		if (mca->clusters[i].port_clk_driver != cl->no)
			continue;

		for_each_pcm_streams(stream) {
			if (!mca->clusters[i].clocks_in_use[stream])
				continue;
			if (stream == substream->stream ? !(ports & BIT(i)) :
			    other != SND_SOC_DPCM_STATE_HW_FREE)
				return;
		}
	}

	for (i = 0; i < mca->nclusters; i++)
		if (mca->clusters[i].port_clk_driver == cl->no)
			for_each_pcm_streams(stream)
				mca->clusters[i].clocks_in_use[stream] = false;

	mca_sync_consumers_locked(mca, false);
	mca_fe_disable_clocks(cl);
	/* Do not leave the power-down pending while hw_params writes the registers */
	pm_runtime_suspend(cl->pd_dev);
}

static bool mca_fe_release_syncgen_locked(struct mca_cluster *cl, int stream)
{
	bool released_pd = false;

	lockdep_assert_held(&cl->host->port_mutex);

	if (!(cl->syncgen_in_use & (1 << stream)))
		return false;

	cl->syncgen_in_use &= ~(1 << stream);
	if (cl->syncgen_in_use)
		return false;

	mca_modify(cl, REG_SYNCGEN_STATUS, SYNCGEN_STATUS_EN, 0);
	cl->consumer_syncgen_port = -1;
	if (cl->pd_link) {
		device_link_del(cl->pd_link);
		cl->pd_link = NULL;
		released_pd = true;
	}

	return released_pd;
}

static int mca_fe_enable_syncgen_locked(struct mca_cluster *cl, int stream,
					int port)
{
	struct mca_data *mca = cl->host;

	lockdep_assert_held(&mca->port_mutex);

	if (!cl->syncgen_in_use) {
		WARN_ON(cl->pd_link);
		cl->pd_link = device_link_add(mca->dev, cl->pd_dev,
					      DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
						DL_FLAG_RPM_ACTIVE);
		if (!cl->pd_link) {
			dev_err(mca->dev,
				"cluster %d: unable to prop-up power domain\n", cl->no);
			return -EINVAL;
		}

		mca_modify(cl, REG_SYNCGEN_MCLK_SEL, SYNCGEN_MCLK_SEL,
			   SYNCGEN_MCLK_BE_CLK(port));
		mca_modify(cl, REG_SYNCGEN_STATUS, SYNCGEN_STATUS_EN,
			   SYNCGEN_STATUS_EN);
		cl->consumer_syncgen_port = port;
	}
	cl->syncgen_in_use |= 1 << stream;

	return 0;
}

static bool mca_port_clocks_active_locked(struct mca_data *mca, int port)
{
	lockdep_assert_held(&mca->port_mutex);
	if (port < 0 || port >= mca->nclusters)
		return false;
	return mca->clusters[port].clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] ||
	       mca->clusters[port].clocks_in_use[SNDRV_PCM_STREAM_CAPTURE];
}

static int mca_active_clock_port_locked(struct mca_data *mca, int portmask)
{
	int i;

	lockdep_assert_held(&mca->port_mutex);
	for (i = 0; i < mca->nclusters; i++) {
		if (!(portmask & BIT(i)))
			continue;
		if (mca_port_clocks_active_locked(mca, i))
			return i;
	}
	return -1;
}

static int mca_fe_program_hw_params_locked(struct mca_cluster *cl, bool is_tx,
					   const struct mca_fe_hw_cfg *cfg);

static int mca_consumer_activate_locked(struct mca_cluster *cl, int port)
{
	struct mca_data *mca = cl->host;
	struct dma_chan *chan = NULL;
	unsigned long flags;
	bool got_rpm = false;
	int unpark = 0;
	int ret;

	lockdep_assert_held(&mca->port_mutex);

	if (!cl->consumer_parked)
		return 0;

	if (cl->consumer_substream)
		chan = snd_dmaengine_pcm_get_chan(cl->consumer_substream);

	if (!cl->consumer_rpm_held) {
		ret = mca_base_pd_get(mca);
		if (ret < 0)
			return ret;
		got_rpm = true;
	}

	if (cl->consumer_hw_cfg.valid) {
		ret = mca_fe_program_hw_params_locked(cl, false, &cl->consumer_hw_cfg);
		if (ret)
			goto err_rpm;
		cl->fe_hw_params_in_use |= BIT(SNDRV_PCM_STREAM_CAPTURE);
	}

	if (cl->consumer_prepared) {
		ret = mca_fe_enable_syncgen_locked(cl, SNDRV_PCM_STREAM_CAPTURE, port);
		if (ret)
			goto err_hw_params;
	}

	if (chan) {
		unpark = apple_admac_chan_unpark_begin(chan);
		if (unpark < 0) {
			ret = unpark;
			goto err_syncgen;
		}
	}

	spin_lock_irqsave(&cl->lock, flags);
	if (cl->consumer_prepared) {
		cl->consumer_hw_ready = true;
		if (cl->consumer_triggered)
			mca_fe_early_trigger_cl(cl, false, SNDRV_PCM_TRIGGER_START);
	}
	if (unpark > 0)
		apple_admac_chan_unpark_end(chan);
	if (cl->consumer_prepared && cl->consumer_triggered)
		mca_modify(cl, CLUSTER_RX_OFF + REG_SERDES_STATUS,
			   SERDES_STATUS_EN | SERDES_STATUS_RST,
			   SERDES_STATUS_EN);
	spin_unlock_irqrestore(&cl->lock, flags);

	cl->consumer_parked = false;
	if (got_rpm)
		cl->consumer_rpm_held = true;
	return 0;

err_syncgen:
	if (cl->consumer_prepared &&
	    mca_fe_release_syncgen_locked(cl, SNDRV_PCM_STREAM_CAPTURE))
		pm_runtime_suspend(cl->pd_dev);
err_hw_params:
	if (cl->consumer_hw_cfg.valid)
		cl->fe_hw_params_in_use &= ~BIT(SNDRV_PCM_STREAM_CAPTURE);
err_rpm:
	if (got_rpm)
		mca_base_pd_put(mca);
	return ret;
}

static void mca_consumer_park_locked(struct mca_cluster *cl)
{
	struct mca_data *mca = cl->host;
	struct dma_chan *chan = NULL;
	unsigned long flags;
	bool parked_dma = false;

	lockdep_assert_held(&mca->port_mutex);

	if (cl->consumer_parked)
		return;

	if (cl->consumer_substream)
		chan = snd_dmaengine_pcm_get_chan(cl->consumer_substream);

	spin_lock_irqsave(&cl->lock, flags);
	if (cl->consumer_hw_ready && cl->consumer_triggered)
		mca_modify(cl, CLUSTER_RX_OFF + REG_SERDES_STATUS,
			   SERDES_STATUS_EN, 0);
	cl->consumer_hw_ready = false;
	if (chan)
		parked_dma = apple_admac_chan_park_begin(chan);
	spin_unlock_irqrestore(&cl->lock, flags);

	if (parked_dma)
		apple_admac_chan_park_end(chan);

	if (mca_fe_release_syncgen_locked(cl, SNDRV_PCM_STREAM_CAPTURE))
		pm_runtime_suspend(cl->pd_dev);

	cl->fe_hw_params_in_use &= ~BIT(SNDRV_PCM_STREAM_CAPTURE);
	cl->consumer_parked = true;

	if (cl->consumer_rpm_held) {
		cl->consumer_rpm_held = false;
		mca_base_pd_put(mca);
	}
}

static int mca_sync_consumer_locked(struct mca_cluster *cl)
{
	struct mca_data *mca = cl->host;
	int port;

	lockdep_assert_held(&mca->port_mutex);

	if (!mca_is_gated_consumer(cl, SNDRV_PCM_STREAM_CAPTURE))
		return 0;
	if (!cl->consumer_substream && !cl->consumer_hw_cfg.valid && !cl->consumer_prepared)
		return 0;

	port = mca_active_clock_port_locked(mca, cl->consumer_portmask);
	if (port >= 0) {
		if (!cl->consumer_parked && cl->consumer_prepared &&
		    cl->consumer_syncgen_port >= 0 &&
		    (!(cl->consumer_portmask & BIT(cl->consumer_syncgen_port)) ||
		     !mca_port_clocks_active_locked(mca, cl->consumer_syncgen_port)))
			mca_consumer_park_locked(cl);
		return mca_consumer_activate_locked(cl, port);
	}

	mca_consumer_park_locked(cl);
	return 0;
}

static int mca_sync_consumers_locked(struct mca_data *mca, bool rollback)
{
	unsigned long activated = 0;
	int i, ret, first_err = 0;

	lockdep_assert_held(&mca->port_mutex);

	for (i = 0; i < mca->nclusters; i++) {
		struct mca_cluster *cl = &mca->clusters[i];
		bool was_parked = cl->consumer_parked;

		ret = mca_sync_consumer_locked(cl);
		if (ret < 0) {
			if (rollback) {
				while (--i >= 0)
					if (i < BITS_PER_LONG && (activated & BIT(i)))
						mca_consumer_park_locked(&mca->clusters[i]);
				return ret;
			}
			if (!first_err)
				first_err = ret;
			continue;
		}
		if (rollback && was_parked && !cl->consumer_parked &&
		    !WARN_ON_ONCE(i >= BITS_PER_LONG))
			activated |= BIT(i);
	}

	return first_err;
}

static int mca_fe_prepare(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	int portmask, port, ret;

	if (cl->clk_provider)
		return 0;

	guard(mutex)(&mca->port_mutex);

	portmask = mca_fe_get_portmask(substream);
	if (!portmask)
		return -EINVAL;

	if (mca_is_gated_consumer(cl, substream->stream)) {
		unsigned long flags;

		cl->consumer_portmask = portmask;
		cl->consumer_prepared = true;

		port = mca_active_clock_port_locked(mca, portmask);
		if (port < 0) {
			mca_consumer_park_locked(cl);
			return 0;
		}

		if (cl->consumer_parked) {
			ret = mca_consumer_activate_locked(cl, port);
			if (ret < 0)
				cl->consumer_prepared = false;
			return ret;
		}

		ret = mca_fe_enable_syncgen_locked(cl, SNDRV_PCM_STREAM_CAPTURE, port);
		if (ret < 0) {
			cl->consumer_prepared = false;
			return ret;
		}

		spin_lock_irqsave(&cl->lock, flags);
		cl->consumer_hw_ready = true;
		spin_unlock_irqrestore(&cl->lock, flags);
		return 0;
	}

	port = ffs(portmask) - 1;
	return mca_fe_enable_syncgen_locked(cl, substream->stream, port);
}

static int mca_fe_hw_free(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	unsigned long flags;

	guard(mutex)(&mca->port_mutex);

	cl->fe_hw_params_in_use &= ~(1 << substream->stream);
	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
		spin_lock_irqsave(&cl->lock, flags);
		cl->consumer_hw_ready = false;
		spin_unlock_irqrestore(&cl->lock, flags);
		cl->consumer_prepared = false;
		cl->consumer_hw_cfg.valid = false;
	}
	mca_fe_release_syncgen_locked(cl, substream->stream);

	return 0;
}

static void mca_fe_shutdown(struct snd_pcm_substream *substream,
			    struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	bool put_rpm = false;
	unsigned long flags;

	scoped_guard(mutex, &mca->port_mutex) {
		cl->fe_hw_params_in_use &= ~(1 << substream->stream);
		if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
			spin_lock_irqsave(&cl->lock, flags);
			cl->consumer_hw_ready = false;
			if (!cl->consumer_substream)
				cl->consumer_triggered = false;
			spin_unlock_irqrestore(&cl->lock, flags);
			cl->consumer_prepared = false;
			cl->consumer_hw_cfg.valid = false;
			if (!cl->consumer_substream) {
				cl->consumer_parked = false;
				cl->consumer_portmask = 0;
				if (cl->consumer_rpm_held) {
					cl->consumer_rpm_held = false;
					put_rpm = true;
				}
			}
		}
		mca_fe_release_syncgen_locked(cl, substream->stream);
	}

	if (put_rpm)
		mca_base_pd_put(mca);
}

static unsigned int mca_crop_mask(unsigned int mask, int nchans)
{
	if (nchans <= 0)
		return 0;

	while (hweight32(mask) > nchans)
		mask &= ~(1U << __fls(mask));

	return mask;
}

static int mca_configure_serdes(struct mca_cluster *cl, int serdes_unit,
				unsigned int mask, int slots, int nchans,
				int slot_width, bool is_tx, int portmask)
{
	__iomem void *serdes_base = cl->base + serdes_unit;
	u32 serdes_conf, serdes_conf_mask;

	if (slots < 1 || slots > FIELD_MAX(SERDES_CONF_NCHANS) + 1)
		goto err;

	serdes_conf_mask = SERDES_CONF_WIDTH_MASK | SERDES_CONF_NCHANS;
	serdes_conf = FIELD_PREP(SERDES_CONF_NCHANS, slots - 1);
	switch (slot_width) {
	case 16:
		serdes_conf |= SERDES_CONF_WIDTH_16BIT;
		break;
	case 20:
		serdes_conf |= SERDES_CONF_WIDTH_20BIT;
		break;
	case 24:
		serdes_conf |= SERDES_CONF_WIDTH_24BIT;
		break;
	case 32:
		serdes_conf |= SERDES_CONF_WIDTH_32BIT;
		break;
	default:
		goto err;
	}

	if (cl->fmt_set) {
		serdes_conf_mask |= SERDES_CONF_BCLK_POL;
		serdes_conf |= cl->serdes_bclk_pol;
	}

	serdes_conf_mask |= SERDES_CONF_SYNC_SEL;
	serdes_conf |= FIELD_PREP(SERDES_CONF_SYNC_SEL, cl->no + 1);

	if (is_tx) {
		serdes_conf_mask |= SERDES_CONF_UNK1 | SERDES_CONF_UNK2 |
				    SERDES_CONF_UNK3;
		serdes_conf |= SERDES_CONF_UNK1 | SERDES_CONF_UNK2 |
			       SERDES_CONF_UNK3;
	} else {
		serdes_conf_mask |= SERDES_CONF_UNK1 | SERDES_CONF_UNK2 |
				    SERDES_CONF_UNK3 |
				    SERDES_CONF_NO_DATA_FEEDBACK;
		serdes_conf |= SERDES_CONF_UNK1 | SERDES_CONF_UNK2 |
			       SERDES_CONF_NO_DATA_FEEDBACK;
	}

	mca_modify(cl,
		   serdes_unit +
			   (is_tx ? REG_TX_SERDES_CONF : REG_RX_SERDES_CONF),
		   serdes_conf_mask, serdes_conf);

	if (is_tx) {
		writel_relaxed(0xffffffff,
			       serdes_base + REG_TX_SERDES_SLOTMASK);
		writel_relaxed(~((u32)mca_crop_mask(mask, nchans)),
			       serdes_base + REG_TX_SERDES_SLOTMASK + 0x4);
		writel_relaxed(0xffffffff,
			       serdes_base + REG_TX_SERDES_SLOTMASK + 0x8);
		writel_relaxed(~((u32)mask),
			       serdes_base + REG_TX_SERDES_SLOTMASK + 0xc);
	} else {
		writel_relaxed(0xffffffff,
			       serdes_base + REG_RX_SERDES_SLOTMASK);
		writel_relaxed(~((u32)mca_crop_mask(mask, nchans)),
			       serdes_base + REG_RX_SERDES_SLOTMASK + 0x4);
		writel_relaxed(portmask,
			       serdes_base + REG_RX_SERDES_PORT);
	}

	return 0;

err:
	dev_err(cl->host->dev,
		"unsupported SERDES configuration requested (mask=0x%x slots=%d slot_width=%d)\n",
		mask, slots, slot_width);
	return -EINVAL;
}

static int mca_fe_startup(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	unsigned int mask, nchannels;
	int ret;

	if (cl->tdm_slots) {
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			mask = cl->tdm_tx_mask;
		else
			mask = cl->tdm_rx_mask;

		nchannels = hweight32(mask);
	} else {
		nchannels = 2;
	}

	ret = snd_pcm_hw_constraint_minmax(substream->runtime,
					   SNDRV_PCM_HW_PARAM_CHANNELS,
					   1, nchannels);
	if (ret < 0)
		return ret;

	/*
	 * ASoC only marks the DAI as started when .startup() returns 0.
	 * Since snd_pcm_hw_constraint_minmax() may return 1, explicitly
	 * return 0 to ensure the DAI is correctly marked as started.
	 */
	return 0;
}

static int mca_fe_set_tdm_slot(struct snd_soc_dai *dai, unsigned int tx_mask,
			       unsigned int rx_mask, int slots, int slot_width)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);

	if (slots < 0 || slots > FIELD_MAX(SERDES_CONF_NCHANS) + 1)
		return -EINVAL;

	if (slots == 0) {
		if (slot_width != 0)
			return -EINVAL;
	} else {
		switch (slot_width) {
		case 16:
		case 20:
		case 24:
		case 32:
			break;
		default:
			return -EINVAL;
		}
	}

	cl->tdm_slots = slots;
	cl->tdm_slot_width = slot_width;
	cl->tdm_tx_mask = tx_mask;
	cl->tdm_rx_mask = rx_mask;

	return 0;
}

static int mca_fe_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	bool clk_provider;
	bool fpol_inv = false;
	u32 serdes_conf = 0;
	u32 bitstart;

	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_BP_FP:
		clk_provider = true;
		break;

	case SND_SOC_DAIFMT_BC_FC:
		clk_provider = false;
		break;

	default:
		goto err;
	}

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		fpol_inv = 0;
		bitstart = 1;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		fpol_inv = 1;
		bitstart = 0;
		break;
	default:
		goto err;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_IF:
	case SND_SOC_DAIFMT_IB_IF:
		fpol_inv ^= 1;
		break;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
	case SND_SOC_DAIFMT_NB_IF:
		serdes_conf |= SERDES_CONF_BCLK_POL;
		break;
	}

	if (!fpol_inv)
		goto err;

	scoped_guard(mutex, &mca->port_mutex) {
		if (cl->fmt_set && cl->clk_provider != clk_provider &&
		    (cl->consumer_substream || cl->consumer_parked ||
		     cl->consumer_prepared || cl->consumer_hw_cfg.valid)) {
			dev_err(mca->dev,
				"cluster %d: cannot change clock role while consumer capture is active\n",
				cl->no);
			return -EBUSY;
		}
		cl->clk_provider = clk_provider;
		cl->serdes_bclk_pol = serdes_conf;
		cl->tx_bitstart = bitstart;
		cl->rx_bitstart = bitstart;
		cl->fmt_set = true;
	}

	return 0;

err:
	dev_err(mca->dev, "unsupported DAI format (0x%x) requested\n", fmt);
	return -EINVAL;
}

static int mca_set_bclk_ratio(struct snd_soc_dai *dai, unsigned int ratio)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);

	cl->bclk_ratio = ratio;

	return 0;
}

/* The largest apple,rx-delay-bclks of the ports in portmask */
static u32 mca_ports_rx_delay(const struct mca_data *mca, int portmask)
{
	u32 delay = 0;
	int port;

	for (port = 0; port < mca->nclusters; port++)
		if (portmask & BIT(port))
			delay = max(delay, mca->clusters[port].rx_delay);

	return delay;
}

static int mca_validate_serdes_params(struct device *dev, unsigned int mask,
				      int slots, int slot_width)
{
	if (slots < 1 || slots > FIELD_MAX(SERDES_CONF_NCHANS) + 1)
		goto err;

	switch (slot_width) {
	case 16:
	case 20:
	case 24:
	case 32:
		return 0;
	default:
		break;
	}

err:
	dev_err(dev,
		"unsupported SERDES configuration requested (mask=0x%x slots=%d slot_width=%d)\n",
		mask, slots, slot_width);
	return -EINVAL;
}

static int mca_fe_program_hw_params_locked(struct mca_cluster *cl, bool is_tx,
					   const struct mca_fe_hw_cfg *cfg)
{
	struct mca_data *mca = cl->host;
	u32 regval, pad;
	int ret, nchans_ceiled;

	lockdep_assert_held(&mca->port_mutex);

	ret = mca_configure_serdes(cl, is_tx ? CLUSTER_TX_OFF : CLUSTER_RX_OFF,
				   cfg->tdm_mask, cfg->tdm_slots, cfg->nchannels,
				   cfg->tdm_slot_width, is_tx, cfg->portmask);
	if (ret)
		return ret;

	if (cl->fmt_set) {
		if (is_tx)
			writel_relaxed(cl->tx_bitstart,
				       cl->base + CLUSTER_TX_OFF + REG_TX_SERDES_BITSTART);
		else
			/* Sample late data as late as the slowest port it comes from */
			writel_relaxed(cl->rx_bitstart + mca_ports_rx_delay(mca, cfg->portmask),
				       cl->base + CLUSTER_RX_OFF + REG_RX_SERDES_BITSTART);
	}

	pad = 32 - cfg->width;

	/*
	 * TODO: Here the register semantics aren't clear.
	 */
	nchans_ceiled = min_t(int, cfg->nchannels, 4);
	regval = FIELD_PREP(DMA_ADAPTER_NCHANS, nchans_ceiled) |
		 FIELD_PREP(DMA_ADAPTER_TX_NCHANS, 0x2) |
		 FIELD_PREP(DMA_ADAPTER_RX_NCHANS, 0x2) |
		 FIELD_PREP(DMA_ADAPTER_TX_LSB_PAD, pad) |
		 FIELD_PREP(DMA_ADAPTER_RX_MSB_PAD, pad);

#ifndef USE_RXB_FOR_CAPTURE
	writel_relaxed(regval, mca->switch_base + REG_DMA_ADAPTER_A(cl->no));
#else
	if (is_tx)
		writel_relaxed(regval,
			       mca->switch_base + REG_DMA_ADAPTER_A(cl->no));
	else
		writel_relaxed(regval,
			       mca->switch_base + REG_DMA_ADAPTER_B(cl->no));
#endif

	if (!mca_fe_clocks_in_use_locked(cl) && !cl->syncgen_in_use) {
		/*
		 * Set up FSYNC duty cycle as even as possible.
		 */
		writel_relaxed((cfg->bclk_ratio / 2) - 1,
			       cl->base + REG_SYNCGEN_HI_PERIOD);
		writel_relaxed(((cfg->bclk_ratio + 1) / 2) - 1,
			       cl->base + REG_SYNCGEN_LO_PERIOD);
		writel_relaxed(FIELD_PREP(MCLK_CONF_DIV, 0x1),
			       cl->base + REG_MCLK_CONF);

		ret = clk_set_rate(cl->clk_parent, cfg->bclk_ratio * cfg->samp_rate);
		if (ret) {
			dev_err(mca->dev, "cluster %d: unable to set clock parent: %d\n",
				cl->no, ret);
			return ret;
		}
	}

	return 0;
}

static int mca_fe_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params,
			    struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	struct device *dev = mca->dev;
	struct mca_fe_hw_cfg cfg = {};
	bool is_tx = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
	bool refine_tdm = false;
	int ret;

	cfg.samp_rate = params_rate(params);
	cfg.nchannels = params_channels(params);
	cfg.width = params_width(params);

	if (!cl->tdm_slot_width) {
		/*
		 * We were not given TDM settings from above, set initial
		 * guesses which will later be refined.
		 */
		cfg.tdm_slot_width = cfg.width;
		cfg.tdm_slots = cfg.nchannels;
		refine_tdm = true;
	} else {
		cfg.tdm_slot_width = cl->tdm_slot_width;
		cfg.tdm_slots = cl->tdm_slots;
		cfg.tdm_mask = is_tx ? cl->tdm_tx_mask : cl->tdm_rx_mask;
	}

	if (cl->bclk_ratio)
		cfg.bclk_ratio = cl->bclk_ratio;
	else
		cfg.bclk_ratio = cfg.tdm_slot_width * cfg.tdm_slots;

	if (cfg.bclk_ratio < 2) {
		dev_err(dev, "BCLK ratio (%ld) too small\n", cfg.bclk_ratio);
		return -EINVAL;
	}

	if (refine_tdm) {
		if (cfg.nchannels > 2) {
			dev_err(dev, "missing TDM for stream with two or more channels\n");
			return -EINVAL;
		}

		if ((cfg.bclk_ratio % cfg.nchannels) != 0) {
			dev_err(dev, "BCLK ratio (%ld) not divisible by no. of channels (%d)\n",
				cfg.bclk_ratio, cfg.nchannels);
			return -EINVAL;
		}

		cfg.tdm_slot_width = cfg.bclk_ratio / cfg.nchannels;

		if (cfg.tdm_slot_width > 32 && cfg.nchannels == 1)
			cfg.tdm_slot_width = 32;

		if (cfg.tdm_slot_width < cfg.width) {
			dev_err(dev, "TDM slots too narrow (tdm=%u params=%d)\n",
				cfg.tdm_slot_width, cfg.width);
			return -EINVAL;
		}

		cfg.tdm_mask = (1 << cfg.tdm_slots) - 1;
	}

	cfg.portmask = mca_fe_get_portmask(substream);
	if (!cfg.portmask)
		return -EINVAL;

	ret = mca_validate_serdes_params(dev, cfg.tdm_mask, cfg.tdm_slots,
					 cfg.tdm_slot_width);
	if (ret)
		return ret;

	cfg.valid = true;

	mca_fe_release_clocks(cl, substream);

	guard(mutex)(&mca->port_mutex);

	cl->fe_hw_params_in_use &= ~(1 << substream->stream);
	if (mca_fe_release_syncgen_locked(cl, substream->stream))
		/*
		 * Do not leave the power-down pending while hw_params
		 * writes the registers.
		 */
		pm_runtime_suspend(cl->pd_dev);

	if (mca_is_gated_consumer(cl, substream->stream)) {
		unsigned long flags;
		int port;

		spin_lock_irqsave(&cl->lock, flags);
		cl->consumer_hw_ready = false;
		spin_unlock_irqrestore(&cl->lock, flags);

		cl->consumer_prepared = false;
		cl->consumer_portmask = cfg.portmask;
		cl->consumer_hw_cfg = cfg;

		port = mca_active_clock_port_locked(mca, cfg.portmask);
		if (port < 0) {
			mca_consumer_park_locked(cl);
			if (!mca_fe_clocks_in_use_locked(cl) && !cl->syncgen_in_use) {
				ret = clk_set_rate(cl->clk_parent,
						   cfg.bclk_ratio * cfg.samp_rate);
				if (ret) {
					dev_err(mca->dev,
						"cluster %d: unable to set clock parent: %d\n",
						cl->no, ret);
					cl->consumer_hw_cfg.valid = false;
					return ret;
				}
			}
			return 0;
		}

		if (cl->consumer_parked) {
			ret = mca_consumer_activate_locked(cl, port);
			if (ret)
				cl->consumer_hw_cfg.valid = false;
			return ret;
		}
	}

	ret = mca_fe_program_hw_params_locked(cl, is_tx, &cfg);
	if (ret) {
		if (mca_is_gated_consumer(cl, substream->stream))
			cl->consumer_hw_cfg.valid = false;
		return ret;
	}

	cl->fe_hw_params_in_use |= 1 << substream->stream;
	return 0;
}

static const u64 mca_fe_selectable_formats[] =
{
	/* pattern 1 */
	SND_SOC_POSSIBLE_DAIFMT_I2S	|
	SND_SOC_POSSIBLE_DAIFMT_NB_IF	|
	SND_SOC_POSSIBLE_DAIFMT_IB_IF,

	/* pattern 2 */
	SND_SOC_POSSIBLE_DAIFMT_LEFT_J	|
	SND_SOC_POSSIBLE_DAIFMT_NB_NF	|
	SND_SOC_POSSIBLE_DAIFMT_IB_NF
};

static const struct snd_soc_dai_ops mca_fe_ops = {
	.startup = mca_fe_startup,
	.shutdown = mca_fe_shutdown,
	.set_fmt = mca_fe_set_fmt,
	.set_bclk_ratio = mca_set_bclk_ratio,
	.set_tdm_slot = mca_fe_set_tdm_slot,
	.hw_params = mca_fe_hw_params,
	.trigger = mca_fe_trigger,
	.prepare = mca_fe_prepare,
	.hw_free = mca_fe_hw_free,
	.auto_selectable_formats = mca_fe_selectable_formats,
	.num_auto_selectable_formats = ARRAY_SIZE(mca_fe_selectable_formats),
};

/*
 * Is there a FE attached which will be feeding this port's clocks?
 */
static bool mca_be_clk_started(struct mca_cluster *cl)
{
	int stream;

	for_each_pcm_streams(stream)
		if (cl->port_clk_started[stream])
			return true;
	return false;
}

static struct snd_soc_pcm_runtime *mca_be_get_fe(struct snd_soc_pcm_runtime *be,
						 int stream)
{
	struct snd_soc_pcm_runtime *fe = NULL;
	struct snd_soc_dpcm *dpcm;

	for_each_dpcm_fe(be, stream, dpcm) {
		if (fe && dpcm->fe != fe) {
			dev_err(be->dev, "many FE per one BE unsupported\n");
			return NULL;
		}

		fe = dpcm->fe;
	}

	return fe;
}

static int mca_be_prepare(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *be = snd_soc_substream_to_rtd(substream);
	struct snd_soc_pcm_runtime *fe = mca_be_get_fe(be, substream->stream);
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	struct mca_cluster *fe_cl, *fe_clk_cl;
	int ret;

	if (!fe)
		return -EINVAL;
	fe_cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(fe, 0));

	if (!fe_cl->clk_provider)
		return 0;

	guard(mutex)(&mca->port_mutex);

	if (cl->port_clk_driver < 0)
		return 0;

	fe_clk_cl = &mca->clusters[cl->port_clk_driver];

	/*
	 * Typically the CODECs we are paired with will require clocks
	 * to be present at time of unmute with the 'mute_stream' op
	 * or at time of DAPM widget power-up. We need to enable clocks
	 * here at the latest (frontend prepare would be too late).
	 */
	bool prev_clocks_in_use = cl->clocks_in_use[substream->stream];
	bool clocks_enabled = false;

	if (!mca_fe_clocks_in_use_locked(fe_clk_cl)) {
		ret = mca_fe_enable_clocks(fe_clk_cl);
		if (ret < 0)
			return ret;
		clocks_enabled = true;
	}

	cl->clocks_in_use[substream->stream] = true;

	ret = mca_sync_consumers_locked(mca, true);
	if (ret < 0) {
		cl->clocks_in_use[substream->stream] = prev_clocks_in_use;
		if (clocks_enabled && !mca_fe_clocks_in_use_locked(fe_clk_cl))
			mca_fe_disable_clocks(fe_clk_cl);
		return ret;
	}

	return 0;
}

static int mca_be_startup(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *be = snd_soc_substream_to_rtd(substream);
	struct snd_soc_pcm_runtime *fe = mca_be_get_fe(be, substream->stream);
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_cluster *fe_cl;
	struct mca_data *mca = cl->host;
	int ret;

	if (!fe)
		return -EINVAL;
	fe_cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(fe, 0));

	/*
	 * A clock-consumer capture BE (e.g. Speaker Sense) writes no port
	 * registers and relies solely on another FE driving the port clocks;
	 * do not pin audio_p runtime PM active while playback is silent.
	 */
	if (mca_is_gated_consumer(fe_cl, substream->stream))
		return 0;

	ret = mca_base_pd_get(mca);
	if (ret < 0)
		return ret;

	ret = 0;
	scoped_guard(mutex, &mca->port_mutex) {
		/*
		 * If the port is already started in the other direction, make
		 * sure there isn't a conflict with another cluster driving the
		 * port clocks.
		 */
		if (fe_cl->clk_provider && mca_be_clk_started(cl) &&
		    cl->port_clk_driver != fe_cl->no) {
			ret = -EINVAL;
			break;
		}

		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
			writel_relaxed(PORT_DATA_SEL_TXA(fe_cl->no),
				       cl->base + REG_PORT_DATA_SEL);
			mca_modify(cl, REG_PORT_ENABLES, PORT_ENABLES_TX_DATA,
				   PORT_ENABLES_TX_DATA);
			cl->port_data_started = true;
		}

		if (!fe_cl->clk_provider) {
			cl->be_rpm_held[substream->stream] = true;
			break;
		}

		if (mca_be_clk_started(cl)) {
			cl->port_clk_started[substream->stream] = true;
			cl->be_rpm_held[substream->stream] = true;
			break;
		}

		writel_relaxed(FIELD_PREP(PORT_CLOCK_SEL, fe_cl->no + 1),
			       cl->base + REG_PORT_CLOCK_SEL);
		mca_modify(cl, REG_PORT_ENABLES, PORT_ENABLES_CLOCKS,
			   PORT_ENABLES_CLOCKS);

		cl->port_clk_driver = fe_cl->no;
		cl->port_clk_started[substream->stream] = true;
		cl->be_rpm_held[substream->stream] = true;
	}

	if (ret < 0)
		mca_base_pd_put(mca);

	return ret;
}

static void mca_be_shutdown(struct snd_pcm_substream *substream,
			    struct snd_soc_dai *dai)
{
	struct mca_cluster *cl = mca_dai_to_cluster(dai);
	struct mca_data *mca = cl->host;
	bool put_rpm = false;

	scoped_guard(mutex, &mca->port_mutex) {
		if (cl->clocks_in_use[substream->stream] &&
		    !WARN_ON(cl->port_clk_driver < 0)) {
			struct mca_cluster *fe_clk_cl =
				&mca->clusters[cl->port_clk_driver];

			/*
			 * Typically the CODECs we are paired with will require
			 * clocks to be present at time of mute with the
			 * 'mute_stream' op. We need to disable the clocks here
			 * at the earliest (hw_free would be too early).
			 */
			cl->clocks_in_use[substream->stream] = false;
			mca_sync_consumers_locked(mca, false);

			if (!mca_fe_clocks_in_use_locked(fe_clk_cl))
				mca_fe_disable_clocks(fe_clk_cl);
		}

		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
			mca_modify(cl, REG_PORT_ENABLES, PORT_ENABLES_TX_DATA,
				   0);
			writel_relaxed(0, cl->base + REG_PORT_DATA_SEL);
			cl->port_data_started = false;
		}

		if (cl->port_clk_started[substream->stream]) {
			cl->port_clk_started[substream->stream] = false;
			if (!mca_be_clk_started(cl)) {
				/*
				 * Were we the last direction to shutdown?
				 * Turn off the lights (clocks).
				 */
				mca_modify(cl, REG_PORT_ENABLES,
					   PORT_ENABLES_CLOCKS, 0);
				writel_relaxed(0, cl->base + REG_PORT_CLOCK_SEL);
				cl->port_clk_driver = -1;
			}
		}

		put_rpm = cl->be_rpm_held[substream->stream];
		cl->be_rpm_held[substream->stream] = false;
	}

	if (put_rpm)
		mca_base_pd_put(mca);
}

static const struct snd_soc_dai_ops mca_be_ops = {
	.prepare = mca_be_prepare,
	.startup = mca_be_startup,
	.shutdown = mca_be_shutdown,
};

static int mca_set_runtime_hwparams(struct snd_soc_component *component,
				    struct snd_pcm_substream *substream,
				    struct dma_chan *chan)
{
	struct device *dma_dev = chan->device->dev;
	struct snd_dmaengine_dai_dma_data dma_data = {};
	int ret;

	struct snd_pcm_hardware hw;

	memset(&hw, 0, sizeof(hw));

	hw.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		  SNDRV_PCM_INFO_INTERLEAVED;
	/*
	 * No SNDRV_PCM_INFO_EXPLICIT_SYNC for the cacheable capture buffer
	 * (see mca_pcm_new()), though the core would set it for a managed
	 * buffer allocated before the open. hw_ptr only ever moves through
	 * mca_pointer(), which invalidates everything up to the position it
	 * returns, and the whole buffer when the DMA may have lapped
	 * (mca_capture_sync()). So a reader of the mmapped status page never
	 * sees a frame before its lines were invalidated. The flag would add
	 * a whole-buffer sync to every status query, which on a J316 costs
	 * about 16% more CPU per 512-frame period of mmap capture.
	 */
	hw.periods_min = 2;
	hw.periods_max = UINT_MAX;
	hw.period_bytes_min = 256;
	hw.period_bytes_max = dma_get_max_seg_size(dma_dev);
	/*
	 * Neither stream is bounded by a preallocation (see mca_pcm_new()).
	 * An unbounded maximum lets a client that sets no buffer size, such as
	 * speakersafetyd on the speaker sense PCM, ask for gigabytes and fail
	 * hw_params with -ENOMEM.
	 */
	hw.buffer_bytes_max = MCA_BUFFER_BYTES_MAX;
	hw.fifo_size = 16;

	ret = snd_dmaengine_pcm_refine_runtime_hwparams(substream, &dma_data,
							&hw, chan);

	if (ret)
		return ret;

	return snd_soc_set_runtime_hwparams(substream, &hw);
}

static struct dma_chan *mca_request_dma_channel(struct mca_cluster *cl,
						unsigned int stream)
{
	bool is_tx = (stream == SNDRV_PCM_STREAM_PLAYBACK);
	char name[16];

#ifndef USE_RXB_FOR_CAPTURE
	snprintf(name, sizeof(name), is_tx ? "tx%da" : "rx%da", cl->no);
#else
	snprintf(name, sizeof(name), is_tx ? "tx%da" : "rx%db", cl->no);
#endif
	return of_dma_request_slave_channel(cl->host->dev->of_node, name);
}

static int mca_pcm_open(struct snd_soc_component *component,
			struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mca_cluster *cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(rtd, 0));
	struct mca_data *mca = cl->host;
	struct dma_chan *chan;
	int ret;

	if (rtd->dai_link->no_pcm)
		return 0;

	ret = mca_base_pd_get(mca);
	if (ret < 0)
		return ret;

	chan = mca_request_dma_channel(cl, substream->stream);
	if (IS_ERR_OR_NULL(chan)) {
		ret = chan ? PTR_ERR(chan) : -EINVAL;
		goto err_rpm_put;
	}

	ret = mca_set_runtime_hwparams(component, substream, chan);
	if (ret)
		goto err_release_chan;

	ret = snd_dmaengine_pcm_open(substream, chan);
	if (ret)
		goto err_release_chan;

	if (mca_is_gated_consumer(cl, substream->stream)) {
		scoped_guard(mutex, &mca->port_mutex) {
			cl->consumer_substream = substream;
			cl->consumer_portmask = mca_fe_get_portmask(substream);
			cl->consumer_rpm_held = true;
			cl->consumer_parked = false;
			mca_sync_consumer_locked(cl);
		}
	}

	return 0;

err_release_chan:
	dma_release_channel(chan);
err_rpm_put:
	mca_base_pd_put(mca);
	return ret;
}

static int mca_hw_params(struct snd_soc_component *component,
			 struct snd_pcm_substream *substream,
			 struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct dma_chan *chan = snd_dmaengine_pcm_get_chan(substream);
	struct dma_slave_config slave_config;
	u32 frame_bytes = 0;
	int ret;

	if (rtd->dai_link->no_pcm)
		return 0;

	memset(&slave_config, 0, sizeof(slave_config));
	ret = snd_hwparams_to_dma_slave_config(substream, params,
					       &slave_config);
	if (ret < 0)
		return ret;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		slave_config.dst_port_window_size =
			min_t(u32, params_channels(params), 4);
	} else {
		slave_config.src_port_window_size =
			min_t(u32, params_channels(params), 4);
		frame_bytes = params_channels(params) *
			      (params_physical_width(params) / 8);
		if (frame_bytes) {
			slave_config.peripheral_config = &frame_bytes;
			slave_config.peripheral_size = sizeof(frame_bytes);
		}
	}

	return dmaengine_slave_config(chan, &slave_config);
}

static int mca_close(struct snd_soc_component *component,
		     struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mca_cluster *cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(rtd, 0));
	struct mca_data *mca = cl->host;
	bool put_rpm = true;
	int ret;

	if (rtd->dai_link->no_pcm)
		return 0;

	scoped_guard(mutex, &mca->port_mutex) {
		if (cl->consumer_substream == substream) {
			unsigned long flags;

			spin_lock_irqsave(&cl->lock, flags);
			cl->consumer_hw_ready = false;
			cl->consumer_triggered = false;
			spin_unlock_irqrestore(&cl->lock, flags);

			cl->consumer_substream = NULL;
			cl->consumer_portmask = 0;
			cl->consumer_parked = false;
			cl->consumer_prepared = false;
			cl->consumer_hw_cfg.valid = false;
			put_rpm = cl->consumer_rpm_held;
			cl->consumer_rpm_held = false;
		}
	}

	ret = snd_dmaengine_pcm_close_release_chan(substream);
	if (put_rpm)
		mca_base_pd_put(mca);

	return ret;
}

/*
 * The STOP trigger only asks the DMA to stop: it may still write the burst in
 * flight. ALSA calls this after a stop or a suspend, before it frees or
 * reallocates the buffer (hw_free, hw_params) or prepares the stream again.
 * Wait here until the DMA no longer touches the buffer.
 */
static int mca_sync_stop(struct snd_soc_component *component,
			 struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	if (rtd->dai_link->no_pcm)
		return 0;

	return snd_dmaengine_pcm_sync_stop(substream);
}

/*
 * A stream suspended while running keeps its transfer, paused, for RESUME.
 * Dropped or prepared from the suspended state instead, it gets no STOP: the
 * paused transfer would stay the channel's current one, still pointing into
 * the old buffer, and the next START would queue behind it and never run.
 * ALSA prepares before every START: end such a transfer here. After a stop
 * the channel has no transfer left, and there is nothing to end.
 */
static int mca_pcm_prepare(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	if (rtd->dai_link->no_pcm)
		return 0;

	return dmaengine_terminate_sync(snd_dmaengine_pcm_get_chan(substream));
}

/*
 * The capture buffers are cacheable (SNDRV_DMA_TYPE_NONCOHERENT): reading
 * them through an uncached mapping costs the reader several times the
 * copy itself. The CPU's view of what the DMA wrote is made current here,
 * before the position that covers it is returned and so before ALSA
 * publishes it as hw_ptr: no reader can look at a frame before its cache
 * lines were invalidated after the DMA wrote it. A line that is still being
 * written at the reported position is invalidated again with the next
 * range, which starts on it. The CPU never writes a capture buffer, so no
 * dirty line can be written back over the DMA's data.
 */
static bool mca_capture_noncoherent(struct snd_pcm_substream *substream)
{
	return substream->stream == SNDRV_PCM_STREAM_CAPTURE && substream->runtime &&
	       substream->runtime->dma_buffer_p &&
	       substream->runtime->dma_buffer_p->dev.type == SNDRV_DMA_TYPE_NONCOHERENT;
}

/*
 * The DMA may have gone once or more round the buffer in @elapsed_ns: the
 * position alone cannot tell a lap from no advance, or two laps from one.
 * It runs at the stream's rate, and its reported position lags it by less
 * than a period, so a lap needs at least a buffer's time less a period.
 */
static bool mca_capture_may_lap(unsigned int rate, snd_pcm_uframes_t buffer_size,
				snd_pcm_uframes_t period_size, s64 elapsed_ns)
{
	u64 lap_ns, slack_ns, buf_ns, per_ns, total_ns;

	if (!rate || elapsed_ns < 0)
		return true;
	if (check_mul_overflow((u64)buffer_size, (u64)NSEC_PER_SEC, &buf_ns) ||
	    check_mul_overflow((u64)period_size, (u64)NSEC_PER_SEC, &per_ns))
		return true;
	lap_ns = div_u64(buf_ns, rate);
	slack_ns = div_u64(per_ns, rate);
	if (check_add_overflow((u64)elapsed_ns, slack_ns, &total_ns))
		return true;
	return total_ns >= lap_ns;
}

/*
 * The byte ranges of a @bytes buffer to sync when the DMA has moved from
 * @from to @to: none, one, or two where it wrapped; the whole buffer when it
 * may have lapped. Returns how many it put in @off and @len.
 */
static unsigned int mca_capture_ranges(size_t from, size_t to, size_t bytes, bool lap,
				       size_t off[2], size_t len[2])
{
	unsigned int n = 0;

	if (!bytes)
		return 0;
	if (lap || from >= bytes || to >= bytes) {
		off[0] = 0;
		len[0] = bytes;
		return 1;
	}
	if (to < from) {
		off[n] = from;
		len[n++] = bytes - from;
		from = 0;
	}
	if (to > from) {
		off[n] = from;
		len[n++] = to - from;
	}
	return n;
}

static void mca_capture_sync(struct mca_cluster *cl, struct snd_pcm_substream *substream,
			     size_t to)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct device *dev = runtime->dma_buffer_p->dev.dev;
	size_t bytes = snd_pcm_lib_buffer_bytes(substream);
	ktime_t now = ktime_get();
	size_t off[2], len[2];
	unsigned int i, n;
	bool lap;

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_capture_sync, cl, substream, to);
#endif
	if (to >= bytes)
		return;
	lap = mca_capture_may_lap(runtime->rate, runtime->buffer_size, runtime->period_size,
				  ktime_to_ns(ktime_sub(now, cl->capture_synced_at)));
	n = mca_capture_ranges(cl->capture_synced, to, bytes, lap, off, len);
	for (i = 0; i < n; i++)
		dma_sync_single_for_cpu(dev, runtime->dma_addr + off[i], len[i],
					DMA_FROM_DEVICE);
	cl->capture_synced = to;
	cl->capture_synced_at = now;
}

static int mca_trigger(struct snd_soc_component *component,
		       struct snd_pcm_substream *substream, int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mca_cluster *cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(rtd, 0));

	if (rtd->dai_link->no_pcm)
		return 0;

	/*
	 * The DMA starts again at the buffer's start: hand the whole buffer to
	 * it, with no line the CPU may have cached from the previous run.
	 */
	if (cmd == SNDRV_PCM_TRIGGER_START && mca_capture_noncoherent(substream)) {
		dma_sync_single_for_device(substream->runtime->dma_buffer_p->dev.dev,
					   substream->runtime->dma_addr,
					   snd_pcm_lib_buffer_bytes(substream),
					   DMA_FROM_DEVICE);
		cl->capture_synced = 0;
		cl->capture_synced_at = ktime_get();
	}

	if (mca_is_gated_consumer(cl, substream->stream)) {
		unsigned long flags;
		int ret;

		spin_lock_irqsave(&cl->lock, flags);
		switch (cmd) {
		case SNDRV_PCM_TRIGGER_START:
		case SNDRV_PCM_TRIGGER_RESUME:
		case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
			if (cl->consumer_hw_ready)
				mca_fe_early_trigger(substream, cmd, snd_soc_rtd_to_cpu(rtd, 0));
			ret = snd_dmaengine_pcm_trigger(substream, cmd);
			if (!ret)
				cl->consumer_triggered = true;
			break;
		case SNDRV_PCM_TRIGGER_STOP:
		case SNDRV_PCM_TRIGGER_SUSPEND:
		case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
			cl->consumer_triggered = false;
			ret = snd_dmaengine_pcm_trigger(substream, cmd);
			break;
		default:
			ret = -EINVAL;
			break;
		}
		spin_unlock_irqrestore(&cl->lock, flags);
		return ret;
	}

	/*
	 * Before we do the PCM trigger proper, insert an opportunity
	 * to reset the frontend's SERDES.
	 */
	mca_fe_early_trigger(substream, cmd, snd_soc_rtd_to_cpu(rtd, 0));

	return snd_dmaengine_pcm_trigger(substream, cmd);
}

static snd_pcm_uframes_t mca_dmaengine_pcm_pointer(struct snd_pcm_substream *substream)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_dmaengine_pcm_pointer, substream);
#endif
	return snd_dmaengine_pcm_pointer(substream);
}

static snd_pcm_uframes_t mca_pointer(struct snd_soc_component *component,
				     struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	snd_pcm_uframes_t pos;

	if (rtd->dai_link->no_pcm)
		return -ENOTSUPP;

	pos = mca_dmaengine_pcm_pointer(substream);
	if (pos != SNDRV_PCM_POS_XRUN && mca_capture_noncoherent(substream))
		mca_capture_sync(mca_dai_to_cluster(snd_soc_rtd_to_cpu(rtd, 0)), substream,
				 frames_to_bytes(substream->runtime, pos));
	return pos;
}

static int mca_pcm_new(struct snd_soc_component *component,
		       struct snd_soc_pcm_runtime *rtd)
{
	struct mca_cluster *cl = mca_dai_to_cluster(snd_soc_rtd_to_cpu(rtd, 0));
	unsigned int i;

	if (rtd->dai_link->no_pcm)
		return 0;

	for_each_pcm_streams(i) {
		struct snd_pcm_substream *substream =
			rtd->pcm->streams[i].substream;
		struct dma_chan *chan;
		int type, ret;

		if (!substream)
			continue;

		chan = mca_request_dma_channel(cl, i);
		if (IS_ERR_OR_NULL(chan)) {
			if (chan && PTR_ERR(chan) == -EPROBE_DEFER)
				return PTR_ERR(chan);

			dev_err(component->dev, "unable to obtain DMA channel (stream %d cluster %d): %pe\n",
				i, cl->no, chan);

			if (!chan)
				return -EINVAL;
			return PTR_ERR(chan);
		}

		/*
		 * Capture is read by the CPU: cacheable, synced in mca_pointer().
		 * Allocated at hw_params to the buffer's own size, as ALSA syncs
		 * the whole allocation on every read.
		 */
		type = i == SNDRV_PCM_STREAM_CAPTURE ? SNDRV_DMA_TYPE_NONCOHERENT :
						       SNDRV_DMA_TYPE_DEV_IRAM;
		ret = snd_pcm_set_managed_buffer(substream, type, chan->device->dev,
						 0, SIZE_MAX);
		dma_release_channel(chan);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct snd_soc_component_driver mca_component = {
	.name = "apple-mca",
	.open = mca_pcm_open,
	.close = mca_close,
	.hw_params = mca_hw_params,
	.prepare = mca_pcm_prepare,
	.trigger = mca_trigger,
	.sync_stop = mca_sync_stop,
	.pointer = mca_pointer,
	.pcm_new = mca_pcm_new,
};

static struct device *mca_pd_attach_by_id(struct device *dev, unsigned int id)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_pd_attach_by_id, dev, id);
#endif
	return dev_pm_domain_attach_by_id(dev, id);
}

static void mca_pd_detach(struct device *dev, bool power_off)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_pd_detach, dev, power_off);
#endif
	dev_pm_domain_detach(dev, power_off);
}

static int mca_reset_control_reset(struct reset_control *rstc)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_reset_control_reset, rstc);
#endif
	return reset_control_reset(rstc);
}

static int mca_reset_control_rearm(struct reset_control *rstc)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_reset_control_rearm, rstc);
#endif
	return reset_control_rearm(rstc);
}

static void apple_mca_release(struct mca_data *mca)
{
	int i;

	for (i = 0; i < mca->nclusters; i++) {
		struct mca_cluster *cl = &mca->clusters[i];

		if (!IS_ERR_OR_NULL(cl->clk_parent))
			clk_put(cl->clk_parent);

		if (!IS_ERR_OR_NULL(cl->pd_dev))
			mca_pd_detach(cl->pd_dev, true);
	}

	if (mca->pd_link) {
		device_link_del(mca->pd_link);
		mca->pd_link = NULL;
	}

	if (!IS_ERR_OR_NULL(mca->pd_dev)) {
		pm_runtime_dont_use_autosuspend(mca->pd_dev);
		pm_runtime_barrier(mca->pd_dev);
		mca_pd_detach(mca->pd_dev, true);
		mca->pd_dev = NULL;
	}

	mca_reset_control_rearm(mca->rstc);
}

static int apple_mca_attach_base_pd_and_reset(struct mca_data *mca)
{
	int ret;

	mca->pd_dev = mca_pd_attach_by_id(mca->dev, 0);
	if (IS_ERR(mca->pd_dev)) {
		ret = PTR_ERR(mca->pd_dev);
		/* Prevent an unbalanced reset rearm */
		mca->rstc = NULL;
		return ret;
	}

	/*
	 * Keep an ordering-only link to the base audio_p domain so system
	 * sleep preserves suspend_late/resume_early ordering without letting
	 * ASoC's component runtime PM pin audio_p while streams are parked.
	 */
	mca->pd_link = device_link_add(mca->dev, mca->pd_dev,
				       DL_FLAG_STATELESS);
	if (!mca->pd_link) {
		/* Prevent an unbalanced reset rearm */
		mca->rstc = NULL;
		return -EINVAL;
	}

	pm_runtime_set_autosuspend_delay(mca->pd_dev, 200);
	pm_runtime_use_autosuspend(mca->pd_dev);

	ret = mca_base_pd_get(mca);
	if (ret < 0) {
		/* Prevent an unbalanced reset rearm */
		mca->rstc = NULL;
		return ret;
	}

	ret = mca_reset_control_reset(mca->rstc);
	mca_base_pd_put(mca);
	if (ret) {
		/* Prevent an unbalanced reset rearm */
		mca->rstc = NULL;
		return ret;
	}

	return 0;
}

static int apple_mca_probe(struct platform_device *pdev)
{
	struct mca_data *mca;
	struct mca_cluster *clusters;
	struct snd_soc_dai_driver *dai_drivers;
	struct resource *res;
	void __iomem *base;
	int nclusters;
	int ret, i;

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	if (resource_size(res) < CLUSTER_STRIDE)
		return -EINVAL;
	nclusters = (resource_size(res) - CLUSTER_STRIDE) / CLUSTER_STRIDE + 1;
	if (nclusters > BITS_PER_TYPE(clusters[0].consumer_portmask) - 1)
		return -EINVAL;

	mca = devm_kzalloc_flex(&pdev->dev, *mca, clusters, nclusters);
	if (!mca)
		return -ENOMEM;
	mca->dev = &pdev->dev;
	mca->nclusters = nclusters;
	mutex_init(&mca->port_mutex);
	platform_set_drvdata(pdev, mca);
	clusters = mca->clusters;

	mca->switch_base =
		devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(mca->switch_base))
		return PTR_ERR(mca->switch_base);

	mca->rstc = devm_reset_control_get_optional_shared(&pdev->dev, NULL);
	if (IS_ERR(mca->rstc))
		return PTR_ERR(mca->rstc);

	dai_drivers = devm_kzalloc(
		&pdev->dev, sizeof(*dai_drivers) * 2 * nclusters, GFP_KERNEL);
	if (!dai_drivers)
		return -ENOMEM;

	pm_runtime_get_noresume(&pdev->dev);
	pm_runtime_set_active(&pdev->dev);
	pm_runtime_set_autosuspend_delay(&pdev->dev, 200);
	pm_runtime_use_autosuspend(&pdev->dev);
	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret) {
		pm_runtime_dont_use_autosuspend(&pdev->dev);
		pm_runtime_put_noidle(&pdev->dev);
		return ret;
	}

	ret = apple_mca_attach_base_pd_and_reset(mca);
	if (ret)
		goto err_release;

	for (i = 0; i < nclusters; i++) {
		struct mca_cluster *cl = &clusters[i];
		struct snd_soc_dai_driver *fe =
			&dai_drivers[mca->nclusters + i];
		struct snd_soc_dai_driver *be = &dai_drivers[i];

		cl->host = mca;
		cl->no = i;
		cl->base = base + CLUSTER_STRIDE * i;
		cl->port_clk_driver = -1;
		cl->consumer_syncgen_port = -1;
		spin_lock_init(&cl->lock);
		of_property_read_u32_index(pdev->dev.of_node, "apple,rx-delay-bclks",
					   i, &cl->rx_delay);
		if (cl->rx_delay > 1) {
			dev_warn(&pdev->dev, "port %d: RX delay %u not supported, using 0\n",
				 i, cl->rx_delay);
			cl->rx_delay = 0;
		}
		cl->clk_parent = of_clk_get(pdev->dev.of_node, i);
		if (IS_ERR(cl->clk_parent)) {
			dev_err(&pdev->dev, "unable to obtain clock %d: %ld\n",
				i, PTR_ERR(cl->clk_parent));
			ret = PTR_ERR(cl->clk_parent);
			goto err_release;
		}
		cl->pd_dev = dev_pm_domain_attach_by_id(&pdev->dev, i + 1);
		if (IS_ERR(cl->pd_dev)) {
			dev_err(&pdev->dev,
				"unable to obtain cluster %d PD: %ld\n", i,
				PTR_ERR(cl->pd_dev));
			ret = PTR_ERR(cl->pd_dev);
			goto err_release;
		}

		fe->id = i;
		fe->name =
			devm_kasprintf(&pdev->dev, GFP_KERNEL, "mca-pcm-%d", i);
		if (!fe->name) {
			ret = -ENOMEM;
			goto err_release;
		}
		fe->ops = &mca_fe_ops;
		fe->playback.channels_min = 1;
		fe->playback.channels_max = 32;
		fe->playback.rates = SNDRV_PCM_RATE_8000_192000;
		fe->playback.formats = APPLE_MCA_FMTBITS;
		fe->capture.channels_min = 1;
		fe->capture.channels_max = 32;
		fe->capture.rates = SNDRV_PCM_RATE_8000_192000;
		fe->capture.formats = APPLE_MCA_FMTBITS;
		fe->symmetric_rate = 1;

		fe->playback.stream_name =
			devm_kasprintf(&pdev->dev, GFP_KERNEL, "PCM%d TX", i);
		fe->capture.stream_name =
			devm_kasprintf(&pdev->dev, GFP_KERNEL, "PCM%d RX", i);

		if (!fe->playback.stream_name || !fe->capture.stream_name) {
			ret = -ENOMEM;
			goto err_release;
		}

		be->id = i + nclusters;
		be->name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "mca-i2s-%d", i);
		if (!be->name) {
			ret = -ENOMEM;
			goto err_release;
		}
		be->ops = &mca_be_ops;
		be->playback.channels_min = 1;
		be->playback.channels_max = 32;
		be->playback.rates = SNDRV_PCM_RATE_8000_192000;
		be->playback.formats = APPLE_MCA_FMTBITS;
		be->capture.channels_min = 1;
		be->capture.channels_max = 32;
		be->capture.rates = SNDRV_PCM_RATE_8000_192000;
		be->capture.formats = APPLE_MCA_FMTBITS;

		be->playback.stream_name =
			devm_kasprintf(&pdev->dev, GFP_KERNEL, "I2S%d TX", i);
		be->capture.stream_name =
			devm_kasprintf(&pdev->dev, GFP_KERNEL, "I2S%d RX", i);
		if (!be->playback.stream_name || !be->capture.stream_name) {
			ret = -ENOMEM;
			goto err_release;
		}
	}

	ret = snd_soc_register_component(&pdev->dev, &mca_component,
					 dai_drivers, nclusters * 2);
	if (ret) {
		dev_err(&pdev->dev, "unable to register ASoC component: %d\n",
			ret);
		goto err_release;
	}

	device_enable_async_suspend(&pdev->dev);
	pm_runtime_mark_last_busy(&pdev->dev);
	pm_runtime_put_autosuspend(&pdev->dev);

	return 0;

err_release:
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	apple_mca_release(mca);
	pm_runtime_put_noidle(&pdev->dev);
	return ret;
}

static void apple_mca_remove(struct platform_device *pdev)
{
	struct mca_data *mca = platform_get_drvdata(pdev);

	snd_soc_unregister_component(&pdev->dev);
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_barrier(&pdev->dev);
	apple_mca_release(mca);
}

static const struct of_device_id apple_mca_of_match[] = {
	{ .compatible = "apple,t8103-mca", },
	{ .compatible = "apple,mca", },
	{}
};
MODULE_DEVICE_TABLE(of, apple_mca_of_match);

/*
 * hw_params, startup and prepare are the only places a stream's cluster, serdes, port and
 * DMA adapter setup is written; an open stream (speakersafetyd keeps the sense capture open)
 * keeps it across a sleep. Switchable audio power domains (ps_audio_p and ps_mca*) may be
 * powered down by genpd across s2idle, aborted S2R, hibernation freeze/thaw, and poweroff/
 * restore, wiping the MCA registers, or kept powered when a parent domain stays on. Save
 * every active cluster's registers after ASoC has suspended the streams and restore them
 * before anything resumes them: disable serdes, syncgen, and MCLK first (writing
 * REG_SYNCGEN_HI_PERIOD while SYNCGEN_STATUS_EN is still set stalls the MCA bus on T8103
 * when power stayed on), then write the configuration and port routing, and re-enable last.
 * The NCO channels feeding the clusters come back in their own resume_early, which runs
 * first (probe order).
 */
static const u16 mca_saved_regs[] = {
	/* configuration */
	REG_MCLK_CONF, REG_SYNCGEN_HI_PERIOD, REG_SYNCGEN_LO_PERIOD, REG_SYNCGEN_MCLK_SEL,
	CLUSTER_RXA_OFF + 0x4, CLUSTER_RXA_OFF + 0x8, CLUSTER_RXA_OFF + 0xc,
	CLUSTER_RXA_OFF + 0x10, CLUSTER_RXA_OFF + 0x14, CLUSTER_RXA_OFF + 0x18,
	CLUSTER_TXA_OFF + 0x4, CLUSTER_TXA_OFF + 0x8, CLUSTER_TXA_OFF + 0xc,
	CLUSTER_TXA_OFF + 0x10, CLUSTER_TXA_OFF + 0x14, CLUSTER_TXA_OFF + 0x18,
	CLUSTER_RXB_OFF + 0x4, CLUSTER_RXB_OFF + 0x8, CLUSTER_RXB_OFF + 0xc,
	CLUSTER_RXB_OFF + 0x10, CLUSTER_RXB_OFF + 0x14, CLUSTER_RXB_OFF + 0x18,
	CLUSTER_TXB_OFF + 0x4, CLUSTER_TXB_OFF + 0x8, CLUSTER_TXB_OFF + 0xc,
	CLUSTER_TXB_OFF + 0x10, CLUSTER_TXB_OFF + 0x14, CLUSTER_TXB_OFF + 0x18,
	REG_INTMASK,
	/* routing, then the enables */
	REG_PORT_CLOCK_SEL, REG_PORT_DATA_SEL, REG_PORT_ENABLES,
};

static_assert(ARRAY_SIZE(mca_saved_regs) <= 32);

/* After the list above: the clock enable, the sync generator, each serdes unit's status. */
static const u16 mca_saved_status[] = {
	REG_STATUS, REG_SYNCGEN_STATUS,
	CLUSTER_RXA_OFF, CLUSTER_TXA_OFF, CLUSTER_RXB_OFF, CLUSTER_TXB_OFF,
};

static_assert(ARRAY_SIZE(mca_saved_status) == 6);

/* Port words, the only ones a back end writes (startup), on a block its front end powers. */
static const u16 mca_saved_port[] = { REG_PORT_CLOCK_SEL, REG_PORT_DATA_SEL, REG_PORT_ENABLES };

/*
 * 2: a front end holding its cluster's power domain (pd_link: clocks or sync generator on),
 * every register the driver writes there including status registers.
 * 3: a front end configured by hw_params() (SETUP state) whose cluster power domain is off,
 * configuration and DMA adapter registers without touching mca_saved_status.
 * 1: a back end in use without an active or configured front end, only its port words.
 * 0: neither.
 */
static u8 mca_cluster_saved_kind(struct mca_cluster *cl)
{
	if (cl->pd_link || cl->syncgen_in_use)
		return 2;
	if (cl->fe_hw_params_in_use)
		return 3;
	if (cl->clocks_in_use[SNDRV_PCM_STREAM_PLAYBACK] ||
	    cl->clocks_in_use[SNDRV_PCM_STREAM_CAPTURE] ||
	    cl->port_clk_started[SNDRV_PCM_STREAM_PLAYBACK] ||
	    cl->port_clk_started[SNDRV_PCM_STREAM_CAPTURE] ||
	    cl->port_data_started)
		return 1;
	return 0;
}

static int apple_mca_save(struct device *dev)
{
	struct mca_data *mca = dev_get_drvdata(dev);
	int i, j, n = 0;

	if (mca_base_pd_suspended(mca))
		return 0;

	for (i = 0; i < mca->nclusters; i++) {
		struct mca_cluster *cl = &mca->clusters[i];

		cl->saved_kind = mca_cluster_saved_kind(cl);
		if (!cl->saved_kind)
			continue;
		n++;
		if (cl->saved_kind == 1) {
			for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
				cl->saved_port[j] = readl_relaxed(cl->base + mca_saved_port[j]);
			continue;
		}
		for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
			cl->saved[j] = readl_relaxed(cl->base + mca_saved_regs[j]);
		if (cl->saved_kind == 2)
			for (j = 0; j < ARRAY_SIZE(mca_saved_status); j++)
				cl->saved_status[j] = readl_relaxed(cl->base + mca_saved_status[j]);
		cl->saved_dma[0] = readl_relaxed(mca->switch_base + REG_DMA_ADAPTER_A(cl->no));
		cl->saved_dma[1] = readl_relaxed(mca->switch_base + REG_DMA_ADAPTER_B(cl->no));
	}
	if (n)
		dev_info(dev, "%d cluster(s) in use: registers saved for the sleep\n", n);

	return 0;
}

static void mca_restore_writel(u32 val, void __iomem *addr)
{
#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
	KUNIT_STATIC_STUB_REDIRECT(mca_restore_writel, val, addr);
#endif
	writel_relaxed(val, addr);
}

static int apple_mca_restore(struct device *dev)
{
	struct mca_data *mca = dev_get_drvdata(dev);
	int i, j, n = 0;

	if (mca_base_pd_suspended(mca))
		return 0;

	for (i = 0; i < mca->nclusters; i++) {
		struct mca_cluster *cl = &mca->clusters[i];
		const u32 *st = cl->saved_status;
		u8 kind = cl->saved_kind;

		if (!kind)
			continue;
		n++;
		if (kind == 1)
			continue;	/* after every front end, below */
		if (kind == 2) {
			/*
			 * Hold serdes, syncgen, and MCLK disabled before writing
			 * configuration registers; when power stayed on across sleep,
			 * writing REG_SYNCGEN_HI_PERIOD with SYNCGEN_STATUS_EN set
			 * stalls the bus on T8103.
			 */
			for (j = 2; j < ARRAY_SIZE(mca_saved_status); j++)
				mca_restore_writel(st[j] & ~SERDES_STATUS_EN,
						   cl->base + mca_saved_status[j]);
			mca_restore_writel(st[1] & ~SYNCGEN_STATUS_EN,
					   cl->base + REG_SYNCGEN_STATUS);
			mca_restore_writel(st[0] & ~STATUS_MCLK_EN,
					   cl->base + REG_STATUS);
		}
		mca_restore_writel(cl->saved_dma[0],
				   mca->switch_base + REG_DMA_ADAPTER_A(cl->no));
		mca_restore_writel(cl->saved_dma[1],
				   mca->switch_base + REG_DMA_ADAPTER_B(cl->no));
		for (j = 0; j < ARRAY_SIZE(mca_saved_regs); j++)
			mca_restore_writel(cl->saved[j],
					   cl->base + mca_saved_regs[j]);
		if (kind == 2) {
			mca_restore_writel(st[1], cl->base + REG_SYNCGEN_STATUS);
			mca_restore_writel(st[0], cl->base + REG_STATUS);
			for (j = 2; j < ARRAY_SIZE(mca_saved_status); j++)
				if (st[j] & SERDES_STATUS_EN)
					mca_restore_writel(st[j],
							   cl->base + mca_saved_status[j]);
		}
	}
	/* The back ends' ports, once the front ends driving them are back. */
	for (i = 0; i < mca->nclusters; i++) {
		struct mca_cluster *cl = &mca->clusters[i];

		if (cl->saved_kind == 1)
			for (j = 0; j < ARRAY_SIZE(mca_saved_port); j++)
				mca_restore_writel(cl->saved_port[j],
						   cl->base + mca_saved_port[j]);
		cl->saved_kind = 0;
	}
	if (n)
		dev_info(dev, "%d cluster(s) in use: registers back after the sleep\n", n);

	return 0;
}

static const struct dev_pm_ops apple_mca_pm_ops = {
	LATE_SYSTEM_SLEEP_PM_OPS(apple_mca_save, apple_mca_restore)
};

static struct platform_driver apple_mca_driver = {
	.driver = {
		.name = "apple-mca",
		.of_match_table = apple_mca_of_match,
		.pm = pm_sleep_ptr(&apple_mca_pm_ops),
	},
	.probe = apple_mca_probe,
	.remove = apple_mca_remove,
};
module_platform_driver(apple_mca_driver);

MODULE_AUTHOR("Martin Povišer <povik+lin@cutebit.org>");
MODULE_DESCRIPTION("ASoC Apple MCA driver");
MODULE_LICENSE("GPL");

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
#include "mca-test.h"
#endif
