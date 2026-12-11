/* Read the largest usable, standalone color JPEG from classic TIFF/DNG IFDs.
   Do not read Bayer strips, follow EXIF data, or scan the file for JPEG magic. */
#define _POSIX_C_SOURCE 200809L
#include "dng_preview.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_IFDS 16
#define MAX_TAGS 256
#define MAX_JPEG (2u * 1024 * 1024)
#define MAX_SIDE 2048u

struct Tiff { int fd, be; uint64_t size; };
struct Segment { uint32_t offset, size, width, height; };

static int read_at(const struct Tiff *t, uint64_t offset, void *buf, size_t count) {
    if (offset > t->size || count > t->size - offset) return -1;
    unsigned char *p = buf;
    while (count) {
        ssize_t n = pread(t->fd, p, count, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        offset += n;
        count -= n;
    }
    return 0;
}

static uint32_t u16(const unsigned char *b, int be) {
    return be ? ((uint32_t)b[0] << 8) | b[1] : ((uint32_t)b[1] << 8) | b[0];
}

static uint32_t u32(const unsigned char *b, int be) {
    return be ? (u16(b, 1) << 16) | u16(b + 2, 1) : (u16(b + 2, 0) << 16) | u16(b, 0);
}

static void enqueue(uint32_t *queue, unsigned *count, uint32_t offset) {
    if (offset < 8 || *count >= MAX_IFDS) return;
    for (unsigned i = 0; i < *count; i++) if (queue[i] == offset) return;
    queue[(*count)++] = offset;
}

/* JPEG strips must have their own tables. Accept sequential and progressive
   JPEG with matching encoded dimensions; discard camera alignment padding. */
static size_t jpeg_extent(const unsigned char *b, const struct Segment *s) {
    size_t n = s->size;
    if (n < 4 || b[0] != 0xff || b[1] != 0xd8) return 0;
    int frame = 0, scan = 0;
    for (size_t i = 2; i < n;) {
        if (b[i++] != 0xff) {
            if (scan) continue;
            return 0;
        }
        while (i < n && b[i] == 0xff) i++;
        if (i == n) return 0;
        unsigned marker = b[i++];
        if (marker == 0xd9) return scan && frame ? i : 0;
        if (scan && (!marker || (marker >= 0xd0 && marker <= 0xd7))) continue;
        scan = 0;
        if (!marker || marker == 1 || (marker >= 0xd0 && marker <= 0xd8) || n - i < 2) return 0;
        size_t len = u16(b + i, 1);
        if (len < 2 || len > n - i) return 0;
        if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xcc) {
            if (frame || marker > 0xc2 || len != 17 || b[i+2] != 8 || b[i+7] != 3 ||
                u16(b+i+3, 1) != s->height || u16(b+i+5, 1) != s->width) return 0;
            frame = 1;
        }
        if (marker == 0xda) {
            if (!frame || len < 8 || len > 12 || len != 6u + 2u * b[i+2]) return 0;
            scan = 1;
        }
        i += len;
    }
    return 0;
}

int ml_dng_read_preview(int fd, struct MlDngPreview *preview) {
    struct stat st;
    *preview = (struct MlDngPreview){0};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8) return -1;
    struct Tiff t = { .fd = fd, .size = (uint64_t)st.st_size };
    unsigned char h[8];
    if (read_at(&t, 0, h, sizeof(h))) return -1;
    if (h[0] != h[1] || (h[0] != 'I' && h[0] != 'M')) return -1;
    t.be = h[0] == 'M';
    if (u16(h + 2, t.be) != 42) return -1;

    uint32_t queue[MAX_IFDS];
    unsigned count = 0;
    enqueue(queue, &count, u32(h + 4, t.be));
    for (unsigned i = 0; i < count; i++) {
        uint64_t offset = queue[i];
        unsigned char n[2], tags[MAX_TAGS * 12 + 4];
        if (read_at(&t, offset, n, sizeof(n))) continue;
        unsigned entries = u16(n, t.be);
        if (entries > MAX_TAGS || read_at(&t, offset + 2, tags, 12 * entries + 4)) continue;
        unsigned compression = 0, photo = 0, dng = 0;
        uint32_t subfile = 0, rows = 0;
        struct Segment seg = {0};
        uint32_t strip_offset = 0, strip_size = 0;
        for (unsigned j = 0; j < entries; j++) {
            const unsigned char *e = tags + 12 * j;
            uint32_t tag = u16(e, t.be), type = u16(e + 2, t.be);
            uint32_t length = u32(e + 4, t.be), value = u32(e + 8, t.be);
            if (tag == 50706 && type == 1 && length == 4 && e[8] == 1) dng = 1;
            if (tag == 330 && (type == 4 || type == 13)) {
                if (length == 1) enqueue(queue, &count, value);
                else if (length > 1 && length <= MAX_IFDS) {
                    unsigned char pointers[MAX_IFDS * 4];
                    if (!read_at(&t, value, pointers, 4 * length))
                        for (uint32_t k = 0; k < length; k++)
                            enqueue(queue, &count, u32(pointers + 4*k, t.be));
                }
            }
            if (length != 1 || (type != 3 && type != 4)) continue;
            if (type == 3) value = u16(e + 8, t.be);
            switch (tag) {
                case 254: subfile = value; break;
                case 256: seg.width = value; break;
                case 257: seg.height = value; break;
                case 259: compression = value; break;
                case 262: photo = value; break;
                case 273: strip_offset = value; break;
                case 278: rows = value; break;
                case 279: strip_size = value; break;
                case 513: seg.offset = value; break;
                case 514: seg.size = value; break;
            }
        }
        if (!i && !dng) break;
        enqueue(queue, &count, u32(tags + 12*entries, t.be));
        if (!(subfile & 1) || (photo != 2 && photo != 6) ||
            (compression != 6 && compression != 7) || !seg.width || !seg.height ||
            seg.width > MAX_SIDE || seg.height > MAX_SIDE ||
            seg.width * seg.height <= preview->width * preview->height) continue;
        if (!seg.offset && !seg.size && compression == 7 && rows >= seg.height) {
            seg.offset = strip_offset;
            seg.size = strip_size;
        }
        if (seg.offset < 8 || seg.size < 4 || seg.size > MAX_JPEG ||
            (uint64_t)seg.offset + seg.size > t.size) continue;
        unsigned char *jpeg = malloc(seg.size);
        if (!jpeg) break;
        size_t size = read_at(&t, seg.offset, jpeg, seg.size) ? 0 : jpeg_extent(jpeg, &seg);
        if (!size) {
            free(jpeg);
            continue;
        }
        free(preview->jpeg);
        *preview = (struct MlDngPreview){jpeg, size, seg.width, seg.height};
    }
    return preview->jpeg ? 0 : -1;
}
