// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Driver for MZ0380 based capture cards.
 *
 *  ALSA capture of the HDMI audio the card extracts (M246).
 *
 *  The card DMAs PCM into the audio window - four 4 KiB slots registered with
 *  op 0x03 - and reports each filled slot with its own EVENT bit and a token in
 *  BAR0+0x4c (see MZ0380_AUDIO_NR_SLOTS in mz0380-reg.h). mz0380-dma.c measures
 *  how much of the slot was written and hands those bytes here; this file is
 *  only a ring that copies them into the ALSA buffer and reports periods.
 *
 *  The format is whatever SET_AIC asked for at stream start - aic_channels,
 *  aic_bits and aic_freq, 2 x 16-bit at 48 kHz by default - so that is the one
 *  format offered. Audio only flows while the card's pipeline is running, i.e.
 *  while something is (or, with the persistent pipeline, has been) capturing
 *  video, and starting or restarting the pipeline takes seconds. ALSA ends a
 *  read that sees no period for 1.1 x the buffer with -EIO, so while no slot
 *  arrives a running capture is given silence at the slot rate instead
 *  (audio_fill_silence, M266): a capture opened on its own, or together with
 *  the video, records silence until the card's audio starts.
 *
 *  On by default since M257 verified it on hardware; enable_audio=0 turns it
 *  off.
 */

#include "mz0380.h"

#if IS_ENABLED(CONFIG_SND)

#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/version.h>

#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

struct mz0380_pcm {
	struct snd_card *card;
	struct snd_pcm *pcm;
	/*
	 * Cleared under @lock by unregister, which no longer waits for open
	 * captures: a callback may run after the device is gone, so callbacks
	 * reach it only through here, under the lock (M259).
	 */
	struct mz0380_dev *dev;
	/* Protects everything below against the push from the drain worker. */
	spinlock_t lock;
	struct snd_pcm_substream *substream;
	bool running;
	unsigned int period_bytes;
	unsigned int buffer_bytes;
	unsigned int hw_ptr;		/* next byte ALSA will be given    */
	unsigned int period_pos;	/* bytes since the last period      */
	/*
	 * Silence fill (M266): the timer ticks once per card slot, or per
	 * period if that is shorter, while a capture runs. @filled_until is how far the ring's timeline reaches.
	 * A slot from the card moves it to now and clears @filling; once it
	 * lags more than MZ0380_PCM_GAP_SLOTS the timer sets @filling and
	 * from then on tops the ring up with silence on every tick.
	 */
	struct hrtimer silence;
	u64 slot_ns;			/* how long one 4 KiB slot plays   */
	u64 tick_ns;
	u32 bytes_per_sec;
	u32 frame_bytes;
	ktime_t filled_until;
	bool filling;
};

/*
 * The card's ring holds four slots (85 ms at 48 kHz stereo), so a gap of three
 * means it has stopped sending rather than the drain worker running late.
 */
#define MZ0380_PCM_GAP_SLOTS	3

/*
 * M267: ffmpeg takes the largest buffer offered, up to 131072 frames, and when
 * it muxes stops reading audio while the video input has no packet. The video
 * is silent for up to ~1.8 s before NO SIGNAL goes up (MZ0380_HOTPLUG_STALL_MS
 * plus a monitor step), and 256 KiB lasts 1.37 s at 48 kHz stereo: the audio
 * overran there. 512 KiB lasts 2.73 s.
 */
#define MZ0380_PCM_BUFFER_MAX	(512 * 1024)

/*
 * The ring is the card's private data, so it lives exactly as long as the
 * card. dev->snd_pcm is only how the drain worker finds it, and unregister
 * clears it before disconnecting the card, which stops a running capture
 * through .trigger - so the callbacks must never go through dev->snd_pcm
 * (M259).
 */
static struct mz0380_pcm *to_pcm(struct snd_pcm_substream *ss)
{
	return ss->pcm->card->private_data;
}

/*
 * Append @len bytes to the ring - zeros when @src is NULL - and say whether a
 * period boundary was crossed. Called with pcm->lock held, on a running
 * capture with its sizes and buffer in place.
 */
