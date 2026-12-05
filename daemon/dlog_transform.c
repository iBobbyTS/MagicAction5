#include "dlog_transform.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DLOG_TABLE_STEPS 32768
#define DLOG_TABLE_MAX 6.0f
#define DLOG_CACHE_SIZE (1u << 14)

struct dlog_transform {
    float source_left[1024];
    float source_right[1024];
    float log[DLOG_TABLE_STEPS + 1];
};

struct dlog_sample {
    float y;
    float cb;
    float cr;
};

struct dlog_cache_entry {
    uint32_t key;
    struct dlog_sample value;
};

static float clamp(float value, float low, float high)
{
    return fminf(fmaxf(value, low), high);
}

static float inverse_code(const struct dlog_transform *t, float code)
{
    unsigned index = (unsigned)code;
    float fraction = code - (float)index;
    if (fraction == 0.0f)
        return (t->source_left[index] + t->source_right[index]) * 0.5f;
    return t->source_right[index] + fraction * (t->source_left[index + 1] - t->source_right[index]);
}

static float log_curve(float x)
{
    if (x <= 0.0078f)
        return clamp(6.025f * x + 0.0929f, 0.0f, 1.0f);
    return clamp(0.256663f * log10f(0.9892f * x + 0.0108f) + 0.584555f, 0.0f, 1.0f);
}

struct dlog_transform *dlog_transform_create(const uint16_t source_curve[257])
{
    if (!source_curve || source_curve[0] > 4 || source_curve[256] != 1023)
        return NULL;
    for (unsigned i = 1; i <= 256; i++) {
        if (source_curve[i] < source_curve[i - 1] || source_curve[i] > 1023)
            return NULL;
    }

    struct dlog_transform *t = malloc(sizeof(*t));
    if (!t)
        return NULL;
    unsigned knot = 0;
    for (unsigned code = 0; code <= 1023; code++) {
        while (source_curve[knot] < code)
            knot++;
        if (source_curve[knot] == code) {
            t->source_left[code] = (float)knot;
            while (knot < 256 && source_curve[knot + 1] == code)
                knot++;
            t->source_right[code] = (float)knot;
        } else if (knot == 0) {
            t->source_left[code] = 0.0f;
            t->source_right[code] = 0.0f;
        } else {
            float previous = (float)source_curve[knot - 1];
            float fractional_knot = (float)(knot - 1) + ((float)code - previous) / ((float)source_curve[knot] - previous);
            t->source_left[code] = fractional_knot;
            t->source_right[code] = fractional_knot;
        }
    }
    const float neutral_anchor = inverse_code(t, 0.75f * 1023.0f);
    if (neutral_anchor < 16.0f) {
        free(t);
        return NULL;
    }
    const float scale = 1.0f / neutral_anchor;
    for (unsigned code = 0; code <= 1023; code++) {
        t->source_left[code] *= scale;
        t->source_right[code] *= scale;
    }
    for (unsigned i = 0; i <= DLOG_TABLE_STEPS; i++)
        t->log[i] = log_curve((float)i * (DLOG_TABLE_MAX / DLOG_TABLE_STEPS));
    return t;
}

void dlog_transform_destroy(struct dlog_transform *transform)
{
    free(transform);
}

static float encode_log(const struct dlog_transform *t, float value)
{
    if (value <= 0.008f || value >= DLOG_TABLE_MAX)
        return log_curve(value);
    float x = value * (DLOG_TABLE_STEPS / DLOG_TABLE_MAX);
    unsigned first = (unsigned)x;
    if (first >= DLOG_TABLE_STEPS)
        return t->log[DLOG_TABLE_STEPS];
    return t->log[first] + (x - (float)first) * (t->log[first + 1] - t->log[first]);
}

static struct dlog_sample convert_pixel(const struct dlog_transform *t, unsigned luma, float cb, float cr)
{
    const float y = ((float)luma - 64.0f) * (1.0f / 876.0f);
    const float r = y + 1.4746f * cr;
    const float b = y + 1.8814f * cb;
    const float g = (y - 0.2627f * r - 0.0593f * b) * (1.0f / 0.6780f);
    const float lr = inverse_code(t, clamp(r, 0.0f, 1.0f) * 1023.0f);
    const float lg = inverse_code(t, clamp(g, 0.0f, 1.0f) * 1023.0f);
    const float lb = inverse_code(t, clamp(b, 0.0f, 1.0f) * 1023.0f);

    /* Linear BT.2020 D65 to DJI D-Gamut D65. The output uses the 709
     * coefficients solely to pack D-Log R'G'B' as limited-range Y'CbCr. */
    const float dr = encode_log(t, 0.9859064221f * lr - 0.0483248346f * lg + 0.0624184087f * lb);
    const float dg = encode_log(t, -0.0184274353f * lr + 0.8603751659f * lg + 0.1580522805f * lb);
    const float db = encode_log(t, 0.0138334259f * lr + 0.0829459801f * lg + 0.9032205939f * lb);
    const float log_y = 0.2126f * dr + 0.7152f * dg + 0.0722f * db;
    return (struct dlog_sample){log_y, (db - log_y) * (1.0f / 1.8556f), (dr - log_y) * (1.0f / 1.5748f)};
}

