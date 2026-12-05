#ifndef MAGICLAPSE_DLOG_TRANSFORM_H
#define MAGICLAPSE_DLOG_TRANSFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The source curve is the selected 257-knot firmware HLG table, in 10-bit
 * codes. Exposure is relative to the source's neutral 75% signal anchor. */
struct dlog_transform;
struct dlog_transform *dlog_transform_create(const uint16_t source_curve[257]);
void dlog_transform_destroy(struct dlog_transform *transform);

struct dlog_p010_plane {
    uint8_t *data;
    size_t size;
    size_t stride;
};

struct dlog_p010_frame {
    unsigned width;
    unsigned height;
    struct dlog_p010_plane y;
    struct dlog_p010_plane uv;
};

/* Convert two-row-aligned bands of disjoint, mapped P010 frames. Independent
 * bands may run in parallel. The caller owns mapping and DMA synchronization. */
bool dlog_transform_band(const struct dlog_transform *transform,
                         const struct dlog_p010_frame *input,
                         const struct dlog_p010_frame *output,
                         unsigned first_row, unsigned end_row);

#endif
