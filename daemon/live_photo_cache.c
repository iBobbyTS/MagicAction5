#include "live_photo_cache.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

const struct ml_live_au *ml_live_cache_at(const struct ml_live_cache *cache, size_t index)
{
    if (index >= cache->count)
        return NULL;
    return &cache->entries[(cache->first + index) % ML_LIVE_CACHE_MAX_AUS];
}

static void drop_first(struct ml_live_cache *cache)
{
    struct ml_live_au *au = &cache->entries[cache->first];
    cache->bytes -= au->size;
    free(au->data);
    *au = (struct ml_live_au){0};
    cache->first = (cache->first + 1) % ML_LIVE_CACHE_MAX_AUS;
    cache->count--;
}

static void discard_partial_gop(struct ml_live_cache *cache)
{
    while (cache->count && !(cache->entries[cache->first].flags & ML_LIVE_AU_KEYFRAME))
        drop_first(cache);
}

void ml_live_cache_init(struct ml_live_cache *cache, size_t limit)
{
    *cache = (struct ml_live_cache){0};
    ml_live_cache_set_limit(cache, limit);
}

void ml_live_cache_clear(struct ml_live_cache *cache)
{
    while (cache->count)
        drop_first(cache);
    cache->generation++;
}

void ml_live_cache_set_limit(struct ml_live_cache *cache, size_t limit)
{
    cache->limit = limit < ML_LIVE_CACHE_MAX_BYTES ? limit : ML_LIVE_CACHE_MAX_BYTES;
    while (cache->bytes > cache->limit)
        drop_first(cache);
    discard_partial_gop(cache);
}

static void retain_preroll(struct ml_live_cache *cache, uint64_t pts_ns)
{
    uint64_t start = pts_ns > ML_LIVE_CACHE_PREROLL_NS ?
                     pts_ns - ML_LIVE_CACHE_PREROLL_NS : 0;
    size_t keep = 0;
    for (size_t i = 1; i < cache->count; i++) {
        const struct ml_live_au *au = ml_live_cache_at(cache, i);
        if (au->pts_ns > start)
            break;
        if (au->flags & ML_LIVE_AU_KEYFRAME)
            keep = i;
    }
    for (size_t i = 0; i < keep; i++)
        drop_first(cache);
}

int ml_live_cache_push(struct ml_live_cache *cache, const uint8_t *data, size_t size,
                       uint64_t pts_ns, uint64_t duration_ns, unsigned flags)
{
    if (!data || !size || duration_ns > ML_LIVE_CACHE_MAX_GAP_NS ||
        duration_ns > UINT64_MAX - pts_ns) {
        ml_live_cache_clear(cache);
        errno = EINVAL;
        return -1;
    }
    if (size > cache->limit || size > ML_LIVE_CACHE_MAX_AU_BYTES) {
        ml_live_cache_clear(cache);
        return 0;
    }

    const struct ml_live_au *last = cache->count ?
                                   ml_live_cache_at(cache, cache->count - 1) : NULL;
    if ((flags & ML_LIVE_AU_DISCONTINUITY) ||
        (last && (pts_ns <= last->pts_ns || pts_ns - last->pts_ns > ML_LIVE_CACHE_MAX_GAP_NS)))
        ml_live_cache_clear(cache);

    retain_preroll(cache, pts_ns);
    while (cache->count == ML_LIVE_CACHE_MAX_AUS || cache->bytes > cache->limit - size)
        drop_first(cache);
    discard_partial_gop(cache);
    if (!cache->count && !(flags & ML_LIVE_AU_KEYFRAME))
        return 0;

    uint8_t *copy = malloc(size);
    if (!copy) {
        ml_live_cache_clear(cache);
        errno = ENOMEM;
        return -1;
    }
    memcpy(copy, data, size);
    size_t index = (cache->first + cache->count) % ML_LIVE_CACHE_MAX_AUS;
    cache->entries[index] = (struct ml_live_au){copy, size, pts_ns, duration_ns, flags};
    cache->count++;
    cache->bytes += size;
    return 1;
}

int ml_live_cache_plan(const struct ml_live_cache *cache, uint64_t still_ns,
                       struct ml_live_plan *plan)
{
    if (!plan) {
        errno = EINVAL;
        return -1;
    }
    *plan = (struct ml_live_plan){0};
    const struct ml_live_au *first = ml_live_cache_at(cache, 0);
    const struct ml_live_au *last = cache->count ?
                                   ml_live_cache_at(cache, cache->count - 1) : NULL;
    if (!first || first->pts_ns > still_ns ||
        (still_ns > last->pts_ns && still_ns - last->pts_ns > ML_LIVE_CACHE_MAX_GAP_NS)) {
        errno = EAGAIN;
        return -1;
    }

    uint64_t start = still_ns > ML_LIVE_CACHE_PREROLL_NS ?
                     still_ns - ML_LIVE_CACHE_PREROLL_NS : 0;
    if (start < first->pts_ns)
        start = first->pts_ns;
    if (start > UINT64_MAX - ML_LIVE_CACHE_CLIP_NS) {
        errno = ERANGE;
        return -1;
    }

    size_t key = 0;
    size_t end = cache->count;
    uint64_t clip_end = start + ML_LIVE_CACHE_CLIP_NS;
    for (size_t i = 1; i < cache->count; i++) {
        const struct ml_live_au *au = ml_live_cache_at(cache, i);
        if (au->pts_ns >= clip_end) {
            end = i;
            break;
        }
        if (au->pts_ns <= start && (au->flags & ML_LIVE_AU_KEYFRAME))
            key = i;
    }
    *plan = (struct ml_live_plan){
        .first = key,
        .count = end - key,
        .decode_start_ns = ml_live_cache_at(cache, key)->pts_ns,
        .clip_start_ns = start,
        .still_time_ns = still_ns - start,
        .clip_end_ns = clip_end,
        .generation = cache->generation,
    };
    return 0;
}
