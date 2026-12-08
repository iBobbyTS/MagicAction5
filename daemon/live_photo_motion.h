#ifndef ML_LIVE_MOTION_H
#define ML_LIVE_MOTION_H
#include <stdint.h>

struct ml_motion;
struct ml_motion *ml_motion_fit(const uint8_t *first, const uint8_t *last,
                               unsigned width, unsigned height);
void ml_motion_render(const struct ml_motion *motion, const uint8_t *first,
                      const uint8_t *last, unsigned phase, uint8_t *image);
void ml_motion_free(struct ml_motion *motion);
#endif
