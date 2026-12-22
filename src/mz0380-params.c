// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 module parameters.
 *
 * The defaults are the validated capture configuration: `modprobe mz0380` with
 * no options is what every hardware run since M216 used. The ~130 reverse-
 * engineering knobs that used to live here were retired in M247; the values
 * they held are now constants at their single point of use, and git history
 * (and RE_FINDINGS.md) keeps what each of them was for.
 */

#include "mz0380.h"

bool mz0380_enable_video = true;
module_param_named(enable_video, mz0380_enable_video, bool, 0444);
MODULE_PARM_DESC(enable_video,
		 "register the V4L2 capture node (default 1). 0 brings the card up without a node, for a zero-spawn load/unload smoke test");

bool mz0380_raw_deliver = true;
module_param_named(raw_deliver, mz0380_raw_deliver, bool, 0444);
MODULE_PARM_DESC(raw_deliver,
		 "startup format: 1 = uncompressed YU12 (default), 0 = H.264. Applications choose freely with VIDIOC_S_FMT either way; this only decides what one that never asks gets");

bool mz0380_persistent_h264 = true;
module_param_named(persistent_h264, mz0380_persistent_h264, bool, 0444);
MODULE_PARM_DESC(persistent_h264,
		 "keep the card's encoder running between captures (default 1). Each restart costs ~3 s of NO SIGNAL and one encoder spawn, and the HD60 Pro has wedged after 8-18 of those per power cycle (no limit is known on the MZ0381); leave this on");

bool mz0380_stream_without_signal = true;
module_param_named(stream_without_signal, mz0380_stream_without_signal, bool, 0644);
MODULE_PARM_DESC(stream_without_signal,
		 "let capture start with no HDMI source and show a NO SIGNAL picture until one appears (default 1). 0 makes STREAMON fail instead");

bool mz0380_force_rx_reset = false;
module_param_named(force_rx_reset, mz0380_force_rx_reset, bool, 0444);
MODULE_PARM_DESC(force_rx_reset,
		 "run a cold MST3367 bring-up at load even when the receiver's registers still match a committed bring-up (default 0). Use when the card-side state is stale - e.g. a phantom lock left behind by the card's own userspace");

unsigned int mz0380_h264_frame_divisor;
module_param_named(h264_frame_divisor, mz0380_h264_frame_divisor, uint, 0444);
MODULE_PARM_DESC(h264_frame_divisor,
		 "H.264 frame schedule: 0 = every input frame (default), N >= 2 = one in N (2 halves 60 to 30 fps). 1 is invalid and treated as 2");

unsigned int mz0380_post_skip;
module_param_named(post_skip, mz0380_post_skip, uint, 0444);
MODULE_PARM_DESC(post_skip,
		 "raw capture decimation: deliver one in post_skip+1 source frames (default 0 = every frame). Lowers PCIe bandwidth on a slow slot");

bool mz0380_raw_full_range;
module_param_named(raw_full_range, mz0380_raw_full_range, bool, 0644);
MODULE_PARM_DESC(raw_full_range,
		 "label raw formats as full-range (0-255) instead of limited (16-235, default). Changes only the colorimetry reported to applications");

unsigned long long mz0380_dma_iova_base = 0x100000000ULL;
module_param_named(dma_iova_base, mz0380_dma_iova_base, ullong, 0444);
MODULE_PARM_DESC(dma_iova_base,
		 "4 GiB-aligned IOVA where the DMA windows start (default 0x100000000). Change only if the driver reports the range is already mapped");

unsigned int mz0380_mode_follow = 4;
module_param_named(mode_follow, mz0380_mode_follow, uint, 0644);
MODULE_PARM_DESC(mode_follow,
		 "how many times per load the driver may restart the encoder by itself when the source comes back in another mode it can follow (default 4; each costs one encoder spawn). The MZ0381 has no limit: any value but 0 follows every change. 0 = never, on every card: NO SIGNAL stays up until the application restarts the capture");

unsigned int mz0380_fault_inject;
module_param_named(fault_inject, mz0380_fault_inject, uint, 0644);
MODULE_PARM_DESC(fault_inject,
		 "TEST ONLY (default 0). 1 = map the H.264 and audio slots from fragmented pages as if the contiguous allocation had failed; 2 = as 1, and fail that mapping half-way to exercise its unwinding (streaming is then unavailable); 3 = STREAMON behaves as if PCI bus mastering were off. 1 and 2 are read at load");

/* On since M257 verified real content, byte order, rate and stereo. */
bool mz0380_enable_audio = true;
module_param_named(enable_audio, mz0380_enable_audio, bool, 0444);
MODULE_PARM_DESC(enable_audio,
		 "register an ALSA capture device for HDMI audio (default 1; 0 = video only)");

/*
 * M266: the card sends no audio while its pipeline starts or restarts (seconds),
 * and ALSA fails a read that waits longer than 1.1 x the buffer with -EIO.
 */
