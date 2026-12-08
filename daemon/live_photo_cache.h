#ifndef MAGICLAPSE_LIVE_PHOTO_CACHE_H
#define MAGICLAPSE_LIVE_PHOTO_CACHE_H

#include <stddef.h>
#include <stdint.h>

#define ML_LIVE_CACHE_MAX_BYTES (4U * 1024U * 1024U)
#define ML_LIVE_CACHE_MAX_AU_BYTES (1024U * 1024U)
#define ML_LIVE_CACHE_MAX_AUS 240U
#define ML_LIVE_CACHE_PREROLL_NS UINT64_C(1500000000)
#define ML_LIVE_CACHE_CLIP_NS UINT64_C(3000000000)
#define ML_LIVE_CACHE_MAX_GAP_NS UINT64_C(500000000)

enum {
    ML_LIVE_AU_KEYFRAME = 1,
    ML_LIVE_AU_DISCONTINUITY = 2,
    ML_LIVE_AU_TAIL_ANCHOR = 4,
};

struct ml_live_au {
    uint8_t *data;
    size_t size;
    uint64_t pts_ns;
    uint64_t duration_ns;
    unsigned flags;
};

struct ml_live_cache {
    struct ml_live_au entries[ML_LIVE_CACHE_MAX_AUS];
    size_t limit;
    size_t bytes;
    size_t first;
    size_t count;
    uint64_t generation;
};

struct ml_live_plan {
    size_t first;
    size_t count;
    uint64_t decode_start_ns;
    uint64_t clip_start_ns;
    uint64_t still_time_ns;
    uint64_t clip_end_ns;
    uint64_t generation;
};

/* Single encoder-thread ownership. The byte budget counts compressed payloads.
 * Frame descriptors use fixed storage. Init a new or previously cleared cache.
 * A zero limit releases the payloads and disables caching.
 */
void ml_live_cache_init(struct ml_live_cache *cache, size_t limit);
void ml_live_cache_clear(struct ml_live_cache *cache);
void ml_live_cache_set_limit(struct ml_live_cache *cache, size_t limit);

/* Give each access unit in presentation order on the same clock as the shutter.
 * Mark a keyframe only if a decoder can start there with the codec configuration.
 * Zero duration represents an unknown duration. The cache copies accepted bytes.
 * Returns 1 if queued, 0 if discarded, or -1 with errno on error.
 */
int ml_live_cache_push(struct ml_live_cache *cache, const uint8_t *data, size_t size,
                       uint64_t pts_ns, uint64_t duration_ns, unsigned flags);

/* Returns a borrowed view, valid until the next cache modification. */
const struct ml_live_au *ml_live_cache_at(const struct ml_live_cache *cache, size_t index);

/* Returns 0 if there is a decodable window around the supplied shutter time.
 * Use the first/count to drain cached units immediately. The visible window is
 * [clip_start_ns, clip_end_ns). If decode_start_ns is earlier, retain those
 * frames for decoding and trim the visible presentation at clip_start_ns.
 * still_time_ns is relative to clip_start_ns. Returns -1 with errno otherwise.
 */
int ml_live_cache_plan(const struct ml_live_cache *cache, uint64_t still_ns,
                       struct ml_live_plan *plan);

#endif
