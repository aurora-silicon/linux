// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by audio.c: a Terminate's link release ends only the link of the
 * instance it is for, a stopped stereo link is held between streams, and a
 * system sleep suspends the stream and releases the link.
 * The production link lifecycle runs; the audio service's answer to which
 * instance the link is on, its link calls and the DMA channel are stubbed.
 */
#include <kunit/device.h>
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

struct dcpaud_link_test {
	bool link_on;
	bool link_live;
	/* The error removing the idle transfer returns */
	int idle_remove_err;
	u64 asked;
	unsigned int completes;
	unsigned int stops;
	struct dma_device dma;
	struct dma_chan channel;
	struct dma_async_tx_descriptor desc;
	char sequence[16];
	unsigned int nsequence;
	/* A link call that fails, and that it does */
	bool fail;
	enum dcp_audio_link fail_op;
};

static struct dcpaud_link_test *dcpaud_link_current;

static void dcpaud_link_record(char step)
{
	struct dcpaud_link_test *t = dcpaud_link_current;

	if (t->nsequence < sizeof(t->sequence) - 1)
		t->sequence[t->nsequence++] = step;
}

static bool dcpaud_link_test_live(struct device *dev)
{
	return dcpaud_link_current->link_live;
}

static int dcpaud_link_test_terminate(struct dma_chan *chan)
{
	dcpaud_link_record('X');
	return 0;
}

/* G the channel configured; the silence as its idle transfer: I set, i removed */
static int dcpaud_link_test_config(struct dma_chan *chan, struct dma_slave_config *config)
{
	const struct apple_sio_idle *idle = config->peripheral_config;

	if (!idle) {
		dcpaud_link_record('G');
		return 0;
	}
	if (config->peripheral_size != sizeof(*idle))
		return -EINVAL;
	dcpaud_link_record(idle->len ? 'I' : 'i');
	return idle->len ? 0 : dcpaud_link_current->idle_remove_err;
}

static dma_cookie_t dcpaud_link_test_submit(struct dma_async_tx_descriptor *tx)
{
	return 1;
}

static struct dma_async_tx_descriptor *
dcpaud_link_test_prep(struct dma_chan *chan, dma_addr_t buf, size_t len, size_t period,
		      enum dma_transfer_direction dir, unsigned long flags)
{
	struct dcpaud_link_test *t = dcpaud_link_current;

	dcpaud_link_record('Q');
	t->desc.chan = chan;
	t->desc.tx_submit = dcpaud_link_test_submit;
	return &t->desc;
}

static void dcpaud_link_test_issue(struct dma_chan *chan)
{
}

static void dcpaud_link_test_drain(struct dma_chan *chan)
{
	dcpaud_link_record('D');
}

static enum dma_status dcpaud_link_test_status(struct dma_chan *chan,
					      dma_cookie_t cookie, struct dma_tx_state *state)
{
	return DMA_COMPLETE;
}

static bool dcpaud_link_test_on(struct device *dev, u64 gen)
{
	dcpaud_link_current->asked = gen;
	return dcpaud_link_current->link_on;
}

static int dcpaud_link_test_call(struct device *dev, enum dcp_audio_link op,
				 const struct dcp_sound_cookie *cookie)
{
	int ret = dcpaud_link_current->fail && dcpaud_link_current->fail_op == op ? -EIO : 0;

	if (op == DCP_AUDIO_LINK_COMPLETE) {
		dcpaud_link_current->completes++;
		dcpaud_link_record('C');
	} else if (op == DCP_AUDIO_LINK_STOP) {
		dcpaud_link_current->stops++;
		dcpaud_link_record('S');
	} else if (op == DCP_AUDIO_LINK_PREPARE) {
		dcpaud_link_record('P');
	} else if (op == DCP_AUDIO_LINK_START) {
		dcpaud_link_record('T');
	} else if (op == DCP_AUDIO_LINK_DID_START) {
		dcpaud_link_record('d');
	} else if (op == DCP_AUDIO_LINK_WILL_STOP) {
		dcpaud_link_record('w');
	}
	return ret;
}

static struct dcp_audio *dcpaud_link_setup(struct kunit *test, struct platform_device **pdev)
{
	struct dcpaud_link_test *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	struct dcp_audio *dcpaud = kunit_kzalloc(test, sizeof(*dcpaud), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_NOT_NULL(test, dcpaud);
	*pdev = kunit_platform_device_alloc(test, "dcpaud-link", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, *pdev);
	platform_set_drvdata(*pdev, dcpaud);
	dcpaud->dev = &(*pdev)->dev;
	dcpaud->dcp_dev = &(*pdev)->dev;
	dcpaud->native_link = true;
	mutex_init(&dcpaud->data_lock);
	mutex_init(&dcpaud->link_lock);
	dcpaud_link_current = t;
	t->link_live = true;
	t->channel.device = &t->dma;
	t->dma.device_terminate_all = dcpaud_link_test_terminate;
	t->dma.device_synchronize = dcpaud_link_test_drain;
	t->dma.device_tx_status = dcpaud_link_test_status;
	t->dma.device_prep_dma_cyclic = dcpaud_link_test_prep;
	t->dma.device_issue_pending = dcpaud_link_test_issue;
	t->dma.device_config = dcpaud_link_test_config;
	kunit_activate_static_stub(test, dcp_audiosrv_link_on, dcpaud_link_test_on);
	kunit_activate_static_stub(test, dcp_audiosrv_link_live, dcpaud_link_test_live);
	kunit_activate_static_stub(test, dcp_audiosrv_link, dcpaud_link_test_call);
	return dcpaud;
}

static void dcpaud_link_release_instance(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *dcpaud = dcpaud_link_setup(test, &pdev);
	u64 gen = 7;

	/* The link is on another instance: left as it is */
	dcpaud->link_prepared = true;
	dcpaud->link_started = true;
	dcpaud_release_link(pdev, &gen);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->asked, 7ULL);
	KUNIT_EXPECT_TRUE(test, dcpaud->link_prepared);
	KUNIT_EXPECT_TRUE(test, dcpaud->link_started);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->stops + dcpaud_link_current->completes, 0U);

	/* On the instance asked for: stopped and completed */
	dcpaud_link_current->link_on = true;
	dcpaud_release_link(pdev, &gen);
	KUNIT_EXPECT_FALSE(test, dcpaud->link_prepared);
	KUNIT_EXPECT_FALSE(test, dcpaud->link_started);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->stops, 1U);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->completes, 1U);

	/* Without an instance (the display's own power-off): whichever link */
	dcpaud_link_current->link_on = false;
	dcpaud->link_prepared = true;
	dcpaud_release_link(pdev, NULL);
	KUNIT_EXPECT_FALSE(test, dcpaud->link_prepared);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->completes, 2U);
}

