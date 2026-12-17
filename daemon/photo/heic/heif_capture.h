#ifndef MAGICACTION5_HEIF_CAPTURE_H
#define MAGICACTION5_HEIF_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct ml_heif_colour {
    uint16_t primaries;
    uint16_t transfer;
    uint16_t matrix;
    bool full_range;
};

#define ML_HEIF_MAX_ANNEXB_BYTES (64U * 1024U * 1024U)
#define ML_HEIF_MAX_TILES 64U

struct ml_heif_tile {
    const uint8_t *annexb;
    size_t bytes;
};

/* Supply Annex B with one set of VPS/SPS/PPS followed by the first IRAP picture.
 * Extra pictures are ignored. The caller owns the output stream and publication.
 * Set colour to NULL to retain the bitstream's own colour signalling alone.
 * Returns 0 or -1 with errno. A write error can leave partial output.
 */
int ml_heif_write(FILE *out, const uint8_t *annexb, size_t bytes,
                  unsigned rotation_ccw_quarters, const struct ml_heif_colour *colour);

/* Inspect the same first picture before opening an output file. */
int ml_heif_dimensions(const uint8_t *annexb, size_t bytes,
                       uint32_t *width, uint32_t *height);

/* Compose a full still from independently decodable, equal-sized tiles. */
int ml_heif_write_grid(FILE *out, const struct ml_heif_tile *tiles,
                       unsigned columns, unsigned rows, uint32_t width, uint32_t height,
                       unsigned rotation_ccw_quarters, const struct ml_heif_colour *colour);

int ml_heif_write_grid_exif(FILE *out, const struct ml_heif_tile *tiles,
                            unsigned columns, unsigned rows, uint32_t width, uint32_t height,
                            unsigned rotation_ccw_quarters, const struct ml_heif_colour *colour,
                            const uint8_t *tiff, size_t tiff_bytes);

/* SDR still plus one small 8-bit HEVC thumbnail, linked to the primary grid. */
int ml_heif_write_grid_thumbnail(FILE *out, const struct ml_heif_tile *tiles,
                                  unsigned columns, unsigned rows, uint32_t width, uint32_t height,
                                  unsigned rotation_ccw_quarters, const uint8_t *tiff, size_t tiff_bytes,
                                  const struct ml_heif_tile *thumbnail);

/* Main10 base and gain, with an optional 8-bit preview of the base. */
int ml_heif_write_hdr_grid(FILE *out,const struct ml_heif_tile *tiles,unsigned columns,unsigned rows,
                           uint32_t width,uint32_t height,unsigned rotation,const uint8_t *tiff,
                           size_t tiff_bytes,const struct ml_heif_tile *gain,const struct ml_heif_tile *thumbnail);

void ml_heif_interleave_chroma(uint8_t *uv,const uint8_t *u,const uint8_t *v,size_t samples);

#endif
