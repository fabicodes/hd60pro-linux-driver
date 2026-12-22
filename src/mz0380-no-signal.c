// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Host-side NO SIGNAL picture.
 *
 * Hardware M114 established that the card produces no frame at all while the
 * MST3367 has no lock, so a consumer would otherwise sit on its last picture
 * (or time out, as browser and conferencing apps do) whenever the source is
 * unplugged or has not started yet. The driver fills that gap itself, at
 * MZ0380_NO_SIGNAL_FPS, in whatever format the node is delivering:
 *
 *   H.264  a self-contained IDR at the capture size (1080p, 720p, 480p and
 *          576p since M280; 1080p only before), replayed from host memory;
 *          its centred 320x240 picture is the card's own NOSG_LOGO_Y,
 *          extracted from tinyvenc5/tinyvenc7 and identity-checked by SHA-256.
 *   raw    a black frame at the negotiated geometry with NO SIGNAL written
 *          across it (M247; before that a raw node simply stalled).
 *
 * M280: either can be replaced per size by a picture of the user's own,
 * loaded once at the first probe from /lib/firmware/mz0380/
 * (no-signal-WxH.h264, no-signal-WxH.yuv; docs/custom-no-signal.md).
 *
 * Neither costs a mailbox command, a DMA ownership change or an encoder spawn.
 */

#include <linux/firmware.h>

#include "mz0380.h"
#include "mz0380-no-signal-data.h"

#define MZ0380_GLYPH_W		5
#define MZ0380_GLYPH_H		7
#define MZ0380_TEXT_Y		200	/* luma of the lettering */
#define MZ0380_BLACK_Y		16
#define MZ0380_NEUTRAL_UV	128

/* "NO SIGNAL" in a 5x7 font, one byte per row, bit 4 = leftmost column. */
static const u8 mz0380_no_signal_text[][MZ0380_GLYPH_H] = {
	{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },	/* N */
	{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e },	/* O */
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },	/*   */
	{ 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e },	/* S */
	{ 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e },	/* I */
	{ 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f },	/* G */
	{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },	/* N */
	{ 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 },	/* A */
	{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f },	/* L */
};

/*
 * M280: custom pictures, one slot per built-in size. Loaded under the mutex
 * at the first probe, before any video node exists, and released at module
 * exit after every device is gone, so delivery reads them without a lock.
 */
static struct {
	const struct firmware *h264;
	const struct firmware *raw;
} mz0380_no_signal_custom[ARRAY_SIZE(mz0380_no_signal_builtin)];
static DEFINE_MUTEX(mz0380_no_signal_custom_lock);
static bool mz0380_no_signal_custom_loaded;

static int mz0380_no_signal_index(u32 width, u32 height)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mz0380_no_signal_builtin); i++)
		if (mz0380_no_signal_builtin[i].width == width &&
		    mz0380_no_signal_builtin[i].height == height)
			return i;
	return -1;
}

/*
 * What a decoder needs to start from this access unit alone: an Annex-B
 * start code first, and SPS, PPS and an IDR slice somewhere in it. (Its
 * frame size is the generator's to check: docs/custom-no-signal.md.)
 */
static bool mz0380_no_signal_h264_ok(const u8 *p, size_t len)
{
	bool sps = false, pps = false, idr = false;
	size_t i;

	if (len < 4 || len > MZ0380_H264_SET_BUF_SIZE - 4096 ||
	    !(p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1))))
		return false;
	for (i = 0; i + 3 < len; i++) {
		if (p[i] || p[i + 1] || p[i + 2] != 1)
			continue;
		switch (p[i + 3] & 0x1f) {
		case 7:
			sps = true;
			break;
		case 8:
			pps = true;
			break;
		case 5:
			idr = true;
			break;
		}
	}
	return sps && pps && idr;
}

static const struct firmware *mz0380_no_signal_request(struct device *dev,
							u32 w, u32 h,
							const char *ext)
{
	const struct firmware *fw;
	char name[48];

	snprintf(name, sizeof(name), "mz0380/no-signal-%ux%u.%s", w, h, ext);
	/* Filesystem only and quiet: a missing file is the normal case. */
	if (request_firmware_direct(&fw, name, dev))
		return NULL;
	if (!strcmp(ext, "h264") ?
	    mz0380_no_signal_h264_ok(fw->data, fw->size) :
	    fw->size == mz0380_raw_frame_bytes_for(w, h)) {
		dev_info(dev, "custom NO SIGNAL picture %s (%zu bytes)\n",
			 name, fw->size);
		return fw;
	}
	dev_warn(dev, "%s ignored (%zu bytes): %s; the built-in picture stays\n",
		 name, fw->size, !strcmp(ext, "h264") ?
		 "not one Annex-B access unit with SPS, PPS and an IDR" :
		 "not one I420 frame of that size");
	release_firmware(fw);
	return NULL;
}