static void dcpaud_link_test_close(void *data)
{
	snd_dmaengine_pcm_close(data);
}

static struct snd_pcm_substream *dcpaud_link_test_open(struct kunit *test,
						     struct dcp_audio *dcpaud)
{
	struct snd_card *card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	struct dcpaud_card *cpriv = kunit_kzalloc(test, sizeof(*cpriv), GFP_KERNEL);
	struct snd_pcm_substream *sub = kunit_kzalloc(test, sizeof(*sub), GFP_KERNEL);
	struct snd_pcm_runtime *runtime = kunit_kzalloc(test, sizeof(*runtime), GFP_KERNEL);
	struct snd_pcm *pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, card);
	KUNIT_ASSERT_NOT_NULL(test, cpriv);
	KUNIT_ASSERT_NOT_NULL(test, sub);
	KUNIT_ASSERT_NOT_NULL(test, runtime);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	device_initialize(&card->card_dev);
	card->private_data = cpriv;
	cpriv->dcpaud = dcpaud;
	cpriv->dcp_dev = dcpaud->dcp_dev;
	cpriv->substream = sub;
	mutex_init(&cpriv->runtime_lock);
	INIT_DELAYED_WORK(&cpriv->void_work, dcpaud_void_work);
	pcm->card = card;
	pcm->private_data = dcpaud;
	pcm->nonatomic = true;
	sub->pcm = pcm;
	sub->runtime = runtime;
	KUNIT_ASSERT_EQ(test, snd_dmaengine_pcm_open(sub, &dcpaud_link_current->channel), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcpaud_link_test_close, sub), 0);
	return sub;
}

static void dcpaud_disconnect_sync_completes_live_owner(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	/* Disconnect cleared connected; the deferred owner release has not run. */
	audio->connected = false;
	audio->link_prepared = true;
	audio->link_started = true;
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "DwSC");
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	dcpaud_release_link(pdev, NULL);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->stops, 1U);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->completes, 1U);
}

static void dcpaud_gone_service_drops_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	audio->link_prepared = true;
	audio->link_started = true;
	dcpaud_link_current->link_live = false;
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "D");
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
}

/* A stream stopped by STOP with its DMA playing on, on the PCM's channel */
static void dcpaud_link_test_held_stop(struct kunit *test, struct dcp_audio *audio)
{
	audio->chan = &dcpaud_link_current->channel;
	audio->silence = kunit_kzalloc(test, DCPAUD_SILENCE_BYTES, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, audio->silence);
	audio->link_prepared = true;
	audio->link_started = true;
	audio->dma_cleared = true;
	/* The stream's PM reference, carried by the cleared DMA */
	pm_runtime_get_noresume(audio->dev);
}

static void dcpaud_stop_holds_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	dcpaud_link_test_held_stop(test, audio);
	/* The silence set first, the stream's DMA ends into it; no link call */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "IXD");
	KUNIT_EXPECT_TRUE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_TRUE(test, audio->link_started);

	KUNIT_ASSERT_EQ(test, dcp_pcm_native_hw_free(sub), 0);
	KUNIT_EXPECT_TRUE(test, audio->link_prepared);
	KUNIT_EXPECT_EQ(test, dcpaud_link_current->stops + dcpaud_link_current->completes, 0U);

	/* The display goes off: the silence ends, then the link */
	dcpaud_release_link(pdev, NULL);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "IXDiDwSC");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	/* The stream's reference went with the silence */
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_stuck_silence_keeps_pm(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	dcpaud_link_test_held_stop(test, audio);
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_hw_free(sub), 0);

	/* The channel cannot be confirmed stopped: it may still read the silence */
	dcpaud_link_current->idle_remove_err = -EIO;
	dcpaud_release_link(pdev, NULL);
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_TRUE(test, audio->idle_pm);
	/* The stream's reference stays with the silence */
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);

	/* Removed later, it gives the reference back */
	dcpaud_link_current->idle_remove_err = 0;
	scoped_guard(mutex, &audio->link_lock)
		KUNIT_EXPECT_EQ(test, dcpaud_idle(audio, false), 0);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_FALSE(test, audio->idle_pm);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_held_stop_without_service(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	dcpaud_link_test_held_stop(test, audio);
	dcpaud_link_current->link_live = false;
	/* No service to hold it for: the DMA ends and the link is dropped */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "XD");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

