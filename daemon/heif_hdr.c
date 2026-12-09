/* Convert the ISP's 14-bit BGGR still to a 10-bit SDR stripe and a gain map.
 * The HDR rendering uses the same linear RGB and a fourfold display headroom.
 */
#include <math.h>
#include <stdint.h>

enum { GAIN_SCALE = 4, TRANSFER_STEPS = 4096, LENS_COLUMNS = 17, LENS_ROWS = 13 };

static float clamp(float value, float low, float high)
{
    return fminf(fmaxf(value, low), high);
}

static float sample(const uint16_t *raw, unsigned stride, unsigned height, int x, int y)
{
    /* Reflect the one-pixel border to keep its Bayer parity. */
    if (x < 0)
        x = 1;
    if (y < 0)
        y = 1;
    if ((unsigned)x >= stride)
        x = (int)stride - 2;
    if ((unsigned)y >= height)
        y = (int)height - 2;
    return raw[(unsigned)y * stride + (unsigned)x];
}

static void bayer_rgb(const uint16_t *raw, unsigned width, unsigned height, int x, int y,
                      const float *black, float white, float rgb[3])
{
    float center = sample(raw, width, height, x, y);
    float horizontal = (sample(raw, width, height, x - 1, y) +
                        sample(raw, width, height, x + 1, y)) * .5f;
    float vertical = (sample(raw, width, height, x, y - 1) +
                      sample(raw, width, height, x, y + 1)) * .5f;

    if ((x ^ y) & 1) {
        rgb[0] = y & 1 ? horizontal : vertical;
        rgb[1] = center;
        rgb[2] = y & 1 ? vertical : horizontal;
    } else {
        float diagonal = (sample(raw, width, height, x - 1, y - 1) +
                          sample(raw, width, height, x + 1, y - 1) +
                          sample(raw, width, height, x - 1, y + 1) +
                          sample(raw, width, height, x + 1, y + 1)) * .25f;
        rgb[0] = y & 1 ? center : diagonal;
        rgb[1] = (horizontal + vertical) * .5f;
        rgb[2] = y & 1 ? diagonal : center;
    }
    for (unsigned i = 0; i < 3; ++i)
        rgb[i] = clamp((rgb[i] - black[i]) / (white - black[i]), 0, 1);
}

static void lens_gains(const float *lens, float x, float y, float gain[3])
{
    unsigned column = (unsigned)x, row = (unsigned)y;
    float dx = x - column, dy = y - row;
    const float *above = lens + 3 * (row * LENS_COLUMNS + column);
    const float *below = above + 3 * LENS_COLUMNS;
    for (unsigned i = 0; i < 3; ++i) {
        float a = above[i] + dx * (above[i + 3] - above[i]);
        float b = below[i] + dx * (below[i + 3] - below[i]);
        gain[i] = a + dy * (b - a);
    }
}

static uint16_t yuv_word(float value, float low, float scale, float high)
{
    return (uint16_t)(clamp(low + value * scale, 64, high) + .5f) << 6;
}

int ml_heif_render_hdr_stripe(const uint16_t *raw, unsigned width, unsigned height,
                             unsigned start, unsigned rows, const float *matrix,
                             const float *lens, const float *black, float white,
                             uint16_t *y_plane, uint16_t *uv_plane, uint16_t *gain_plane)
{
    if (!raw || !matrix || !lens || !black || !y_plane || !uv_plane || !gain_plane ||
        width < 4 || width > 8192 || height < 4 || height > 6144 ||
        width % GAIN_SCALE || height % GAIN_SCALE || !rows ||
        start > height || rows > height - start || start % GAIN_SCALE || rows % GAIN_SCALE)
        return -1;
    float transfer[TRANSFER_STEPS + 1];
    for (unsigned i = 0; i <= TRANSFER_STEPS; ++i) {
        float linear = (float)i / TRANSFER_STEPS;
        transfer[i] = linear < .0031308f ? 12.92f * linear : 1.055f * powf(linear, 1.f / 2.4f) - .055f;
    }
    const unsigned gain_width = width / GAIN_SCALE;
    for (unsigned y = start; y < start + rows; y += 2) {
        for (unsigned x = 0; x < width; x += 2) {
            float factors[3];
            lens_gains(lens, (x + .5f) * (LENS_COLUMNS - 1) / width,
                       (y + .5f) * (LENS_ROWS - 1) / height, factors);
            float cb = 0, cr = 0;
            uint16_t *gain = gain_plane + (y / GAIN_SCALE) * gain_width + x / GAIN_SCALE;
            for (unsigned offset = 0; offset < 4; ++offset) {
                unsigned px = x + (offset & 1), py = y + (offset >> 1);
                float camera[3], rgb[3];
                bayer_rgb(raw, width, height, (int)px, (int)py, black, white, camera);
                for (unsigned i = 0; i < 3; ++i)
                    camera[i] *= factors[i];
                for (unsigned i = 0; i < 3; ++i)
                    rgb[i] = fmaxf(0, matrix[i * 3] * camera[0] +
                                  matrix[i * 3 + 1] * camera[1] + matrix[i * 3 + 2] * camera[2]);
                float peak = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
                if (peak > 4.f) {
                    for (unsigned i = 0; i < 3; ++i)
                        rgb[i] *= 4.f / peak;
                    peak = 4.f;
                }
                float shoulder = fmaxf(peak - .65f, 0);
                float sdr_peak = peak - shoulder * shoulder / (.35f + shoulder);
                float ratio = peak > 0 ? sdr_peak / peak : 1.f;
                for (unsigned i = 0; i < 3; ++i) {
                    unsigned index = (unsigned)(clamp(rgb[i] * ratio, 0, 1) * TRANSFER_STEPS + .5f);
                    rgb[i] = transfer[index];
                }

                float luma = .2126f * rgb[0] + .7152f * rgb[1] + .0722f * rgb[2];
                y_plane[(py - start) * width + px] = yuv_word(luma, 64, 876, 940);
                cb += (rgb[2] - luma) / 1.8556f;
                cr += (rgb[0] - luma) / 1.5748f;
                /* ISO gain-map maximum is 17/8 stops (also in the HEIF metadata). */
                float normalized_gain = clamp(-log2f(ratio) * (8.f / 17.f), 0, 1);
                *gain += (uint16_t)(normalized_gain * 876 + .5f);
            }
            unsigned uv = ((y - start) / 2) * width + x;
            uv_plane[uv] = yuv_word(cb * .25f, 512, 896, 960);
            uv_plane[uv + 1] = yuv_word(cr * .25f, 512, 896, 960);
        }
    }
    return 0;
}

void ml_heif_finish_hdr_map(uint16_t *luma, uint16_t *chroma, unsigned samples)
{
    for (unsigned i = 0; i < samples; ++i)
        luma[i] = (uint16_t)(64 + (luma[i] + 8) / 16) << 6;
    for (unsigned i = 0; i < samples / 2; ++i)
        chroma[i] = 512 << 6;
}