void mz0380_no_signal_load_custom(struct device *dev)
{
	unsigned int i;

	mutex_lock(&mz0380_no_signal_custom_lock);
	if (!mz0380_no_signal_custom_loaded) {
		for (i = 0; i < ARRAY_SIZE(mz0380_no_signal_builtin); i++) {
			u32 w = mz0380_no_signal_builtin[i].width;
			u32 h = mz0380_no_signal_builtin[i].height;

			mz0380_no_signal_custom[i].h264 =
				mz0380_no_signal_request(dev, w, h, "h264");
			mz0380_no_signal_custom[i].raw =
				mz0380_no_signal_request(dev, w, h, "yuv");
		}
		mz0380_no_signal_custom_loaded = true;
	}
	mutex_unlock(&mz0380_no_signal_custom_lock);
}

void mz0380_no_signal_release_custom(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mz0380_no_signal_custom); i++) {
		release_firmware(mz0380_no_signal_custom[i].h264);
		release_firmware(mz0380_no_signal_custom[i].raw);
		mz0380_no_signal_custom[i].h264 = NULL;
		mz0380_no_signal_custom[i].raw = NULL;
	}
	mz0380_no_signal_custom_loaded = false;
}

/*
 * The picture for the current format and size: its bytes (NULL for the
 * built-in raw one, which is drawn) and length, or a length of 0 if there is
 * none - an H.264 access unit of another size would be a different stream.
 */
static const void *mz0380_no_signal_picture(struct mz0380_dev *dev,
					    size_t *len, bool *custom)
{
	int i = mz0380_no_signal_index(dev->capture.width, dev->capture.height);
	const struct firmware *fw;

	*custom = false;
	*len = 0;
	if (READ_ONCE(dev->deliver_raw)) {
		*len = mz0380_raw_frame_bytes(dev);
		fw = i < 0 ? NULL : mz0380_no_signal_custom[i].raw;
		if (fw && fw->size == *len) {
			*custom = true;
			return fw->data;
		}
		return NULL;
	}
	if (i < 0)
		return NULL;
	fw = mz0380_no_signal_custom[i].h264;
	if (fw) {
		*custom = true;
		*len = fw->size;
		return fw->data;
	}
	*len = mz0380_no_signal_builtin[i].len;
	return mz0380_no_signal_builtin[i].data;
}

bool mz0380_no_signal_has_picture(struct mz0380_dev *dev)
{
	size_t len;
	bool custom;

	mz0380_no_signal_picture(dev, &len, &custom);
	return len;
}

/* For /proc/mz0380-state: which picture this capture would get. */
const char *mz0380_no_signal_kind(struct mz0380_dev *dev)
{
	size_t len;
	bool custom;

	mz0380_no_signal_picture(dev, &len, &custom);
	if (!len)
		return "none at this size";
	return custom ? "custom" : "built-in";
}

static unsigned long mz0380_no_signal_interval(void)
{
	return max_t(unsigned long, 1,
		     msecs_to_jiffies(1000 / MZ0380_NO_SIGNAL_FPS));
}

/*
 * Black limited-range I420/YV12/NV12 - neutral chroma is 128 in every layout,
 * so only the luma plane differs - with the lettering scaled to about a third
 * of the picture width and centred.
 */
static void mz0380_no_signal_render_raw(void *dst, u32 width, u32 height)
{
	const unsigned int chars = ARRAY_SIZE(mz0380_no_signal_text);
	const unsigned int cols = chars * (MZ0380_GLYPH_W + 1) - 1;
	size_t frame = mz0380_raw_frame_bytes_for(width, height);
	size_t luma = frame / 3 * 2;
	u32 stride = luma / height;
	unsigned int scale = max(1u, width / 3 / cols);
	unsigned int x0 = (width - min(width, cols * scale)) / 2;
	unsigned int y0 = (height - min(height, MZ0380_GLYPH_H * scale)) / 2;
	unsigned int c, row, bit, line;
	u8 *y = dst;

	memset(y, MZ0380_BLACK_Y, luma);
	memset(y + luma, MZ0380_NEUTRAL_UV, frame - luma);

	for (c = 0; c < chars; c++) {
		for (row = 0; row < MZ0380_GLYPH_H; row++) {
			for (bit = 0; bit < MZ0380_GLYPH_W; bit++) {
				unsigned int x = x0 + (c * (MZ0380_GLYPH_W + 1) +
						       bit) * scale;

				if (!(mz0380_no_signal_text[c][row] &
				      BIT(MZ0380_GLYPH_W - 1 - bit)))
					continue;
				if (x + scale > width)
					continue;
				for (line = 0; line < scale; line++) {
					u32 py = y0 + row * scale + line;

					if (py < height)
						memset(y + (size_t)py * stride + x,
						       MZ0380_TEXT_Y, scale);
				}
			}
		}
	}
}