/* A held link and its silence, and a prepared stream to start on it */
static struct snd_pcm_substream *dcpaud_link_test_held(struct kunit *test, struct dcp_audio *audio)
{
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	mutex_init(&audio->data_lock);
	audio->connected = true;
	audio->chan = &dcpaud_link_current->channel;
	audio->link_prepared = true;
	audio->link_started = true;
	audio->silence_running = true;
	audio->idle_set = true;
	/* The held link's PM reference, then the stream's from its START */
	pm_runtime_get_noresume(audio->dev);
	pm_runtime_get_noresume(audio->dev);
	sub->runtime->frame_bits = 64;
	sub->runtime->buffer_size = 8192;
	sub->runtime->period_size = 512;
	return sub;
}

static void dcpaud_start_on_held_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_held(test, audio);

	/* Its element: the stream's DMA follows the silence, no link call */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "Q");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_start_replaces_held_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_held(test, audio);
	struct dcpaud_card *cpriv = dcpaud_substream_card(sub);

	/* Another element: the held link ends, the stream's is configured, prepared and started */
	memset(&audio->link_cookie, 1, sizeof(audio->link_cookie));
	memset(&cpriv->selected_cookie, 2, sizeof(cpriv->selected_cookie));
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "iwSCGPQTd");
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_EQ(test, memcmp(&audio->link_cookie, &cpriv->selected_cookie,
				     sizeof(audio->link_cookie)), 0);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_start_after_held_link_went(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_held(test, audio);

	/* The held link's service went (unplug): the stream gets a link of its own */
	dcpaud_link_current->link_live = false;
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "iGPQTd");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	pm_runtime_put_noidle(audio->dev);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_failed_start_keeps_held_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_held(test, audio);

	/* Unplugged before the swap: START fails, its STOP leaves the silence */
	audio->connected = false;
	sub->runtime->channels = 2;
	sub->runtime->dma_area = kunit_kzalloc(test, 64, GFP_KERNEL);
	sub->runtime->dma_bytes = 64;
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), -ENXIO);
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_trigger(sub, SNDRV_PCM_TRIGGER_STOP), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
	KUNIT_EXPECT_FALSE(test, audio->dma_cleared);
	KUNIT_EXPECT_TRUE(test, audio->silence_running);
	/* Only the held silence's reference is left */
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_link_test_cancel_void(void *data)
{
	struct dcpaud_card *cpriv = data;

	cpriv->void_running = false;
	cancel_delayed_work_sync(&cpriv->void_work);
}

/* A stream opened without a sink; its period is too long to elapse in a test */
static struct snd_pcm_substream *dcpaud_link_test_void(struct kunit *test,
						       struct dcp_audio *audio)
{
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);
	struct dcpaud_card *cpriv = dcpaud_substream_card(sub);

	cpriv->open_unplugged = true;
	sub->runtime->rate = 48000;
	sub->runtime->channels = 2;
	sub->runtime->period_size = 480000;
	sub->runtime->buffer_size = 960000;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dcpaud_link_test_cancel_void,
							cpriv), 0);
	return sub;
}

static void dcpaud_void_stream_runs(struct kunit *test)
{
	static const int stops[] = { SNDRV_PCM_TRIGGER_STOP, SNDRV_PCM_TRIGGER_SUSPEND };
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_void(test, audio);
	struct dcpaud_card *cpriv = dcpaud_substream_card(sub);
	unsigned int i;

	/* On the clock: no DMA, no link call, no PM reference */
	for (i = 0; i < ARRAY_SIZE(stops); i++) {
		KUNIT_ASSERT_EQ(test, dcp_pcm_native_prepare(sub), 0);
		KUNIT_ASSERT_EQ(test, dcp_pcm_native_trigger(sub, SNDRV_PCM_TRIGGER_START), 0);
		KUNIT_EXPECT_TRUE(test, cpriv->void_running);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&cpriv->void_work));
		KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);

		KUNIT_ASSERT_EQ(test, dcp_pcm_native_trigger(sub, stops[i]), 0);
		KUNIT_EXPECT_FALSE(test, cpriv->void_running);
		KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
		KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&cpriv->void_work));
	}
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
}

static void dcpaud_void_stream_keeps_held_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_void(test, audio);

	KUNIT_ASSERT_EQ(test, dcp_pcm_native_trigger(sub, SNDRV_PCM_TRIGGER_START), 0);
	/* A sink attached meanwhile got its link held, see dcpaud_before_modeset() */
	audio->connected = true;
	audio->chan = &dcpaud_link_current->channel;
	audio->link_prepared = true;
	audio->link_started = true;
	audio->silence_running = true;
	audio->idle_set = true;
	pm_runtime_get_noresume(audio->dev);

	KUNIT_EXPECT_EQ(test, dcp_pcm_native_trigger(sub, SNDRV_PCM_TRIGGER_STOP), 0);
	KUNIT_EXPECT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
	KUNIT_EXPECT_TRUE(test, audio->link_prepared);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	KUNIT_EXPECT_TRUE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_close_keeps_held_silence(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_card *card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	struct dcpaud_card *cpriv = kunit_kzalloc(test, sizeof(*cpriv), GFP_KERNEL);
	struct snd_pcm_substream *sub = kunit_kzalloc(test, sizeof(*sub), GFP_KERNEL);
	struct snd_pcm_runtime *runtime = kunit_kzalloc(test, sizeof(*runtime), GFP_KERNEL);
	struct snd_pcm *pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, card);
	KUNIT_ASSERT_NOT_NULL(test, cpriv);
	KUNIT_ASSERT_NOT_NULL(test, sub);
	KUNIT_ASSERT_NOT_NULL(test, runtime);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	device_initialize(&card->card_dev);
	card->private_data = cpriv;
	cpriv->dcpaud = audio;
	cpriv->dcp_dev = audio->dcp_dev;
	cpriv->substream = sub;
	mutex_init(&cpriv->runtime_lock);
	cpriv->runtime_live = true;
	INIT_DELAYED_WORK(&cpriv->void_work, dcpaud_void_work);
	pcm->card = card;
	pcm->private_data = audio;
	pcm->nonatomic = true;
	sub->pcm = pcm;
	sub->runtime = runtime;
	KUNIT_ASSERT_EQ(test, snd_dmaengine_pcm_open(sub, &dcpaud_link_current->channel), 0);
	audio->chan = &dcpaud_link_current->channel;
	audio->link_prepared = true;
	audio->link_started = true;
	audio->silence_running = true;
	audio->idle_set = true;
	pm_runtime_get_noresume(audio->dev);

	/* The PCM's terminate leaves the idle silence: nothing queued, no link call */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_close(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "XD");
	KUNIT_EXPECT_TRUE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);
	pm_runtime_put_noidle(audio->dev);
}

