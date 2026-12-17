/* DNG Compression=7, 14-bit SOF3. Encode independent full-width CFA tiles.
 * Input and output are distinct, unpublished files: a failed tile must never
 * destroy the only uncompressed copy or the input to HDR rendering. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct category {
    unsigned code, length;
};

static unsigned category(int difference)
{
    return difference ? 32u - __builtin_clz((unsigned)abs(difference)) : 0;
}

/* Include even unused categories so the sampled histogram need not see every
 * possible delta. Symbol 15 is a dummy, sorted last to reserve the all-ones
 * code for JPEG padding. With 16 leaves the longest code is at most 15 bits. */
static void huffman(const uint16_t *pixels, unsigned count,
                    struct category table[16], uint8_t *dht)
{
    unsigned freq[16], members[16];
    for (unsigned i = 0; i < 16; i++) {
        freq[i] = i == 15 ? 0 : 1;
        members[i] = 1u << i;
    }
    for (unsigned i = 2; i < count; i += 7)
        freq[category(pixels[i] - pixels[i - 2])]++;

    for (unsigned merge = 0; merge < 15; merge++) {
        int a = -1, b = -1;
        for (int i = 0; i < 16; i++) {
            if (!members[i]) continue;
            if (a < 0 || freq[i] < freq[a]) {
                b = a;
                a = i;
            } else if (b < 0 || freq[i] < freq[b]) {
                b = i;
            }
        }
        members[a] |= members[b];
        members[b] = 0;
        freq[a] += freq[b];
        for (unsigned i = 0; i < 16; i++)
            if (members[a] & (1u << i)) table[i].length++;
    }
    unsigned code = 0, next = 16;
    memset(dht, 0, 16);
    for (unsigned bits = 1; bits <= 16; bits++) {
        code <<= 1;
        for (unsigned i = 0; i < 15; i++) {
            if (table[i].length != bits) continue;
            table[i].code = code++;
            dht[bits - 1]++;
            dht[next++] = (uint8_t)i;
        }
    }
}

static size_t encode_tile(const uint16_t *pixels, unsigned width, unsigned rows, uint8_t *out)
{
    /* Two JPEG components put same-colour neighbours next to each other.
     * Predictor 1 uses left, then above at row start, then half-scale. */
    unsigned pairs = width / 2;
    const uint8_t header[] = {
        0xff,0xd8, 0xff,0xc3,0,14,14, rows >> 8,rows, pairs >> 8,pairs,
        2,1,0x11,0,2,0x11,0, 0xff,0xc4,0,34,0
    };
    const uint8_t scan[] = {0xff,0xda,0,10,2,1,0,2,0,1,0,0};
    struct category table[16] = {0};
    memcpy(out, header, sizeof(header));
    huffman(pixels, width * rows, table, out + sizeof(header));
    size_t n = sizeof(header) + 16 + 15;
    memcpy(out + n, scan, sizeof(scan));
    n += sizeof(scan);
    uint64_t bits = 0;
    unsigned used = 0;
    for (unsigned y = 0; y < rows; y++) {
        for (unsigned x = 0; x < width; x++) {
            unsigned i = y * width + x;
            int prediction = x >= 2 ? pixels[i - 2] : y ? pixels[i - width] : 8192;
            int d = pixels[i] - prediction;
            unsigned k = category(d);
            bits = (bits << table[k].length) | table[k].code;
            bits = (bits << k) | ((unsigned)(d - (d < 0)) & ((1u << k) - 1));
            used += table[k].length + k;
            while (used >= 8) {
                used -= 8;
                uint8_t byte = (uint8_t)(bits >> used);
                out[n++] = byte;
                if (byte == 0xff) out[n++] = 0;
            }
        }
    }
    if (used) {
        uint8_t byte = (uint8_t)(((bits + 1) << (8 - used)) - 1);
        out[n++] = byte;
        if (byte == 0xff) out[n++] = 0;
    }
    out[n++] = 0xff;
    out[n++] = 0xd9;
    return n;
}

int ml_dng_lossless_tiles(int source, int dest, unsigned width, unsigned height,
                          unsigned rows, unsigned start, uint32_t *sizes, unsigned tiles)
{
    struct stat in, out;
    if (!width || width > 8000 || width % 16 || !height || height > 5472 ||
        rows != 48 || height % rows || tiles != height / rows || !sizes || start != 8192)
        return -EINVAL;
    if (fstat(source, &in) || fstat(dest, &out)) return -errno;
    if (!S_ISREG(in.st_mode) || !S_ISREG(out.st_mode) || out.st_size ||
        in.st_size < start + width * height * 2u) return -EINVAL;

    unsigned count = width * rows;
    uint16_t *pixels = malloc(count * 2u);
    /* At most 15 Huffman + 14 magnitude bits, doubled by byte stuffing. */
    uint8_t *encoded = malloc(count * 8u + 128);
    int result = pixels && encoded ? 0 : -ENOMEM;
    off_t pos = start;
    for (unsigned tile = 0; !result && tile < tiles; tile++) {
        if (pread(source, pixels, count * 2u, start + tile * count * 2u) != (ssize_t)count * 2) {
            result = -EIO;
            break;
        }
        for (unsigned i = 0; i < count; i++) {
            if (pixels[i] > 16383) { result = -ERANGE; break; }
        }
        if (result) break;
        size_t n = encode_tile(pixels, width, rows, encoded);
        if (pos + (off_t)n >= start + width * height * 2u) { result = -EFBIG; break; }
        if (pwrite(dest, encoded, n, pos) != (ssize_t)n) { result = -EIO; break; }
        sizes[tile] = (uint32_t)n;
        pos += (off_t)n;
    }
    free(encoded);
    free(pixels);
    return result;
}