/*
 * M225: a raw node shows the placeholder only once live raw frames have
 * stopped. The placeholder is also activated while a reattachment is being
 * validated, with live frames still flowing, and interleaving the two is a
 * visible flicker.
 */
static bool mz0380_raw_source_live(struct mz0380_dev *dev)
{
	unsigned long last = READ_ONCE(dev->raw_last_live);

	return last && time_before(jiffies,
				   last + msecs_to_jiffies(MZ0380_RAW_LIVE_MS));
}

static void mz0380_no_signal_deliver(struct mz0380_dev *dev)
{
	struct mz0380_vb_buffer *vbuf;
	const void *picture;
	bool custom;
	size_t len;
	unsigned long flags;
	void *dst;

	picture = mz0380_no_signal_picture(dev, &len, &custom);
	if (!len)
		return;

	spin_lock_irqsave(&dev->buf_lock, flags);
	vbuf = list_first_entry_or_null(&dev->buf_list,
					struct mz0380_vb_buffer, list);
	if (vbuf)
		list_del(&vbuf->list);
	spin_unlock_irqrestore(&dev->buf_lock, flags);
	if (!vbuf) {
		dev->no_signal_frames_missed++;
		return;
	}

	dst = vb2_plane_vaddr(&vbuf->vb.vb2_buf, 0);
	if (!dst || vb2_plane_size(&vbuf->vb.vb2_buf, 0) < len) {
		dev->no_signal_frames_missed++;
		vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, 0);
		vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
		return;
	}

	if (READ_ONCE(dev->deliver_raw)) {
		if (picture)	/* custom I420, in the layout the app chose */
			mz0380_raw_copy_frame(dev, dst, picture, len);
		else
			mz0380_no_signal_render_raw(dst, dev->capture.width,
						    dev->capture.height);
		dev->no_signal_raw_frames++;
	} else {
		memcpy(dst, picture, len);
		dev->no_signal_frames_delivered++;
	}
	vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, len);
	vbuf->vb.vb2_buf.timestamp = ktime_get_ns();
	vbuf->vb.field = mz0380_current_field(dev);
	vbuf->vb.sequence = dev->video_sequence++;
	vbuf->vb.flags &= ~(V4L2_BUF_FLAG_PFRAME | V4L2_BUF_FLAG_BFRAME);
	vbuf->vb.flags |= V4L2_BUF_FLAG_KEYFRAME;
	vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_DONE);
}

static void mz0380_no_signal_work_fn(struct work_struct *work)
{
	struct mz0380_dev *dev = container_of(to_delayed_work(work),
					      struct mz0380_dev, no_signal_work);

	mutex_lock(&dev->delivery_lock);
	if (READ_ONCE(dev->streaming) && READ_ONCE(dev->no_signal_active) &&
	    !(READ_ONCE(dev->deliver_raw) && mz0380_raw_source_live(dev)))
		mz0380_no_signal_deliver(dev);
	mutex_unlock(&dev->delivery_lock);

	if (READ_ONCE(dev->streaming) && READ_ONCE(dev->no_signal_active))
		mod_delayed_work(MZ0380_SYSTEM_WQ, &dev->no_signal_work,
				 mz0380_no_signal_interval());
}

void mz0380_no_signal_init(struct mz0380_dev *dev)
{
	INIT_DELAYED_WORK(&dev->no_signal_work, mz0380_no_signal_work_fn);
}

void mz0380_no_signal_activate(struct mz0380_dev *dev, const char *reason)
{
	bool was_active = READ_ONCE(dev->no_signal_active);

	WRITE_ONCE(dev->no_signal_active, true);
	WRITE_ONCE(dev->h264_waiting_for_idr, true);
	if (was_active)
		return;
	dev_dbg(&dev->pci->dev, "NO SIGNAL picture armed (%s)\n", reason);
	/*
	 * Recovery may confirm the same unlocked state every retry interval;
	 * only the first activation schedules, so the cadence stays fixed.
	 */
	if (READ_ONCE(dev->streaming))
		mod_delayed_work(MZ0380_SYSTEM_WQ, &dev->no_signal_work, 0);
}

void mz0380_no_signal_deactivate(struct mz0380_dev *dev)
{
	if (!READ_ONCE(dev->no_signal_active))
		return;
	WRITE_ONCE(dev->no_signal_active, false);
	cancel_delayed_work(&dev->no_signal_work);
	dev_dbg(&dev->pci->dev, "NO SIGNAL picture ended at a live frame\n");
}

void mz0380_no_signal_stop(struct mz0380_dev *dev)
{
	WRITE_ONCE(dev->no_signal_active, false);
	cancel_delayed_work_sync(&dev->no_signal_work);
}