/* The connection's link, held before any stream: as one a stream left */
static void dcpaud_link_test_channel(struct kunit *test, struct dcp_audio *audio)
{
	audio->chan = &dcpaud_link_current->channel;
	audio->silence = kunit_kzalloc(test, DCPAUD_SILENCE_BYTES, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, audio->silence);
}

static void dcpaud_hold_link_at_connection(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);
	struct dcpaud_card *cpriv = dcpaud_substream_card(sub);
	int ret;

	dcpaud_link_test_channel(test, audio);
	/* Configured, prepared, silence first, started, then the started notification */
	scoped_guard(mutex, &audio->link_lock)
		ret = dcpaud_hold_link_locked(audio, &cpriv->selected_cookie);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPITd");
	KUNIT_EXPECT_TRUE(test, audio->link_prepared);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	KUNIT_EXPECT_TRUE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->idle_set);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);

	/* The first stream of that element follows the held link: no link call */
	mutex_init(&audio->data_lock);
	audio->connected = true;
	sub->runtime->frame_bits = 64;
	sub->runtime->buffer_size = 8192;
	sub->runtime->period_size = 512;
	pm_runtime_get_noresume(audio->dev);
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPITdQ");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	/* The held link's reference passed to the stream */
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 1);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_hold_link_start_fails(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct dcp_sound_cookie cookie = { };
	int ret;

	dcpaud_link_test_channel(test, audio);
	dcpaud_link_current->fail = true;
	dcpaud_link_current->fail_op = DCP_AUDIO_LINK_START;
	scoped_guard(mutex, &audio->link_lock)
		ret = dcpaud_hold_link_locked(audio, &cookie);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	/* The silence goes, the prepared link is completed: nothing is left held */
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPITiC");
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_hold_link_did_start_fails(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct dcp_sound_cookie cookie = { };
	int ret;

	dcpaud_link_test_channel(test, audio);
	dcpaud_link_current->fail = true;
	dcpaud_link_current->fail_op = DCP_AUDIO_LINK_DID_START;
	scoped_guard(mutex, &audio->link_lock)
		ret = dcpaud_hold_link_locked(audio, &cookie);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	/* Started: stopped first, then as above */
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPITdSiC");
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_hold_link_needs_channel(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct dcp_sound_cookie cookie = { };
	int ret;

	/* No DMA channel or silence yet: nothing is sent */
	scoped_guard(mutex, &audio->link_lock)
		ret = dcpaud_hold_link_locked(audio, &cookie);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_hold_link_needs_power(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct dcp_sound_cookie cookie = { };
	int ret;

	/*
	 * Runtime PM enabled at bind and off now (a system sleep in progress):
	 * the device's domain cannot be powered, so no link is held and
	 * nothing is sent.
	 */
	dcpaud_link_test_channel(test, audio);
	audio->rpm_enabled = true;
	scoped_guard(mutex, &audio->link_lock)
		ret = dcpaud_hold_link_locked(audio, &cookie);
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

/* The PCM core's view of @sub for snd_pcm_suspend_all(): its PCM's only substream */
static void dcpaud_link_test_pcm(struct kunit *test, struct dcp_audio *audio,
				 struct snd_pcm_substream *sub)
{
	struct snd_card *card = sub->pcm->card;
	struct dcpaud_card *cpriv;
	struct snd_pcm_group *group = &sub->self_group;

	if (!card) {
		card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
		cpriv = kunit_kzalloc(test, sizeof(*cpriv), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, card);
		KUNIT_ASSERT_NOT_NULL(test, cpriv);
		device_initialize(&card->card_dev);
		card->private_data = cpriv;
		cpriv->dcpaud = audio;
		cpriv->dcp_dev = audio->dcp_dev;
		mutex_init(&cpriv->runtime_lock);
		INIT_DELAYED_WORK(&cpriv->void_work, dcpaud_void_work);
		sub->pcm->card = card;
	} else {
		cpriv = card->private_data;
		KUNIT_ASSERT_NOT_NULL(test, cpriv);
	}
	spin_lock_init(&group->lock);
	mutex_init(&group->mutex);
	INIT_LIST_HEAD(&group->substreams);
	refcount_set(&group->refs, 1);
	sub->group = group;
	sub->ops = &dcp_native_playback_ops;
	mutex_init(&sub->pcm->open_mutex);
	sub->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream = sub;
	cpriv->substream = sub;
	audio->card = card;
}

/* A running stream on its own link */
static struct snd_pcm_substream *dcpaud_link_test_running(struct kunit *test,
							   struct dcp_audio *audio)
{
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);
	struct snd_pcm_runtime *runtime = sub->runtime;

	runtime->status = kunit_kzalloc(test, sizeof(*runtime->status), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, runtime->status);
	init_waitqueue_head(&runtime->sleep);
	init_waitqueue_head(&runtime->tsleep);
	runtime->state = SNDRV_PCM_STATE_RUNNING;
	runtime->status->state = SNDRV_PCM_STATE_RUNNING;
	dcpaud_link_test_pcm(test, audio, sub);
	audio->chan = &dcpaud_link_current->channel;
	audio->link_prepared = true;
	audio->link_started = true;
	audio->stream_dma = true;
	/* The stream's PM reference from its START */
	pm_runtime_get_noresume(audio->dev);
	return sub;
}

static void dcpaud_sleep_suspends_running_stream(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_running(test, audio);

	/* SUSPEND ends the DMA, sync_stop drains it, then the link stops and completes */
	dcpaud_sleep_quiesce(audio);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "XDwSC");
	KUNIT_EXPECT_EQ(test, (int)sub->runtime->state, (int)SNDRV_PCM_STATE_SUSPENDED);
	KUNIT_EXPECT_FALSE(test, audio->stream_dma);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);

	/* Already suspended: nothing more is sent */
	dcpaud_sleep_quiesce(audio);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "XDwSC");
}