bool mz0380_audio_fill_silence = true;
module_param_named(audio_fill_silence, mz0380_audio_fill_silence, bool, 0644);
MODULE_PARM_DESC(audio_fill_silence,
		 "give a running audio capture silence while the card sends none (default 1; 0 = the capture fails with EIO when no audio arrives)");

/*
 * SET_AIC_PARAMS (op 0x2a). An encoder restart - a format switch, a mode_follow
 * restart - ends the card's audio capture, and only SET_AIC starts it again,
 * so it goes out at every pipeline start, as Windows sends it (M266).
 */
bool mz0380_aic_every_frame = true;
module_param_named(aic_every_frame, mz0380_aic_every_frame, bool, 0644);
MODULE_PARM_DESC(aic_every_frame,
		 "send SET_AIC at every pipeline start (default 1; 0 = only the first after load, which loses audio at the first restart)");

unsigned int mz0380_aic_channels = 2;
module_param_named(aic_channels, mz0380_aic_channels, uint, 0644);
MODULE_PARM_DESC(aic_channels, "SET_AIC channel count (default 2)");

/*
 * VIC input channel. Every supported board has one per PCIe function (the
 * 4-port MZ0381 is four functions), so only 0 is accepted today.
 */
unsigned int mz0380_video_channel;
module_param_named(video_channel, mz0380_video_channel, uint, 0444);
MODULE_PARM_DESC(video_channel,
		 "VIC input channel (default 0). Every supported board has one per PCIe function; each MZ0381 HDMI port is its own device");

/*
 * SET_VIC is acked by the tinyvenc the card forks for it, once that process has
 * started. Windows (mz0380.x64.sys 1.1.0.190) waits 5 s for it and carries on
 * after a timeout; the MZ0381 firmware 11.11 build of tinyvenc7 links its own
 * DMA engine and memory manager and starts slower than the 2 s this driver
 * used to allow, so the old timeout tore down every start (M265).
 */
unsigned int mz0380_setvic_timeout_ms = 10000;
module_param_named(setvic_timeout_ms, mz0380_setvic_timeout_ms, uint, 0644);
MODULE_PARM_DESC(setvic_timeout_ms,
		 "how long to wait for the card's encoder to acknowledge SET_VIC, in ms (default 10000; Windows waits 5000)");

/*
 * M268: after the card's first SET_VIC since power-up (acked in ~2.3 s rather
 * than ~0.5 s) its encoder drops a SET_ENC sent within ~0.8 s, and the start
 * fails. Wait this long before SET_ENC after such a slow ack.
 */
unsigned int mz0380_cold_settle_ms = 3000;
module_param_named(cold_settle_ms, mz0380_cold_settle_ms, uint, 0644);
MODULE_PARM_DESC(cold_settle_ms,
		 "wait before SET_ENC after the card's first encoder start since power-up, in ms (default 3000; 0 = none, which can fail that start)");

/*
 * M265: arm the card's own no-signal splash thread
 * (SET_PREVIEW_PARAMS byte 14 fake_frame_off = 0, what Windows sends). A
 * diagnostic: splash frames arriving prove the encoder -> DMA -> EVENT path
 * independently of the receiver -> VIC input.
 */
bool mz0380_card_splash;
module_param_named(card_splash, mz0380_card_splash, bool, 0644);
MODULE_PARM_DESC(card_splash, "let the card render its own NO SIGNAL splash (fake_frame_off=0, as Windows); diagnostic, default off");

/*
 * M265: start the card encoder even when this EP's own receiver is unlocked,
 * at the capture size (1920x1080p60 by default). A wiring diagnostic for the
 * 4-SoC MZ0381: does an EP whose MST3367 sees nothing capture another EP's
 * receiver output?
 */
bool mz0380_force_start;
module_param_named(force_start, mz0380_force_start, bool, 0644);
MODULE_PARM_DESC(force_start, "start the card encoder without a locked source, at the capture size (diagnostic, default off)");

unsigned int mz0380_aic_bits = 16;
module_param_named(aic_bits, mz0380_aic_bits, uint, 0644);
MODULE_PARM_DESC(aic_bits, "SET_AIC sample width in bits (default 16)");

unsigned int mz0380_aic_freq = 48000;
module_param_named(aic_freq, mz0380_aic_freq, uint, 0644);
MODULE_PARM_DESC(aic_freq, "SET_AIC sample rate in Hz (default 48000)");

unsigned int mz0380_aic_period_frames = 256;
module_param_named(aic_period_frames, mz0380_aic_period_frames, uint, 0644);
MODULE_PARM_DESC(aic_period_frames,
		 "SET_AIC frames per period (default 256, the card's own default)");

unsigned int mz0380_aic_periods = 4;
module_param_named(aic_periods, mz0380_aic_periods, uint, 0644);
MODULE_PARM_DESC(aic_periods, "SET_AIC period count (default 4)");

unsigned int mz0380_aic_int_mode = 1;
module_param_named(aic_int_mode, mz0380_aic_int_mode, uint, 0644);
MODULE_PARM_DESC(aic_int_mode,
		 "SET_AIC interrupt mode: 1 = one EVENT bit per audio slot, as Windows sends (default)");
