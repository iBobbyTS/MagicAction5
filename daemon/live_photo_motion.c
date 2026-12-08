#include "live_photo_motion.h"
#include <stddef.h>
#include <stdlib.h>

enum {
    REDUCE = 4, TILE = 32, PERIOD = 256, SEARCH = 24, LOCAL_REACH = 48, PROJECTION = 4,
    GLOBAL_RESIDUAL_LIMIT = 20, REFINE_RESIDUAL_LIMIT = 45, MAX_LUMA = 255,
};
struct vector {
    int x, y;
};

struct ml_motion {
    int w, h, columns, rows;
    struct vector global[2];
    /* Forward and backward regular fields, followed by the two wider fields. */
    struct vector field[];
};

static int limit(int x, int low, int high) { return x < low ? low : x > high ? high : x; }

static void reduce(const uint8_t *raw, uint8_t *reduced, unsigned w, unsigned h)
{
    unsigned pitch = w / REDUCE;
    for (unsigned y = 0; y < h / REDUCE; ++y)
        for (unsigned x = 0; x < pitch; ++x) {
            unsigned sum = 0;
            for (unsigned row = 0; row < REDUCE; ++row)
                for (unsigned col = 0; col < REDUCE; ++col)
                    sum += raw[(size_t)(REDUCE * y + row) * w + REDUCE * x + col];
            reduced[(size_t)y * pitch + x] = (uint8_t)(sum / (REDUCE * REDUCE));
        }
}

static int error(const uint8_t *a, const uint8_t *b, int w, int h, int x, int y, struct vector offset,
                 int radius, int step, int residual_limit)
{
    int sum = 0;
    int samples = 0;
    for (int sy = y - radius; sy < y + radius; sy += step) {
        if (sy < 0 || sy >= h || sy + offset.y < 0 || sy + offset.y >= h)
            continue;
        for (int sx = x - radius; sx < x + radius; sx += step) {
            if (sx < 0 || sx >= w || sx + offset.x < 0 || sx + offset.x >= w)
                continue;
            int residual = abs(a[sy * w + sx] - b[(sy + offset.y) * w + sx + offset.x]);
            sum += residual < residual_limit ? residual : residual_limit;
            ++samples;
        }
    }
    return samples >= (radius / step) * (radius / step) ? sum * 16 / samples : 4096;
}

static struct vector search(const uint8_t *a, const uint8_t *b, int w, int h, int x, int y,
                            struct vector center, int radius, int reach, int stride, int sample_step,
                            int residual_limit)
{
    struct vector best = center;
    int cost = error(a, b, w, h, x, y, center, radius, sample_step, residual_limit);
    for (int dy = -reach; dy <= reach; dy += stride)
        for (int dx = -reach; dx <= reach; dx += stride) {
            struct vector candidate = {center.x + dx, center.y + dy};
            int adjusted = error(a, b, w, h, x, y, candidate, radius, sample_step, residual_limit) +
                           2 * (abs(dx) + abs(dy));
            if (adjusted < cost) {
                best = candidate;
                cost = adjusted;
            }
        }
    return best;
}

static struct vector fit_direction(const uint8_t *a, const uint8_t *b, const struct ml_motion *motion,
                                   struct vector *field, struct vector *projection)
{
    int w = motion->w / REDUCE, h = motion->h / REDUCE;
    struct vector zero = {0, 0};
    int middle = (h < w ? h : w) / 2;
    /* Moving foreground and disoccluded regions should have limited influence
     * on the overall alignment. The local searches can still follow them. */
    struct vector overview = search(a, b, w, h, w / 2, h / 2, zero, middle, SEARCH, 4, 6, GLOBAL_RESIDUAL_LIMIT);
    overview = search(a, b, w, h, w / 2, h / 2, overview, middle, 4, 1, 6, GLOBAL_RESIDUAL_LIMIT);
    for (int gy = 0; gy < motion->rows; ++gy)
        for (int gx = 0; gx < motion->columns; ++gx) {
            int x = limit((TILE * gx + TILE / 2) / REDUCE, 0, w - 1);
            int y = limit((TILE * gy + TILE / 2) / REDUCE, 0, h - 1);
            struct vector match = search(a, b, w, h, x, y, overview, 6, SEARCH, 3, 2, MAX_LUMA);
            match = search(a, b, w, h, x, y, match, 6, 3, 1, 1, MAX_LUMA);
            int tile = gy * motion->columns + gx;
            field[tile] = (struct vector){match.x * REDUCE, match.y * REDUCE};
            if (error(a, b, w, h, x, y, overview, 10, 3, MAX_LUMA) < 64) {
                projection[tile] = (struct vector){overview.x * REDUCE, overview.y * REDUCE};
                continue;
            }
            match = search(a, b, w, h, x, y, overview, 10, LOCAL_REACH, 3, 3, MAX_LUMA);
            match = search(a, b, w, h, x, y, match, 10, 3, 1, 2, MAX_LUMA);
            projection[tile] = (struct vector){match.x * REDUCE, match.y * REDUCE};
        }
    return (struct vector){overview.x * REDUCE, overview.y * REDUCE};
}

