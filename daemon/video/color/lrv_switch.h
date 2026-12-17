/* LRV recording switch. The stock camera HAL needs the proxy camera stream of a
 * normal recording (its CHI use case requires a stream with intent 0x40), and
 * the stock stop check waits for the proxy encoder's first I and P frames: with
 * the switch off the proxy pipeline therefore keeps running on a slideshow. The
 * stock proxy callback (libgst_frwk_base.so) pulls one YUV sample, reads its
 * buffer, pushes the sample to proxy_yuv_src with the "push-sample" action
 * signal and then releases it itself. Only that push is held back: all but the
 * first two samples of a clip and one sample per second.
 *
 * Two other places were measured and must not be used. Frames dropped after the
 * encoder never release the engine's converted buffers; 212 dropped frames
 * exhausted the AVC encoder's output buffers after 8 s (2026-12-15). Stopping
 * the push entirely leaves the stop check without its first frames and the
 * camera service exits (2026-12-14). */
#ifndef MAGIC_LRV_SWITCH_H
#define MAGIC_LRV_SWITCH_H

#include <stdint.h>

/* 1 when the control marker says the low-rate video must be thinned. */
int ml_lrv_switch_off(const char *marker_value);

/* The decision is latched for one clip: samples come every 33 ms, a gap longer
 * than a second starts the next clip and reads the marker again. */
struct ml_lrv_clip { int off; int64_t last_ns; };
int ml_lrv_clip_off(struct ml_lrv_clip *clip, const char *marker_value, int64_t now_ns);

#define ML_LRV_INTERVAL_NS 1000000000
/* Kept back to back at the start of a clip so the encoder emits an I and a P
 * frame however short the clip is. */
#define ML_LRV_LEAD_FRAMES 2

struct ml_lrv_thin { int64_t last_ns, last_keep_ns; unsigned kept; };
/* 1 when this sample is pushed to the encoder. */
int ml_lrv_keep_sample(struct ml_lrv_thin *thin, int off, int64_t now_ns);

struct ml_lrv_state { struct ml_lrv_clip clip; struct ml_lrv_thin thin; unsigned long clips, kept, held; };
/* 1 when this sample must not reach the encoder. */
int ml_lrv_decide(struct ml_lrv_state *state, const char *marker_value, int64_t now_ns);

/* The same decision for the sample the stock proxy callback is handling right
 * now (marker file and clock are read here). Asked again at the push, the
 * interposer repeats this answer. */
int ml_lrv_hold_sample(void);

/* Instruction after the stock proxy callback's "push-sample" call. */
#define ML_LRV_PUSH_RETURN 0x12540

#endif