static void dcpaud_sleep_releases_held_link(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = kunit_kzalloc(test, sizeof(*sub), GFP_KERNEL);
	struct snd_pcm *pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, sub);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	/* No stream open: the PCM's substream has no runtime */
	sub->pcm = pcm;
	pcm->nonatomic = true;
	dcpaud_link_test_pcm(test, audio, sub);
	dcpaud_link_test_channel(test, audio);
	audio->link_prepared = true;
	audio->link_started = true;
	audio->silence_running = true;
	audio->idle_set = true;
	pm_runtime_get_noresume(audio->dev);

	/* The silence ends, the channel drains, then the link stops and completes */
	dcpaud_sleep_quiesce(audio);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "iDwSC");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static void dcpaud_sleep_ends_cleared_dma(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	/* Stopped, its DMA still playing the cleared buffer; sync_stop not run yet */
	sub->runtime->status = kunit_kzalloc(test, sizeof(*sub->runtime->status), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sub->runtime->status);
	sub->runtime->state = SNDRV_PCM_STATE_SETUP;
	sub->runtime->stop_operating = true;
	dcpaud_link_test_pcm(test, audio, sub);
	dcpaud_link_test_held_stop(test, audio);
	audio->stream_dma = true;

	/* sync_stop hands over to the silence, which the sleep then releases */
	dcpaud_sleep_quiesce(audio);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "IXDiDwSC");
	KUNIT_EXPECT_FALSE(test, audio->dma_cleared);
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&audio->card->card_dev.kobj.kref), 1U);
}

/*
 * Once dcpaud->card is cleared under data_lock, dcpaud_sleep_quiesce() must
 * not dereference dcpaud->substream even if a stale pointer remained.
 */
static void dcpaud_sleep_skips_when_card_gone(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_running(test, audio);

	audio->card = NULL;
	dcpaud_sleep_quiesce(audio);

	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "");
	KUNIT_EXPECT_EQ(test, (int)sub->runtime->state, (int)SNDRV_PCM_STATE_RUNNING);
	KUNIT_EXPECT_TRUE(test, audio->link_prepared);
	pm_runtime_put_noidle(audio->dev);
}

/* The monitor's ELD, as drm builds it from an EDID with a name: 'QG270 S3' */
static int dcpaud_eld_test_sink(struct device *dev, u8 *eld, size_t size)
{
	static const char name[] = "QG270 S3";

	memset(eld, 0, size);
	eld[DRM_ELD_VER] = DRM_ELD_VER_CEA861D;
	eld[DRM_ELD_CEA_EDID_VER_MNL] = DRM_ELD_CEA_EDID_VER_CEA861BCD |
					 (sizeof(name) - 1);
	eld[DRM_ELD_MANUFACTURER_NAME0] = 0x04;
	eld[DRM_ELD_MANUFACTURER_NAME1] = 0x72;
	memcpy(eld + DRM_ELD_MONITOR_NAME_STRING, name, sizeof(name) - 1);
	return 0;
}

/*
 * A Type-C processor's service connects before its route's EDID is read: the
 * card has the basic fallback. Once the EDID is published, it takes the name.
 */
/* The EDID was cleared (stale route) or is still to be read: no ELD */
static int dcpaud_eld_test_no_edid(struct device *dev, u8 *eld, size_t size)
{
	memset(eld, 0, size);
	return -ENODATA;
}

