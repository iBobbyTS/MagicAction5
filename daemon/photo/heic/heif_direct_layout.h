#ifndef ML_HEIF_DIRECT_LAYOUT_H
#define ML_HEIF_DIRECT_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

struct ml_heif_direct_layout {
    uint16_t width, height, stride, y_rows, uv_rows;
    uint16_t raw_width, raw_height, proxy_width;
};

/* Live CamX format-4 layouts on AC204. The UV plane starts after padded luma. */
static inline const struct ml_heif_direct_layout *ml_heif_direct_layout(unsigned width, unsigned height)
{
    static const struct ml_heif_direct_layout layouts[] = {
        {3648, 2736, 3648, 2752, 1408, 4096, 3072, 960},
        {4000, 2256, 4032, 2304, 1152, 4096, 3072, 1280},
        {7296, 5472, 7296, 5504, 2752, 8192, 6144, 960},
        {8000, 4512, 8000, 4544, 2304, 8192, 6144, 1280},
    };
    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); ++i)
        if (width == layouts[i].width && height == layouts[i].height)
            return &layouts[i];
    return NULL;
}

#endif
