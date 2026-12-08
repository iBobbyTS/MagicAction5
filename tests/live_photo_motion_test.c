#include "live_photo_motion.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 640, HEIGHT = 360, LUMA_SIZE = WIDTH * HEIGHT, FRAME_SIZE = LUMA_SIZE * 3 / 2 };

static void draw_background(uint8_t *frame)
{
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            frame[y * WIDTH + x] = 70 + (3 * (x / 14) + 5 * (y / 16) + ((x / 27) ^ (y / 23))) % 26;
    memset(frame + LUMA_SIZE, 128, FRAME_SIZE - LUMA_SIZE);
}

static void draw_object(uint8_t *frame, int left, int top, int width, int height, int bright, int u, int v)
{
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            frame[(top + y) * WIDTH + left + x] = bright + (11 * (x / 7) + 7 * (y / 8)) % 31;
    for (int y = 0; y < height / 2; ++y)
        for (int x = 0; x < width; x += 2) {
            uint8_t *uv = frame + LUMA_SIZE + (top / 2 + y) * WIDTH + (left & ~1) + x;
            uv[0] = u;
            uv[1] = v;
        }
}

static void check_midpoint(const uint8_t *first, const uint8_t *last, const uint8_t *expected, int pass_percent)
{
    uint8_t *middle = malloc(FRAME_SIZE);
    assert(middle);

    struct ml_motion *motion = ml_motion_fit(first, last, WIDTH, HEIGHT);
    assert(motion);
    ml_motion_render(motion, first, last, 128, middle);
    int intersection = 0, foreground = 0;
    for (int i = 0; i < LUMA_SIZE; ++i) {
        int target = expected[i] >= 154;
        int rendered = middle[i] >= 154;
        intersection += target && rendered;
        foreground += target || rendered;
    }
    assert(foreground);
    assert(intersection * 100 >= foreground * pass_percent);

    ml_motion_free(motion);
    free(middle);
}

static void translation(int left, int top, int width, int height, int dx, int dy, int pass_percent)
{
    uint8_t *frames = malloc(3 * FRAME_SIZE);
    assert(frames);
    for (int i = 0; i < 3; ++i) {
        uint8_t *frame = frames + i * FRAME_SIZE;
        draw_background(frame);
        draw_object(frame, left + dx * i / 2, top + dy * i / 2, width, height, 170, 100, 174);
    }
    check_midpoint(frames, frames + 2 * FRAME_SIZE, frames + FRAME_SIZE, pass_percent);
    free(frames);
}

static void opposing_translation(void)
{
    uint8_t *frames = malloc(3 * FRAME_SIZE);
    assert(frames);
    for (int i = 0; i < 3; ++i) {
        uint8_t *frame = frames + i * FRAME_SIZE;
        draw_background(frame);
        draw_object(frame, 86 + 64 * i, 58, 88, 88, 178, 83, 152);
        draw_object(frame, 422 - 56 * i, 206, 96, 80, 160, 173, 104);
    }
    check_midpoint(frames, frames + 2 * FRAME_SIZE, frames + FRAME_SIZE, 92);
    free(frames);
}

int main(void)
{
    translation(100, 92, 100, 88, 0, 0, 100);
    translation(100, 92, 100, 88, 144, 0, 90);
    translation(125, 96, 48, 40, 116, -28, 85);
    opposing_translation();
    return 0;
}
