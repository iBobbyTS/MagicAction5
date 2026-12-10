#ifndef MAGICACTION5_LIVE_PHOTO_CODEC_H
#define MAGICACTION5_LIVE_PHOTO_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "live_photo_cache.h"

#define ML_LIVE_CODEC_RAW_LIMIT 3U

struct ml_live_codec;

/* The encoder worker invokes this callback with one borrowed Annex B access
 * unit. Copy or consume it before returning. Do not wait on the camera thread
 * or call the codec lifecycle functions from the callback.
 */
typedef void (*ml_live_au_callback)(void *opaque, const uint8_t *data, size_t bytes,
                                    uint64_t pts_ns, uint64_t duration_ns, unsigned flags);

/* Open from the integration worker, using the exact fixed GstSample caps.
 * The prototype is borrowed only during this call. Returns NULL with errno
 * on error. The stock encoder is started without submitting the prototype.
 */
struct ml_live_codec *ml_live_codec_open(void *prototype_sample, ml_live_au_callback output,
                                        void *opaque);

/* Queue a borrowed GstSample from the stock photo preview. A successful
 * submission takes its own reference. Returns 0 on acceptance, 1 if busy,
 * or -1 with errno. This call never waits for encoding or copies pixel data.
 */
int ml_live_codec_submit(struct ml_live_codec *codec, void *sample);

/* PTS and the stock source timestamp from GST_BUFFER_OFFSET_END.
 * UINT64_MAX denotes a missing source stamp. The callback preserves the PTS.
 */
int ml_live_codec_sample_timing(void *sample, uint64_t *pts_ns, uint64_t *source_ns);

/* Returns zero or a positive errno describing a terminal encoder failure. */
int ml_live_codec_failed(const struct ml_live_codec *codec);

/* Stop accepting submissions first, then close from the integration worker.
 * Closing joins the private encoder worker and releases queued raw references.
 */
void ml_live_codec_close(struct ml_live_codec *codec);

#endif
