/* Restore the AC204 low-rate proxy (NV12, BT.709 limited range) with the
 * same official 3D LUT as the restored viewfinder. Pure row-range function:
 * the device caller maps the buffer and splits rows across its workers. */
#ifndef MAGIC_PROXY_RESTORE_H
#define MAGIC_PROXY_RESTORE_H
#include <stddef.h>
#include <stdint.h>

struct ml_proxy_lut {
    unsigned edge;          /* 17, 33 or 65 */
    const uint8_t *rgb;     /* node = rgb + 3 * (r + edge * (g + edge * b)) */
};

/* [y0, y1) must be even and lie within the image; width must be even. */
/* Same-process state of the device hook in video_proxy_restore.c. */
int ml_proxy_restore_intended(int profile);
int ml_proxy_restore_active(void);

void ml_proxy_restore_rows(const struct ml_proxy_lut *lut, uint8_t *y, size_t y_stride,
                           uint8_t *uv, size_t uv_stride, unsigned width, unsigned y0, unsigned y1);
#endif