/* Refine already-moving tiles at decoded-frame resolution so the endpoint
 * agreement check can retain edges that fell between quarter-size pixels. */
static void refine_projection(const uint8_t *a, const uint8_t *b, const struct ml_motion *m,
                              struct vector *field, struct vector global)
{
    for (int gy = 0; gy < m->rows; ++gy)
        for (int gx = 0; gx < m->columns; ++gx) {
            struct vector *offset = &field[gy * m->columns + gx];
            if (abs(offset->x - global.x) + abs(offset->y - global.y) < 14)
                continue;
            int x = gx * TILE + TILE / 2, y = gy * TILE + TILE / 2;
            *offset = search(a, b, m->w, m->h, x, y, *offset, 24, REDUCE, 2, 3, REFINE_RESIDUAL_LIMIT);
            *offset = search(a, b, m->w, m->h, x, y, *offset, 24, 1, 1, 3, REFINE_RESIDUAL_LIMIT);
        }
}

struct ml_motion *ml_motion_fit(const uint8_t *first, const uint8_t *last, unsigned w, unsigned h)
{
    if (!first || !last || w < 32 || h < 32 || w > 1280 || h > 720 || (w | h) % REDUCE)
        return NULL;
    int nx = (w + TILE - 1) / TILE, ny = (h + TILE - 1) / TILE;
    size_t cells = (size_t)nx * ny;
    size_t area = (size_t)(w / REDUCE) * (h / REDUCE);
    struct ml_motion *motion = malloc(sizeof(*motion) + 4 * cells * sizeof(struct vector));
    uint8_t *small = malloc(2 * area);
    if (!motion || !small) {
        free(motion);
        free(small);
        return NULL;
    }
    *motion = (struct ml_motion){.w = (int)w, .h = (int)h, .columns = nx, .rows = ny};
    reduce(first, small, w, h);
    reduce(last, small + area, w, h);
    motion->global[0] = fit_direction(small, small + area, motion, motion->field, motion->field + 2 * cells);
    motion->global[1] =
        fit_direction(small + area, small, motion, motion->field + cells, motion->field + 3 * cells);
    free(small);
    refine_projection(first, last, motion, motion->field + 2 * cells, motion->global[0]);
    refine_projection(last, first, motion, motion->field + 3 * cells, motion->global[1]);
    return motion;
}

static struct vector motion_at(const struct ml_motion *m, const struct vector *field, int x, int y)
{
    int dx = limit(x - TILE / 2, 0, (m->columns - 1) * TILE);
    int dy = limit(y - TILE / 2, 0, (m->rows - 1) * TILE);
    int gx = dx / TILE, gy = dy / TILE;
    int rx = dx % TILE, ry = dy % TILE;
    const struct vector *p = &field[gy * m->columns + gx];
    if (!rx && !ry)
        return *p;
    int step_x = rx != 0;
    int step_y = ry ? m->columns : 0;
    int wa = (TILE - rx) * (TILE - ry), wb = rx * (TILE - ry), wc = (TILE - rx) * ry, wd = rx * ry;
    return (struct vector){
        (wa * p->x + wb * p[step_x].x + wc * p[step_y].x + wd * p[step_y + step_x].x) / (TILE * TILE),
        (wa * p->y + wb * p[step_x].y + wc * p[step_y].y + wd * p[step_y + step_x].y) / (TILE * TILE)};
}