static void dcpaud_eld_refresh_takes_monitor_name(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *dcpaud = dcpaud_link_setup(test, &pdev);
	u8 eld[DCPAUD_ELD_SIZE];

	mutex_init(&dcpaud->data_lock);
	dcpaud->connected = true;
	kunit_activate_static_stub(test, dcp_audio_sink_eld, dcpaud_eld_test_no_edid);
	dcpaud_build_eld(dcpaud, dcpaud->eld);	/* no EDID yet: fallback */
	KUNIT_EXPECT_EQ(test, drm_eld_mnl(dcpaud->eld), 0);
	KUNIT_EXPECT_EQ(test, drm_eld_sad_count(dcpaud->eld), 1);

	kunit_activate_static_stub(test, dcp_audio_sink_eld, dcpaud_eld_test_sink);
	dcpaud_build_eld(dcpaud, eld);
	KUNIT_EXPECT_TRUE(test, dcpaud_eld_update(dcpaud, eld));
	KUNIT_EXPECT_EQ(test, drm_eld_mnl(dcpaud->eld), 8);
	KUNIT_EXPECT_MEMEQ(test, dcpaud->eld + DRM_ELD_MONITOR_NAME_STRING, "QG270 S3", 8);
	KUNIT_EXPECT_EQ(test, drm_eld_sad_count(dcpaud->eld), 1);
	/* The same ELD again is no change. */
	KUNIT_EXPECT_FALSE(test, dcpaud_eld_update(dcpaud, eld));
}

/* A card without a sink keeps its zero ELD: the jack follows the firmware. */
static void dcpaud_eld_refresh_needs_connection(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *dcpaud = dcpaud_link_setup(test, &pdev);
	u8 eld[DCPAUD_ELD_SIZE];

	mutex_init(&dcpaud->data_lock);
	kunit_activate_static_stub(test, dcp_audio_sink_eld, dcpaud_eld_test_sink);
	dcpaud_build_eld(dcpaud, eld);
	KUNIT_EXPECT_FALSE(test, dcpaud_eld_update(dcpaud, eld));
	KUNIT_EXPECT_EQ(test, dcpaud->eld[DRM_ELD_VER], 0);
}

/* A cleared or unread EDID leaves a connected card's named ELD as it is. */
static void dcpaud_eld_refresh_keeps_name_without_edid(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *dcpaud = dcpaud_link_setup(test, &pdev);

	mutex_init(&dcpaud->data_lock);
	dcpaud->connected = true;
	kunit_activate_static_stub(test, dcp_audio_sink_eld, dcpaud_eld_test_sink);
	KUNIT_EXPECT_TRUE(test, dcpaud_refresh_eld_from_edid(dcpaud));
	KUNIT_EXPECT_EQ(test, drm_eld_mnl(dcpaud->eld), 8);

	kunit_activate_static_stub(test, dcp_audio_sink_eld, dcpaud_eld_test_no_edid);
	KUNIT_EXPECT_FALSE(test, dcpaud_refresh_eld_from_edid(dcpaud));
	KUNIT_EXPECT_EQ(test, drm_eld_mnl(dcpaud->eld), 8);
	KUNIT_EXPECT_MEMEQ(test, dcpaud->eld + DRM_ELD_MONITOR_NAME_STRING, "QG270 S3", 8);
}

/* The sieve holds what the parameters allow only, whatever it held before. */
static void dcpaud_sieve_takes_params_only(struct kunit *test)
{
	struct snd_pcm_hw_params *params = kunit_kzalloc(test, sizeof(*params), GFP_KERNEL);
	struct dcp_sound_format_mask sieve;
	struct snd_interval *i;

	KUNIT_ASSERT_NOT_NULL(test, params);
	snd_mask_set_format(hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT),
			    SNDRV_PCM_FORMAT_S24_LE);
	i = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	i->min = 2;
	i->max = 2;
	i = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	i->min = 48000;
	i->max = 48000;

	memset(&sieve, 0xff, sizeof(sieve));
	dcpaud_fill_fmt_sieve(params, &sieve);
	KUNIT_EXPECT_EQ(test, sieve.rates, snd_pcm_rate_to_rate_bit(48000));
	KUNIT_EXPECT_EQ(test, sieve.nchans, BIT(2));
	KUNIT_EXPECT_EQ(test, sieve.formats, SNDRV_PCM_FMTBIT_S24_LE);

	/* HW_REFINE of another parameter alone leaves the channels open. */
	i = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	snd_interval_any(i);
	dcpaud_fill_fmt_sieve(params, &sieve);
	KUNIT_EXPECT_EQ(test, sieve.nchans, U32_MAX);
	i->min = 32;
	dcpaud_fill_fmt_sieve(params, &sieve);
	KUNIT_EXPECT_EQ(test, sieve.nchans, 0U);
}

static void dcpaud_link_format_bounds(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *dcpaud = dcpaud_link_setup(test, &pdev);
	struct device *dcp_dev = kunit_device_register(test, "dcpaud-link-fmt");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_sound_cookie selected_cookie;
	struct dcp_audio_link_format *f = (void *)&selected_cookie;
	struct dcp_sound_cookie sentinel;
	struct dcp_sound_format_mask sieve;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dcp_dev);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_IBOOT;
	dev_set_drvdata(dcp_dev, dcp);
	dcpaud->dcp_dev = dcp_dev;

	/* Valid stereo 24-bit 48 kHz format fills selected_cookie. */
	memset(&selected_cookie, 0xaa, sizeof(selected_cookie));
	sieve = (struct dcp_sound_format_mask){
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
		.nchans = BIT(2),
		.rates = snd_pcm_rate_to_rate_bit(48000),
	};
	dcpaud_link_format(dcpaud, &selected_cookie, &sieve);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->format), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->channels), 2U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->sample_size), 24U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->rate), 48000U);

	/* Empty formats mask must return cleanly without __ffs64(0) UB. */
	memset(&sentinel, 0x5a, sizeof(sentinel));
	selected_cookie = sentinel;
	sieve = (struct dcp_sound_format_mask){
		.formats = 0,
		.nchans = BIT(2),
		.rates = snd_pcm_rate_to_rate_bit(48000),
	};
	dcpaud_link_format(dcpaud, &selected_cookie, &sieve);
	KUNIT_EXPECT_MEMEQ(test, &selected_cookie, &sentinel, sizeof(sentinel));

	/* Rate bit at or past snd_pcm_known_rates.count must not read OOB. */
	selected_cookie = sentinel;
	sieve = (struct dcp_sound_format_mask){
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
		.nchans = BIT(2),
		.rates = BIT(snd_pcm_known_rates.count),
	};
	dcpaud_link_format(dcpaud, &selected_cookie, &sieve);
	KUNIT_EXPECT_MEMEQ(test, &selected_cookie, &sentinel, sizeof(sentinel));

	selected_cookie = sentinel;
	sieve.rates = SNDRV_PCM_RATE_CONTINUOUS;
	dcpaud_link_format(dcpaud, &selected_cookie, &sieve);
	KUNIT_EXPECT_MEMEQ(test, &selected_cookie, &sentinel, sizeof(sentinel));
}

