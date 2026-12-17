#include "proxy_restore.h"

/* Tetrahedral interpolation: the four corners of the cell that contains the
 * point, ordered along the path from c000 to c111 through the two largest
 * fractional coordinates. Nodes are full-range RGB; input is clamped. */
static void lookup(const struct ml_proxy_lut *lut, float r, float g, float b, float out[3])
{
    unsigned edge = lut->edge, last = edge - 1;
    float fr = r * last, fg = g * last, fb = b * last;
    unsigned r0 = (unsigned)fr, g0 = (unsigned)fg, b0 = (unsigned)fb;
    if (r0 > last - 1) r0 = last - 1;
    if (g0 > last - 1) g0 = last - 1;
    if (b0 > last - 1) b0 = last - 1;
    fr -= r0; fg -= g0; fb -= b0;
    const uint8_t *c000 = lut->rgb + 3 * (r0 + edge * (g0 + edge * b0));
    const uint8_t *c100 = c000 + 3;
    const uint8_t *c010 = c000 + 3 * edge;
    const uint8_t *c001 = c000 + 3 * edge * edge;
    const uint8_t *c110 = c100 + 3 * edge;
    const uint8_t *c101 = c100 + 3 * edge * edge;
    const uint8_t *c011 = c010 + 3 * edge * edge;
    const uint8_t *c111 = c110 + 3 * edge * edge;
    const uint8_t *ca, *cb;
    float wa, wb;
    if (fr >= fg) {
        if (fg >= fb)      { ca = c100; cb = c110; wa = fr; wb = fg; }
        else if (fr >= fb) { ca = c100; cb = c101; wa = fr; wb = fb; }
        else               { ca = c001; cb = c101; wa = fb; wb = fr; }
    } else {
        if (fr >= fb)      { ca = c010; cb = c110; wa = fg; wb = fr; }
        else if (fg >= fb) { ca = c010; cb = c011; wa = fg; wb = fb; }
        else               { ca = c001; cb = c011; wa = fb; wb = fg; }
    }
    float rest = fr + fg + fb - wa - wb;
    for (unsigned i = 0; i < 3; i++) {
        float c0 = c000[i], c1 = ca[i], c2 = cb[i], c3 = c111[i];
        out[i] = (c0 + wa * (c1 - c0) + wb * (c2 - c1) + rest * (c3 - c2)) * (1.f / 255.f);
    }
}

static inline uint8_t code(float value)
{
    int v = (int)(value + 0.5f);
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

void ml_proxy_restore_rows(const struct ml_proxy_lut *lut, uint8_t *y, size_t y_stride,
                           uint8_t *uv, size_t uv_stride, unsigned width, unsigned y0, unsigned y1)
{
    for (unsigned row = y0; row < y1; row += 2) {
        uint8_t *plane[2] = { y + row * y_stride, y + (row + 1) * y_stride };
        uint8_t *chroma = uv + (row >> 1) * uv_stride;
        for (unsigned x = 0; x < width; x += 2) {
            float cb = (chroma[x] - 128) * (1.f / 224.f), cr = (chroma[x + 1] - 128) * (1.f / 224.f);
            float add_r = 1.5748f * cr, add_g = -0.187324f * cb - 0.468124f * cr, add_b = 1.8556f * cb;
            float sum_cb = 0.f, sum_cr = 0.f;
            for (unsigned p = 0; p < 4; p++) {
                uint8_t *pixel = plane[p >> 1] + x + (p & 1);
                float luma = (*pixel - 16) * (1.f / 219.f);
                float r = luma + add_r, g = luma + add_g, b = luma + add_b;
                float out[3];
                lookup(lut, r < 0.f ? 0.f : r > 1.f ? 1.f : r, g < 0.f ? 0.f : g > 1.f ? 1.f : g,
                       b < 0.f ? 0.f : b > 1.f ? 1.f : b, out);
                float yo = 0.2126f * out[0] + 0.7152f * out[1] + 0.0722f * out[2];
                sum_cb += (out[2] - yo) * (1.f / 1.8556f);
                sum_cr += (out[0] - yo) * (1.f / 1.5748f);
                *pixel = code(16.f + 219.f * yo);
            }
            chroma[x] = code(128.f + 224.f * sum_cb * 0.25f);
            chroma[x + 1] = code(128.f + 224.f * sum_cr * 0.25f);
        }
    }
}