static int sample(const uint8_t *plane, int pitch, int width, int height, int spacing, int x, int y,
                  int channel)
{
    x = limit(x, 0, (width - 1) * PERIOD);
    y = limit(y, 0, (height - 1) * PERIOD);
    int ix = x / PERIOD, iy = y / PERIOD, rx = x % PERIOD, ry = y % PERIOD;
    const uint8_t *p = plane + iy * pitch + ix * spacing + channel;
    int j = rx ? spacing : 0, k = ry ? pitch : 0;
    int top = p[0] * (PERIOD - rx) + p[j] * rx;
    int bottom = p[k] * (PERIOD - rx) + p[k + j] * rx;
    return (top * (PERIOD - ry) + bottom * ry + PERIOD * PERIOD / 2) / (PERIOD * PERIOD);
}

struct projection {
    int16_t x, y;
    uint16_t score;
};

static int read_luma(const struct ml_motion *m, const uint8_t *plane, int x, int y)
{
    return plane[y * m->w + x];
}

/* Near a moving edge, interpolation can average in the stationary neighbor.
 * Accept an actual nearby match, then verify its projected pixels separately.
 */
static int reverse_agreement(const struct ml_motion *m, const struct vector *reverse, int x, int y,
                             struct vector forward)
{
    if (x < 0 || x >= m->w || y < 0 || y >= m->h)
        return 0;
    int max_x = limit((x + TILE / 2) / TILE, 0, m->columns - 1);
    int max_y = limit((y + TILE / 2) / TILE, 0, m->rows - 1);
    for (int gy = limit((y - TILE / 2) / TILE, 0, max_y); gy <= max_y; ++gy)
        for (int gx = limit((x - TILE / 2) / TILE, 0, max_x); gx <= max_x; ++gx) {
            struct vector u = reverse[gy * m->columns + gx];
            if (abs(forward.x + u.x) + abs(forward.y + u.y) <= 16)
                return 1;
        }
    return 0;
}

static void project_direction(const struct ml_motion *m, const uint8_t *a, const uint8_t *b, int phase,
                              int direction, struct projection *map)
{
    const int cells = m->columns * m->rows;
    const struct vector *field = m->field + (2 + direction) * cells;
    const struct vector *inverse = m->field + (3 - direction) * cells;
    const struct vector global = m->global[direction];
    const struct vector opposite = m->global[1 - direction];
    const int grid = m->w / PROJECTION;
    for (int gy = 0; gy < m->rows; ++gy)
        for (int gx = 0; gx < m->columns; ++gx) {
            struct vector d = field[gy * m->columns + gx];
            if (abs(d.x - global.x) + abs(d.y - global.y) < 14)
                continue;
            int tile_x = gx * TILE + TILE / 2, tile_y = gy * TILE + TILE / 2;
            if (!reverse_agreement(m, inverse, tile_x + d.x, tile_y + d.y, d))
                continue;
            int x0 = tile_x + d.x * phase / PERIOD, y0 = tile_y + d.y * phase / PERIOD;
            int dx = d.x * phase / PERIOD, dy = d.y * phase / PERIOD;
            for (int j = limit((y0 - TILE) / PROJECTION, 0, m->h / PROJECTION);
                 j < limit((y0 + TILE) / PROJECTION + 1, 0, m->h / PROJECTION); ++j)
                for (int i = limit((x0 - TILE) / PROJECTION, 0, grid);
                     i < limit((x0 + TILE) / PROJECTION + 1, 0, grid); ++i) {
                    int x = i * PROJECTION + PROJECTION / 2, y = j * PROJECTION + PROJECTION / 2;
                    int xa = x - dx, ya = y - dy;
                    int xb = xa + d.x, yb = ya + d.y;
                    if (xa < 0 || ya < 0 || xa >= m->w || ya >= m->h || xb < 0 || yb < 0 || xb >= m->w ||
                        yb >= m->h)
                        continue;
                    /* Both endpoint neighborhoods must support this motion. */
                    int va = read_luma(m, a, xa, ya), vb = read_luma(m, b, xb, yb);
                    int mismatch = abs(va - vb);
                    if (mismatch > 20)
                        continue;
                    int support = mismatch * 2, count = 2;
                    if (xa >= 4 && ya >= 4 && xb >= 4 && yb >= 4 && xa + 4 < m->w && ya + 4 < m->h &&
                        xb + 4 < m->w && yb + 4 < m->h) {
                        support += abs(read_luma(m, a, xa - 4, ya) - read_luma(m, b, xb - 4, yb));
                        support += abs(read_luma(m, a, xa + 4, ya) - read_luma(m, b, xb + 4, yb));
                        support += abs(read_luma(m, a, xa, ya - 4) - read_luma(m, b, xb, yb - 4));
                        support += abs(read_luma(m, a, xa, ya + 4) - read_luma(m, b, xb, yb + 4));
                        count += 4;
                    }
                    mismatch = support / count;
                    if (mismatch > 14)
                        continue;
                    size_t uv = (size_t)m->w * m->h;
                    const uint8_t *uv_a = a + uv + (ya / 2) * m->w + (xa & ~1);
                    const uint8_t *uv_b = b + uv + (yb / 2) * m->w + (xb & ~1);
                    int chroma_error = abs(uv_a[0] - uv_b[0]) + abs(uv_a[1] - uv_b[1]);
                    if (chroma_error > 26)
                        continue;
                    int agx = limit(x - global.x * phase / PERIOD, 0, m->w - 1);
                    int agy = limit(y - global.y * phase / PERIOD, 0, m->h - 1);
                    int bgx = limit(x - opposite.x * (PERIOD - phase) / PERIOD, 0, m->w - 1);
                    int bgy = limit(y - opposite.y * (PERIOD - phase) / PERIOD, 0, m->h - 1);
                    /* Use the wider fit only where it adds a local change
                     * beyond the whole-frame motion. */
                    int change = abs(va - read_luma(m, a, agx, agy)) + abs(vb - read_luma(m, b, bgx, bgy));
                    int score = change - 4 * mismatch - chroma_error - (abs(x - x0) + abs(y - y0)) / 2;
                    if (score > 16 && score > map[j * grid + i].score) {
                        int sign = direction ? -1 : 1;
                        map[j * grid + i] = (struct projection){sign * d.x, sign * d.y, score};
                    }
                }
        }
}

