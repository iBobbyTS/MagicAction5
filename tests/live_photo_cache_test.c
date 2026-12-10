#include "../daemon/photo/live_photo/live_photo_cache.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>

#define SECOND UINT64_C(1000000000)

static const uint8_t sample[] = {0, 0, 1, 0x26};

static uint64_t frame_time(unsigned frame)
{
    return 10 * SECOND + frame * SECOND / 30;
}

static void append_30_fps(struct ml_live_cache *cache, unsigned frame)
{
    assert(ml_live_cache_push(cache, sample, sizeof(sample), frame_time(frame),
                              frame_time(frame + 1) - frame_time(frame),
                              frame % 15 == 0 ? ML_LIVE_AU_KEYFRAME : 0) == 1);
}

static void exact_window_with_decode_preroll(void)
{
    struct ml_live_cache cache;
    struct ml_live_plan plan;
    ml_live_cache_init(&cache, ML_LIVE_CACHE_MAX_BYTES);
    for (unsigned i = 0; i <= 65; i++)
        append_30_fps(&cache, i);

    uint64_t shutter = frame_time(65);
    assert(ml_live_cache_plan(&cache, shutter, &plan) == 0);
    assert(plan.generation == cache.generation);
    assert(plan.decode_start_ns == frame_time(15));
    assert(plan.clip_start_ns == shutter - ML_LIVE_CACHE_PREROLL_NS);
    assert(plan.decode_start_ns < plan.clip_start_ns);
    assert(plan.still_time_ns == ML_LIVE_CACHE_PREROLL_NS);
    assert(plan.clip_end_ns == shutter + ML_LIVE_CACHE_PREROLL_NS);
    assert(plan.count == 51);
    assert((ml_live_cache_at(&cache, plan.first)->flags & ML_LIVE_AU_KEYFRAME) != 0);
    assert(ml_live_cache_at(&cache, plan.first + plan.count - 1)->pts_ns == shutter);
    assert(ml_live_cache_at(&cache, cache.count) == NULL);
    ml_live_cache_clear(&cache);
    assert(cache.count == 0 && cache.bytes == 0);
}

static void lowered_byte_cap_shortens_pre_roll(void)
{
    struct ml_live_cache cache;
    struct ml_live_plan plan;
    ml_live_cache_init(&cache, ML_LIVE_CACHE_MAX_BYTES);
    for (unsigned i = 0; i <= 60; i++)
        append_30_fps(&cache, i);

    ml_live_cache_set_limit(&cache, 31 * sizeof(sample));
    assert(cache.count == 31 && cache.bytes == 31 * sizeof(sample));
    assert(ml_live_cache_plan(&cache, frame_time(60), &plan) == 0);
    assert(plan.decode_start_ns == frame_time(30));
    assert(plan.clip_start_ns == frame_time(30));
    assert(plan.still_time_ns == SECOND);
    assert(plan.clip_end_ns == frame_time(60) + 2 * SECOND);

    ml_live_cache_set_limit(&cache, 0);
    assert(cache.count == 0 && cache.bytes == 0);
    assert(ml_live_cache_push(&cache, sample, sizeof(sample), 0, 1,
                              ML_LIVE_AU_KEYFRAME) == 0);
    assert(ml_live_cache_plan(&cache, frame_time(60), &plan) == -1);
    assert(errno == EAGAIN);
    ml_live_cache_clear(&cache);
}

static void discards_partial_gop_and_oversize(void)
{
    struct ml_live_cache cache;
    ml_live_cache_init(&cache, 3 * sizeof(sample));
    for (unsigned i = 0; i < 3; i++)
        append_30_fps(&cache, i);
    assert(ml_live_cache_push(&cache, sample, sizeof(sample), frame_time(3), 1, 0) == 0);
    assert(cache.bytes == 0 && cache.count == 0);
    append_30_fps(&cache, 15);

    ml_live_cache_set_limit(&cache, SIZE_MAX);
    assert(cache.limit == ML_LIVE_CACHE_MAX_BYTES);
    assert(ml_live_cache_push(&cache, sample, ML_LIVE_CACHE_MAX_AU_BYTES + 1,
                              frame_time(16), 1, ML_LIVE_AU_KEYFRAME) == 0);
    assert(cache.bytes == 0 && cache.count == 0);
    ml_live_cache_clear(&cache);
}

static void limits_records_and_wraps(void)
{
    struct ml_live_cache cache;
    uint8_t bytes[] = {0, 0, 1, 0};
    int wrapped = 0;
    ml_live_cache_init(&cache, ML_LIVE_CACHE_MAX_BYTES);
    for (unsigned i = 0; i < 1000; i++) {
        bytes[3] = (uint8_t)i;
        size_t before = cache.first;
        assert(ml_live_cache_push(&cache, bytes, sizeof(bytes), i * SECOND / 200, SECOND / 200,
                                  i % 16 == 0 ? ML_LIVE_AU_KEYFRAME : 0) == 1);
        assert(cache.count <= ML_LIVE_CACHE_MAX_AUS);
        assert(cache.bytes == cache.count * sizeof(bytes));
        assert(ml_live_cache_at(&cache, 0)->flags & ML_LIVE_AU_KEYFRAME);
        const struct ml_live_au *last = ml_live_cache_at(&cache, cache.count - 1);
        assert(last->pts_ns == i * SECOND / 200);
        bytes[3] = 0;
        assert(last->data[3] == (uint8_t)i);
        wrapped |= cache.first < before;
    }
    assert(wrapped);
    ml_live_cache_clear(&cache);
}

static void resets_on_clock_jump_and_checks_overflow(void)
{
    struct ml_live_cache cache;
    struct ml_live_plan plan;
    ml_live_cache_init(&cache, ML_LIVE_CACHE_MAX_BYTES);
    append_30_fps(&cache, 0);
    append_30_fps(&cache, 1);
    uint64_t generation = cache.generation;
    assert(ml_live_cache_push(&cache, sample, sizeof(sample), frame_time(1), 1, 0) == 0);
    assert(cache.count == 0 && cache.generation != generation);

    append_30_fps(&cache, 0);
    generation = cache.generation;
    assert(ml_live_cache_push(&cache, sample, sizeof(sample),
                              frame_time(0) + SECOND, 0, ML_LIVE_AU_KEYFRAME) == 1);
    assert(cache.count == 1 && cache.generation != generation);
    assert(ml_live_cache_plan(&cache, 15 * SECOND, &plan) == -1 && errno == EAGAIN);

    generation = cache.generation;
    assert(ml_live_cache_push(&cache, sample, sizeof(sample),
                              frame_time(0) + SECOND + 1, 1, ML_LIVE_AU_DISCONTINUITY) == 0);
    assert(cache.count == 0 && cache.generation != generation);
    assert(ml_live_cache_push(&cache, sample, sizeof(sample), UINT64_MAX - 1, 2,
                              ML_LIVE_AU_KEYFRAME) == -1 && errno == EINVAL);
    assert(ml_live_cache_push(&cache, sample, sizeof(sample), UINT64_MAX - 1, 0,
                              ML_LIVE_AU_KEYFRAME) == 1);
    assert(ml_live_cache_plan(&cache, UINT64_MAX - 1, &plan) == -1 && errno == ERANGE);
    ml_live_cache_clear(&cache);
}

int main(void)
{
    exact_window_with_decode_preroll();
    lowered_byte_cap_shortens_pre_roll();
    discards_partial_gop_and_oversize();
    limits_records_and_wraps();
    resets_on_clock_jump_and_checks_overflow();
    puts("Live Photo cache: 5 checks passed");
}