static bool mz0380_pcm_write_locked(struct mz0380_pcm *pcm,
				    struct snd_pcm_substream *ss,
				    const u8 *src, size_t len)
{
	u8 *dst = ss->runtime->dma_area;

	while (len) {
		size_t chunk = min_t(size_t, len,
				     pcm->buffer_bytes - pcm->hw_ptr);

		if (src) {
			memcpy(dst + pcm->hw_ptr, src, chunk);
			src += chunk;
		} else {
			memset(dst + pcm->hw_ptr, 0, chunk);	/* S16 silence */
		}
		len -= chunk;
		pcm->hw_ptr = (pcm->hw_ptr + chunk) % pcm->buffer_bytes;
		pcm->period_pos += chunk;
	}
	if (pcm->period_pos >= pcm->period_bytes) {
		pcm->period_pos %= pcm->period_bytes;
		return true;
	}
	return false;
}

static bool mz0380_pcm_ready_locked(struct mz0380_pcm *pcm,
				    struct snd_pcm_substream *ss)
{
	return ss && pcm->running && pcm->buffer_bytes && pcm->period_bytes &&
	       ss->runtime && ss->runtime->dma_area;
}

static enum hrtimer_restart mz0380_pcm_silence_tick(struct hrtimer *t)
{
	struct mz0380_pcm *pcm = container_of(t, struct mz0380_pcm, silence);
	struct snd_pcm_substream *ss;
	unsigned long flags;
	bool elapsed = false;
	ktime_t now = ktime_get();
	s64 lag;

	spin_lock_irqsave(&pcm->lock, flags);
	ss = pcm->substream;
	if (!pcm->running) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return HRTIMER_NORESTART;
	}
	lag = ktime_to_ns(ktime_sub(now, pcm->filled_until));
	if (lag > (s64)(MZ0380_PCM_GAP_SLOTS * pcm->slot_ns))
		pcm->filling = true;
	if (pcm->filling && READ_ONCE(mz0380_audio_fill_silence) &&
	    mz0380_pcm_ready_locked(pcm, ss) && lag > 0) {
		/*
		 * Fill from where the timeline ends up to now, so the capture
		 * keeps its length across the gap. At most half the buffer at
		 * once, so a small one cannot overrun: past that the timeline
		 * restarts at now.
		 */
		u64 bytes = div_u64((u64)lag * pcm->bytes_per_sec, NSEC_PER_SEC);
		u64 cap = pcm->buffer_bytes / 2;
		bool resync = bytes > cap;

		if (resync)
			bytes = cap;
		bytes -= bytes % pcm->frame_bytes;
		if (bytes) {
			elapsed = mz0380_pcm_write_locked(pcm, ss, NULL, bytes);
			pcm->filled_until = resync ? now :
				ktime_add_ns(pcm->filled_until,
					     div_u64(bytes * NSEC_PER_SEC,
						     pcm->bytes_per_sec));
			if (pcm->dev)
				pcm->dev->audio_alsa_silence_bytes += bytes;
		}
	}
	spin_unlock_irqrestore(&pcm->lock, flags);

	if (elapsed)
		snd_pcm_period_elapsed(ss);
	hrtimer_forward_now(t, ns_to_ktime(pcm->tick_ns));
	return HRTIMER_RESTART;
}