static void dcpaud_display_admac_starts_link_before_dma(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	audio->display_admac = true;
	audio->connected = true;
	audio->chan = &dcpaud_link_current->channel;
	sub->runtime->frame_bits = 64;
	sub->runtime->buffer_size = 8192;
	sub->runtime->period_size = 1024;
	pm_runtime_get_noresume(audio->dev);

	/* Display ADMAC: link START and DID_START must run before cyclic DMA is issued. */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPTdQ");
	KUNIT_EXPECT_TRUE(test, audio->link_started);
	KUNIT_EXPECT_TRUE(test, audio->stream_dma);
	pm_runtime_put_noidle(audio->dev);
}

static void dcpaud_display_admac_start_link_failure_skips_dma(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	audio->display_admac = true;
	audio->connected = true;
	audio->chan = &dcpaud_link_current->channel;
	sub->runtime->frame_bits = 64;
	sub->runtime->buffer_size = 8192;
	sub->runtime->period_size = 1024;

	dcpaud_link_current->fail = true;
	dcpaud_link_current->fail_op = DCP_AUDIO_LINK_START;
	KUNIT_EXPECT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), -EIO);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "GPT");
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_FALSE(test, audio->stream_dma);

	/* Reset sequence and fail DID_START: link is stopped and DMA is still not issued. */
	dcpaud_link_current->nsequence = 0;
	memset(dcpaud_link_current->sequence, 0, sizeof(dcpaud_link_current->sequence));
	dcpaud_link_current->fail_op = DCP_AUDIO_LINK_DID_START;
	KUNIT_EXPECT_EQ(test, dcp_pcm_native_start(sub, SNDRV_PCM_TRIGGER_START), -EIO);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "TdS");
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_FALSE(test, audio->stream_dma);
}

static void dcpaud_display_admac_sync_stop_skips_silence(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_pcm_substream *sub = dcpaud_link_test_open(test, audio);

	audio->display_admac = true;
	audio->chan = &dcpaud_link_current->channel;
	audio->link_prepared = true;
	audio->link_started = true;
	audio->stream_dma = true;
	audio->dma_cleared = true;
	pm_runtime_get_noresume(audio->dev);

	/* Display ADMAC cannot hold silence: terminate, drain, and tear down link directly. */
	KUNIT_ASSERT_EQ(test, dcp_pcm_native_sync_stop(sub), 0);
	KUNIT_EXPECT_STREQ(test, dcpaud_link_current->sequence, "XDwSC");
	KUNIT_EXPECT_FALSE(test, audio->silence_running);
	KUNIT_EXPECT_FALSE(test, audio->idle_set);
	KUNIT_EXPECT_FALSE(test, audio->link_prepared);
	KUNIT_EXPECT_FALSE(test, audio->link_started);
	KUNIT_EXPECT_EQ(test, atomic_read(&audio->dev->power.usage_count), 0);
}

static int dcpaud_link_test_dma_get_ok(struct device *dev)
{
	return 0;
}

static void dcpaud_link_test_dma_put_noop(struct device *dev)
{
}

static u64 dcpaud_link_test_instance(struct device *dev)
{
	return 1;
}

static int dcpaud_link_test_info_ok(struct device *dev, void *buf, size_t maxsize)
{
	return 0;
}

static void dcpaud_link_test_free_rules(void *data)
{
	struct snd_pcm_runtime *runtime = data;

	kfree(runtime->hw_constraints.rules);
}

