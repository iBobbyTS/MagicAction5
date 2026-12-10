#ifndef ML_HEIF_RAW_BLOCKS_H
#define ML_HEIF_RAW_BLOCKS_H

#include <stddef.h>

#include "heif_direct_layout.h"

struct ml_heif_burst_plan;

int ml_heif_burst_raw_stage(const char *path, const unsigned char *pixels, size_t size,
                            const struct ml_heif_direct_layout *layout, unsigned (*available)(void));
int ml_heif_restore_raw_blocks(int input, int output, size_t extent);
int ml_heif_stage_compact_nv21(int fd, const unsigned char *pixels,
                               const struct ml_heif_direct_layout *layout,
                               const struct ml_heif_burst_plan *plan, size_t limit,
                               uint64_t (*queue_space)(const struct ml_heif_burst_plan *),
                               unsigned (*available)(void));

#endif