static int mz0380_pcm_open(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	unsigned int rate = mz0380_aic_freq;
	unsigned int chans = mz0380_aic_channels;
	unsigned long flags;

	/*
	 * One format: the one the card was told to produce. Anything the
	 * rest of this file cannot label honestly is refused rather than
	 * delivered as something it is not.
	 */
	if (mz0380_aic_bits != 16 || chans < 1 || chans > 2 ||
	    rate < 8000 || rate > 192000) {
		dev_warn(pcm->card->dev,
			 "audio: SET_AIC is %u ch x %u bit at %u Hz; only 1-2 ch x 16 bit is offered\n",
			 chans, mz0380_aic_bits, rate);
		return -EINVAL;
	}

	rt->hw.info = SNDRV_PCM_INFO_INTERLEAVED |
		      SNDRV_PCM_INFO_BLOCK_TRANSFER |
		      SNDRV_PCM_INFO_MMAP |
		      SNDRV_PCM_INFO_MMAP_VALID;
	rt->hw.formats = SNDRV_PCM_FMTBIT_S16_LE;
	rt->hw.rates = snd_pcm_rate_to_rate_bit(rate);
	if (rt->hw.rates == SNDRV_PCM_RATE_KNOT)
		rt->hw.rates = SNDRV_PCM_RATE_CONTINUOUS;
	rt->hw.rate_min = rate;
	rt->hw.rate_max = rate;
	rt->hw.channels_min = chans;
	rt->hw.channels_max = chans;
	rt->hw.buffer_bytes_max = MZ0380_PCM_BUFFER_MAX;
	rt->hw.period_bytes_min = 1024;
	rt->hw.period_bytes_max = 64 * 1024;
	rt->hw.periods_min = 2;
	rt->hw.periods_max = 64;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->substream = ss;
	pcm->running = false;
	if (pcm->dev)
		pcm->dev->audio_alsa_opens++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_close(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->running = false;
	pcm->substream = NULL;
	if (pcm->dev)
		pcm->dev->audio_alsa_closes++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	/* No stream lock held here, so a tick in flight can finish. */
	hrtimer_cancel(&pcm->silence);
	return 0;
}

static int mz0380_pcm_hw_params(struct snd_pcm_substream *ss,
				struct snd_pcm_hw_params *p)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->period_bytes = params_period_bytes(p);
	pcm->buffer_bytes = params_buffer_bytes(p);
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct snd_pcm_runtime *rt = ss->runtime;
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	/*
	 * A stopped capture's timer ends itself on its next tick; wait for it
	 * here, where no stream lock is held, before the next start.
	 */
	hrtimer_cancel(&pcm->silence);

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->hw_ptr = 0;
	pcm->period_pos = 0;
	pcm->frame_bytes = frames_to_bytes(rt, 1);
	pcm->bytes_per_sec = pcm->frame_bytes * rt->rate;
	pcm->slot_ns = div_u64((u64)MZ0380_AUDIO_SLOT_SIZE * NSEC_PER_SEC,
			       pcm->bytes_per_sec);
	pcm->tick_ns = min_t(u64, pcm->slot_ns,
			     div_u64((u64)pcm->period_bytes * NSEC_PER_SEC,
				     pcm->bytes_per_sec));
	if (pcm->dev)
		pcm->dev->audio_alsa_prepares++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct mz0380_pcm *pcm = to_pcm(ss);

	/* Called with the stream lock held, so no irqsave needed on top. */
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock(&pcm->lock);
		pcm->running = true;
		pcm->filling = false;
		pcm->filled_until = ktime_get();
		if (pcm->dev)
			pcm->dev->audio_alsa_starts++;
		spin_unlock(&pcm->lock);
		if (pcm->tick_ns)
			hrtimer_start(&pcm->silence, ns_to_ktime(pcm->tick_ns),
				      HRTIMER_MODE_REL);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		/*
		 * The stream lock is held, and a tick takes it in
		 * snd_pcm_period_elapsed(), so do not wait for one here:
		 * clearing running makes the next tick its last.
		 */
		spin_lock(&pcm->lock);
		pcm->running = false;
		if (pcm->dev)
			pcm->dev->audio_alsa_stops++;
		spin_unlock(&pcm->lock);
		hrtimer_try_to_cancel(&pcm->silence);
		return 0;
	}
	return -EINVAL;
}

static snd_pcm_uframes_t mz0380_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);

	return bytes_to_frames(ss->runtime, READ_ONCE(pcm->hw_ptr));
}

static const struct snd_pcm_ops mz0380_pcm_ops = {
	.open      = mz0380_pcm_open,
	.close     = mz0380_pcm_close,
	.hw_params = mz0380_pcm_hw_params,
	.prepare   = mz0380_pcm_prepare,
	.trigger   = mz0380_pcm_trigger,
	.pointer   = mz0380_pcm_pointer,
};

/*
 * M246: one slot's worth of PCM from the drain worker. Copied into the ALSA
 * buffer at the hardware pointer, wrapping, with a period reported each time
 * enough bytes have arrived - the slot size (4 KiB) and the period size the
 * application chose need not match.
 */