static void render_plane(const struct ml_motion *m, const uint8_t *a, const uint8_t *b, unsigned phase,
                         uint8_t *out, int chroma, const struct projection *map)
{
    int factor = 1 + chroma;
    int w = m->w / factor, h = m->h / factor;
    const struct vector *f = m->field;
    const struct vector *r = f + m->columns * m->rows;
    int later = PERIOD - (int)phase;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int px = x * factor, py = y * factor;
            struct vector u, v;
            const struct projection *p =
                map ? map + (py / PROJECTION) * (m->w / PROJECTION) + px / PROJECTION : NULL;
            if (p && p->score) {
                u = (struct vector){p->x, p->y};
                v = (struct vector){-p->x, -p->y};
            } else {
                u = motion_at(m, f, px, py);
                v = motion_at(m, r, px, py);
                u = motion_at(m, f, px - u.x * (int)phase / PERIOD, py - u.y * (int)phase / PERIOD);
                v = motion_at(m, r, px - v.x * later / PERIOD, py - v.y * later / PERIOD);
            }
            for (int c = 0; c < factor; ++c) {
                int va = sample(a, m->w, w, h, factor, x * PERIOD - u.x * (int)phase / factor,
                                y * PERIOD - u.y * (int)phase / factor, c);
                int vb = sample(b, m->w, w, h, factor, x * PERIOD - v.x * later / factor,
                                y * PERIOD - v.y * later / factor, c);
                out[y * m->w + x * factor + c] =
                    (uint8_t)((va * later + vb * (int)phase + PERIOD / 2) / PERIOD);
            }
        }
}

void ml_motion_render(const struct ml_motion *m, const uint8_t *first, const uint8_t *last, unsigned phase,
                      uint8_t *image)
{
    size_t luma = (size_t)m->w * m->h;
    /* Move compatible source tiles into the intermediate frame. An inverse
     * lookup by itself misses objects that are outside that position in both
     * recorded frames. The coarse map is at most 345600 bytes at 1280×720. */
    struct projection *map = calloc(luma / (PROJECTION * PROJECTION), sizeof(*map));
    if (map) {
        project_direction(m, first, last, phase, 0, map);
        project_direction(m, last, first, PERIOD - phase, 1, map);
    }
    render_plane(m, first, last, phase, image, 0, map);
    render_plane(m, first + luma, last + luma, phase, image + luma, 1, map);
    free(map);
}

void ml_motion_free(struct ml_motion *motion) { free(motion); }