static struct dlog_sample cached_pixel(const struct dlog_transform *t,
                                       struct dlog_cache_entry *cache,
                                       uint32_t chroma_key, unsigned luma, float cb, float cr)
{
    if (!cache)
        return convert_pixel(t, luma, cb, cr);
    const uint32_t key = chroma_key | luma;
    const uint32_t hash = (key ^ (key >> 13)) * UINT32_C(0x85ebca6b);
    struct dlog_cache_entry *entry = &cache[hash & (DLOG_CACHE_SIZE - 1)];
    if (entry->key != key) {
        entry->value = convert_pixel(t, luma, cb, cr);
        entry->key = key;
    }
    return entry->value;
}

static uint16_t pack(float value, float scale, float zero, float maximum)
{
    return (uint16_t)((unsigned)lrintf(clamp(zero + scale * value, 64.0f, maximum)) << 6);
}

static bool valid_plane(const struct dlog_p010_plane *plane, size_t line, unsigned rows)
{
    return plane->data && (uintptr_t)plane->data % 2 == 0 && plane->stride % 2 == 0 &&
           plane->stride >= line && plane->size >= line && (size_t)(rows - 1) <= (plane->size - line) / plane->stride;
}

static bool separate_planes(const struct dlog_p010_plane *a, const struct dlog_p010_plane *b)
{
    const uintptr_t ua = (uintptr_t)a->data;
    const uintptr_t ub = (uintptr_t)b->data;
    return ua < ub ? a->size <= ub - ua : b->size <= ua - ub;
}

bool dlog_transform_band(const struct dlog_transform *t,
                         const struct dlog_p010_frame *in, const struct dlog_p010_frame *out,
                         unsigned first, unsigned end)
{
    if (!t || !in || !out || in->width != out->width || in->height != out->height ||
        in->width < 2 || in->height < 2 || in->width > 4096 || in->height > 3072 ||
        ((in->width | in->height | first | end) & 1) || end <= first || end > in->height)
        return false;
    const size_t line = (size_t)in->width * sizeof(uint16_t);
    const unsigned chroma_rows = in->height / 2;
    if (!valid_plane(&in->y, line, in->height) || !valid_plane(&in->uv, line, chroma_rows) ||
        !valid_plane(&out->y, line, out->height) || !valid_plane(&out->uv, line, chroma_rows) ||
        !separate_planes(&in->y, &in->uv) || !separate_planes(&out->y, &out->uv) ||
        !separate_planes(&in->y, &out->y) || !separate_planes(&in->uv, &out->uv) ||
        !separate_planes(&in->y, &out->uv) || !separate_planes(&in->uv, &out->y))
        return false;

    struct dlog_cache_entry *cache = malloc(DLOG_CACHE_SIZE * sizeof(*cache));
    if (cache)
        memset(cache, 0xff, DLOG_CACHE_SIZE * sizeof(*cache));
    for (unsigned y = first; y < end; y += 2) {
        const uint16_t *top = (const uint16_t *)(in->y.data + y * in->y.stride);
        const uint16_t *bottom = (const uint16_t *)(in->y.data + (y + 1) * in->y.stride);
        const uint16_t *uv = (const uint16_t *)(in->uv.data + (y / 2) * in->uv.stride);
        uint16_t *top_out = (uint16_t *)(out->y.data + y * out->y.stride);
        uint16_t *bottom_out = (uint16_t *)(out->y.data + (y + 1) * out->y.stride);
        uint16_t *uv_out = (uint16_t *)(out->uv.data + (y / 2) * out->uv.stride);
        for (unsigned x = 0; x < in->width; x += 2) {
            const unsigned cb_code = uv[x] >> 6;
            const unsigned cr_code = uv[x + 1] >> 6;
            const uint32_t chroma_key = (cb_code << 10) | (cr_code << 20);
            const float cb = ((float)cb_code - 512.0f) * (1.0f / 896.0f);
            const float cr = ((float)cr_code - 512.0f) * (1.0f / 896.0f);
            const struct dlog_sample a = cached_pixel(t, cache, chroma_key, top[x] >> 6, cb, cr);
            const struct dlog_sample b = cached_pixel(t, cache, chroma_key, top[x + 1] >> 6, cb, cr);
            const struct dlog_sample c = cached_pixel(t, cache, chroma_key, bottom[x] >> 6, cb, cr);
            const struct dlog_sample d = cached_pixel(t, cache, chroma_key, bottom[x + 1] >> 6, cb, cr);
            top_out[x] = pack(a.y, 876.0f, 64.0f, 940.0f);
            top_out[x + 1] = pack(b.y, 876.0f, 64.0f, 940.0f);
            bottom_out[x] = pack(c.y, 876.0f, 64.0f, 940.0f);
            bottom_out[x + 1] = pack(d.y, 876.0f, 64.0f, 940.0f);
            uv_out[x] = pack((a.cb + b.cb + c.cb + d.cb) * 0.25f, 896.0f, 512.0f, 960.0f);
            uv_out[x + 1] = pack((a.cr + b.cr + c.cr + d.cr) * 0.25f, 896.0f, 512.0f, 960.0f);
        }
    }
    free(cache);
    return true;
}