void mz0380_audio_push(struct mz0380_dev *dev, const void *data, size_t len)
{
	struct mz0380_pcm *pcm = READ_ONCE(dev->snd_pcm);
	struct snd_pcm_substream *ss;
	unsigned long flags;
	bool elapsed;

	if (!pcm) {
		dev->audio_alsa_bails++;
		dev->audio_alsa_bail_why |= 1;
		return;
	}

	spin_lock_irqsave(&pcm->lock, flags);
	ss = pcm->substream;
	if (!mz0380_pcm_ready_locked(pcm, ss)) {
		dev->audio_alsa_bails++;
		if (!ss)
			dev->audio_alsa_bail_closed++;
		else if (!pcm->running)
			dev->audio_alsa_bail_idle++;
		dev->audio_alsa_bail_why |= (!ss ? 2 : 0) |
			(!pcm->running ? 4 : 0) |
			(!pcm->buffer_bytes || !pcm->period_bytes ? 8 : 0) |
			(ss && (!ss->runtime || !ss->runtime->dma_area) ? 16 : 0);
		spin_unlock_irqrestore(&pcm->lock, flags);
		return;
	}
	dev->audio_alsa_bytes += len;
	elapsed = mz0380_pcm_write_locked(pcm, ss, data, len);
	/* The card's audio is current up to now; the timer stands down. */
	pcm->filled_until = ktime_get();
	pcm->filling = false;
	spin_unlock_irqrestore(&pcm->lock, flags);

	if (elapsed) {
		dev->audio_alsa_periods++;
		snd_pcm_period_elapsed(ss);
	}
}

int mz0380_audio_register(struct mz0380_dev *dev)
{
	struct snd_card *card;
	struct snd_pcm *pcm_dev;
	struct mz0380_pcm *pcm;
	int ret;

	if (dev->audio_registered)
		return 0;
	/* No audio window, nothing to capture from: do not offer a device. */
	if (!dev->audio_capable)
		return -ENODEV;

	ret = snd_card_new(&dev->pci->dev, SNDRV_DEFAULT_IDX1, "mz0380",
			   THIS_MODULE, sizeof(*pcm), &card);
	if (ret)
		return ret;

	pcm = card->private_data;
	pcm->card = card;
	pcm->dev = dev;
	spin_lock_init(&pcm->lock);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	hrtimer_setup(&pcm->silence, mz0380_pcm_silence_tick, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
#else
	hrtimer_init(&pcm->silence, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	pcm->silence.function = mz0380_pcm_silence_tick;
#endif

	strscpy(card->driver, "mz0380", sizeof(card->driver));
	strscpy(card->shortname, "HD60 Pro HDMI", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "%s on %s", mz0380_boards[dev->board].name,
		 pci_name(dev->pci));

	ret = snd_pcm_new(card, "HD60 Pro HDMI", 0, 0, 1, &pcm_dev);
	if (ret)
		goto fail_card;
	pcm->pcm = pcm_dev;
	pcm_dev->private_data = dev;
	pcm_dev->info_flags = 0;
	strscpy(pcm_dev->name, "HD60 Pro HDMI", sizeof(pcm_dev->name));
	snd_pcm_set_ops(pcm_dev, SNDRV_PCM_STREAM_CAPTURE, &mz0380_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm_dev, SNDRV_DMA_TYPE_VMALLOC, NULL,
				       0, MZ0380_PCM_BUFFER_MAX);

	/* Published before registration so the first open finds it. */
	dev->snd_pcm = pcm;
	ret = snd_card_register(card);
	if (ret)
		goto fail_card;

	dev->snd_card = card;
	dev->audio_registered = true;
	pr_info("%s: ALSA card '%s' registered\n", dev->name, card->shortname);
	return 0;

fail_card:
	dev->snd_pcm = NULL;
	snd_card_free(card);
	return ret;
}

void mz0380_audio_unregister(struct mz0380_dev *dev)
{
	if (!dev->audio_registered)
		return;

	/*
	 * The card's private data - the ring the drain worker pushes into - is
	 * freed with the card. Remove unregisters ALSA before it stops DMA, so
	 * unpublish the ring and wait out any push already in flight first.
	 */
	WRITE_ONCE(dev->snd_pcm, NULL);
	if (dev->irq_requested)
		flush_work(&dev->audio_work);

	/*
	 * Disconnect now and free the card when its last handle closes: removal
	 * must not wait on an application that never closes the device, which
	 * would hang unbind and rmmod (M259). Open handles see -ENODEV from here
	 * on, and their callbacks run without the device: cut pcm->dev first.
	 */
	if (dev->snd_card) {
		struct mz0380_pcm *pcm = dev->snd_card->private_data;
		unsigned long flags;

		spin_lock_irqsave(&pcm->lock, flags);
		pcm->dev = NULL;
		spin_unlock_irqrestore(&pcm->lock, flags);
		snd_card_free_when_closed(dev->snd_card);
		dev->snd_card = NULL;
	}
	dev->audio_registered = false;
}

#endif /* CONFIG_SND */