static void dcpaud_display_admac_open_sets_batch_and_period_min(struct kunit *test)
{
	struct platform_device *pdev;
	struct dcp_audio *audio = dcpaud_link_setup(test, &pdev);
	struct snd_card *card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	struct dcpaud_card *cpriv = kunit_kzalloc(test, sizeof(*cpriv), GFP_KERNEL);
	struct snd_pcm_substream *sub = kunit_kzalloc(test, sizeof(*sub), GFP_KERNEL);
	struct snd_pcm_runtime *runtime = kunit_kzalloc(test, sizeof(*runtime), GFP_KERNEL);
	struct snd_pcm *pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, card);
	KUNIT_ASSERT_NOT_NULL(test, cpriv);
	KUNIT_ASSERT_NOT_NULL(test, sub);
	KUNIT_ASSERT_NOT_NULL(test, runtime);
	KUNIT_ASSERT_NOT_NULL(test, pcm);

	device_initialize(&card->card_dev);
	card->private_data = cpriv;
	cpriv->dcpaud = audio;
	cpriv->dcp_dev = audio->dcp_dev;
	cpriv->substream = sub;
	mutex_init(&cpriv->runtime_lock);
	INIT_DELAYED_WORK(&cpriv->void_work, dcpaud_void_work);
	pcm->card = card;
	pcm->private_data = audio;
	pcm->nonatomic = true;
	sub->pcm = pcm;
	sub->runtime = runtime;
	sub->stream = SNDRV_PCM_STREAM_PLAYBACK;
	sub->dma_buffer.dev.type = SNDRV_DMA_TYPE_DEV;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dcpaud_link_test_free_rules, runtime),
			0);

	dma_cap_set(DMA_PRIVATE, dcpaud_link_current->dma.cap_mask);
	dma_cap_set(DMA_SLAVE, dcpaud_link_current->dma.cap_mask);
	dma_cap_set(DMA_CYCLIC, dcpaud_link_current->dma.cap_mask);
	dcpaud_link_current->dma.directions = BIT(DMA_MEM_TO_DEV);
	dcpaud_link_current->dma.dst_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_4_BYTES);
	dcpaud_link_current->dma.residue_granularity = DMA_RESIDUE_GRANULARITY_BURST;

	audio->connected = true;
	audio->chan = &dcpaud_link_current->channel;
	audio->silence = kunit_kzalloc(test, DCPAUD_SILENCE_BYTES, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, audio->silence);

	kunit_activate_static_stub(test, dcp_audio_dma_get, dcpaud_link_test_dma_get_ok);
	kunit_activate_static_stub(test, dcp_audio_dma_put, dcpaud_link_test_dma_put_noop);
	kunit_activate_static_stub(test, dcp_audiosrv_instance, dcpaud_link_test_instance);
	kunit_activate_static_stub(test, dcp_audiosrv_get_elements, dcpaud_link_test_info_ok);
	kunit_activate_static_stub(test, dcp_audiosrv_get_product_attrs,
				   dcpaud_link_test_info_ok);

	/* Non-display-ADMAC (SIO / BURST mock): keeps 256-byte min and no forced BATCH. */
	audio->display_admac = false;
	KUNIT_ASSERT_EQ(test, dcp_pcm_open(sub), 0);
	KUNIT_EXPECT_EQ(test, runtime->hw.period_bytes_min, (size_t)256);
	KUNIT_EXPECT_EQ(test, runtime->hw.info & SNDRV_PCM_INFO_BATCH, 0U);
	KUNIT_ASSERT_EQ(test, dcp_pcm_close(sub), 0);

	/* Display ADMAC: requires 8 KiB min period (2x FIFO) and sets SNDRV_PCM_INFO_BATCH. */
	audio->display_admac = true;
	KUNIT_ASSERT_EQ(test, dcp_pcm_open(sub), 0);
	KUNIT_EXPECT_EQ(test, runtime->hw.period_bytes_min,
			(size_t)DCPAUD_DISPLAY_ADMAC_PERIOD_MIN);
	KUNIT_EXPECT_NE(test, runtime->hw.info & SNDRV_PCM_INFO_BATCH, 0U);
	KUNIT_ASSERT_EQ(test, dcp_pcm_close(sub), 0);
}

static struct kunit_case dcpaud_link_cases[] = {
	KUNIT_CASE(dcpaud_link_release_instance),
	KUNIT_CASE(dcpaud_disconnect_sync_completes_live_owner),
	KUNIT_CASE(dcpaud_gone_service_drops_link),
	KUNIT_CASE(dcpaud_stop_holds_link),
	KUNIT_CASE(dcpaud_stuck_silence_keeps_pm),
	KUNIT_CASE(dcpaud_held_stop_without_service),
	KUNIT_CASE(dcpaud_start_on_held_link),
	KUNIT_CASE(dcpaud_start_replaces_held_link),
	KUNIT_CASE(dcpaud_start_after_held_link_went),
	KUNIT_CASE(dcpaud_failed_start_keeps_held_link),
	KUNIT_CASE(dcpaud_void_stream_runs),
	KUNIT_CASE(dcpaud_void_stream_keeps_held_link),
	KUNIT_CASE(dcpaud_close_keeps_held_silence),
	KUNIT_CASE(dcpaud_hold_link_at_connection),
	KUNIT_CASE(dcpaud_hold_link_start_fails),
	KUNIT_CASE(dcpaud_hold_link_did_start_fails),
	KUNIT_CASE(dcpaud_hold_link_needs_channel),
	KUNIT_CASE(dcpaud_hold_link_needs_power),
	KUNIT_CASE(dcpaud_sleep_suspends_running_stream),
	KUNIT_CASE(dcpaud_sleep_releases_held_link),
	KUNIT_CASE(dcpaud_sleep_ends_cleared_dma),
	KUNIT_CASE(dcpaud_sleep_skips_when_card_gone),
	KUNIT_CASE(dcpaud_eld_refresh_takes_monitor_name),
	KUNIT_CASE(dcpaud_eld_refresh_needs_connection),
	KUNIT_CASE(dcpaud_eld_refresh_keeps_name_without_edid),
	KUNIT_CASE(dcpaud_sieve_takes_params_only),
	KUNIT_CASE(dcpaud_link_format_bounds),
	KUNIT_CASE(dcpaud_display_admac_starts_link_before_dma),
	KUNIT_CASE(dcpaud_display_admac_start_link_failure_skips_dma),
	KUNIT_CASE(dcpaud_display_admac_sync_stop_skips_silence),
	KUNIT_CASE(dcpaud_display_admac_open_sets_batch_and_period_min),
	{}
};

static struct kunit_suite dcpaud_link_suite = {
	.name = "apple-dcpaud-release-link",
	.test_cases = dcpaud_link_cases,
};

kunit_test_suite(dcpaud_link_suite);
