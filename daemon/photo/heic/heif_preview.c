/* Bounded reader for the single small HEVC thumbnail of our HEIC stills. */
#define _POSIX_C_SOURCE 200809L
#include "heif_preview.h"
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAG(a,b,c,d) ((uint32_t)(a)<<24 | (uint32_t)(b)<<16 | (uint32_t)(c)<<8 | (uint32_t)(d))
#define META_MAX (256 * 1024u)
#define SAMPLE_MAX (192 * 1024u)
#define EDGE_MAX 512u

struct span { const unsigned char *p; size_t n; };
struct box { uint32_t type; struct span contents; };

static int read_exact(int fd, void *buffer, size_t size, uint64_t offset)
{
    unsigned char *out = buffer;
    while (size) {
        ssize_t n = pread(fd, out, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -EIO;
        out += n;
        size -= (size_t)n;
        offset += (uint64_t)n;
    }
    return 0;
}

static bool take(struct span *s, unsigned bytes, uint64_t *v)
{
    if (bytes > 8 || bytes > s->n) return false;
    *v = 0;
    for (unsigned i = 0; i < bytes; ++i) *v = (*v << 8) | s->p[i];
    s->p += bytes;
    s->n -= bytes;
    return true;
}

static bool next(struct span *s, struct box *b)
{
    uint64_t size, type;
    size_t initial = s->n;
    if (!take(s, 4, &size) || !take(s, 4, &type)) return false;
    if (size == 1 && !take(s, 8, &size)) return false;
    size_t header = initial - s->n;
    if (!size) size = initial;
    if (size < header || size > initial) return false;
    b->type = (uint32_t)type;
    b->contents = (struct span){s->p, (size_t)size - header};
    s->p += b->contents.n;
    s->n -= b->contents.n;
    return true;
}

static bool locate_child(struct span s, uint32_t type, struct span *out)
{
    bool found = false;
    while (s.n) {
        struct box b;
        if (!next(&s, &b)) return false;
        if (b.type == type) {
            if (found) return false;
            *out = b.contents;
            found = true;
        }
    }
    return found;
}

static bool primary_item(struct span meta, uint64_t *primary)
{
    struct span pitm;
    uint64_t head;
    return locate_child(meta, TAG('p','i','t','m'), &pitm) &&
           take(&pitm, 4, &head) && (!head || head == 0x01000000) &&
           take(&pitm, head ? 4 : 2, primary) && *primary && !pitm.n;
}

static int linked_item(struct span meta, uint64_t primary, uint32_t type, uint64_t *id)
{
    struct span refs;
    uint64_t head;
    if (!locate_child(meta, TAG('i','r','e','f'), &refs)) return -ENOENT;
    if (!take(&refs, 4, &head) || (head && head != 0x01000000)) return -EINVAL;
    unsigned bytes = head ? 4 : 2;
    *id = 0;
    while (refs.n) {
        struct box b;
        uint64_t from, count, to;
        if (!next(&refs, &b)) return -EINVAL;
        if (b.type != type) continue;
        if (!take(&b.contents, bytes, &from) || !from ||
            !take(&b.contents, 2, &count) || count != b.contents.n / bytes || !count) return -EINVAL;
        while (count--) {
            if (!take(&b.contents, bytes, &to)) return -EINVAL;
            if (to == primary) {
                if (*id || from == primary) return -EINVAL;
                *id = from;
            }
        }
        if (b.contents.n) return -EINVAL;
    }
    return *id ? 0 : -ENOENT;
}

static bool item_type(struct span meta, uint64_t id, uint32_t expected)
{
    struct span entries;
    uint64_t version, count;
    bool found = false;
    if (!locate_child(meta, TAG('i','i','n','f'), &entries) ||
        !take(&entries, 4, &version) || (version && version != 0x01000000) ||
        !take(&entries, version ? 4 : 2, &count)) return false;
    while (count--) {
        struct box b;
        uint64_t head, item, protect, type;
        if (!next(&entries, &b) || b.type != TAG('i','n','f','e') || !take(&b.contents, 4, &head)) return false;
        if ((head >> 24) != 2 && (head >> 24) != 3) continue;
        if (!take(&b.contents, (head >> 24) == 2 ? 2 : 4, &item)) return false;
        if (item != id) continue;
        if (found || !take(&b.contents, 2, &protect) || protect || !take(&b.contents, 4, &type) ||
            type != expected) return false;
        found = true;
    }
    return found && !entries.n;
}

static bool item_extent(struct span meta, uint64_t id, uint64_t lo, uint64_t hi,
                        uint64_t *offset, uint32_t *extent_size)
{
    struct span s;
    uint64_t head, fields, count;
    bool found = false;
    if (!locate_child(meta, TAG('i','l','o','c'), &s) || !take(&s, 4, &head) ||
        head > 0x02000000 || (head & 0xffffff) || !take(&s, 2, &fields) ||
        !take(&s, head == 0x02000000 ? 4 : 2, &count)) return false;
    unsigned off = fields >> 12, len = (fields >> 8) & 15, base = (fields >> 4) & 15;
    unsigned idx = head ? fields & 15 : 0;
    if (off > 8 || len > 8 || base > 8 || idx > 8) return false;
    while (count--) {
        uint64_t item, method = 0, data, start, extents;
        if (!take(&s, head == 0x02000000 ? 4 : 2, &item) ||
            (head && !take(&s, 2, &method)) || !take(&s, 2, &data) ||
            !take(&s, base, &start) || !take(&s, 2, &extents)) return false;
        if (item == id && (found || method || data || extents != 1)) return false;
        while (extents--) {
            uint64_t index, at, size;
            if (!take(&s, idx, &index) || !take(&s, off, &at) || !take(&s, len, &size)) return false;
            if (item != id) continue;
            if (index || start > hi || at > hi - start || !size || size > SAMPLE_MAX) return false;
            at += start;
            if (at < lo || size > hi - at) return false;
            *offset = at;
            *extent_size = (uint32_t)size;
            found = true;
        }
    }
    return found && !s.n;
}

static bool image_props(struct span meta, uint64_t id, bool thumbnail, struct ml_heif_preview *p)
{
    struct span props, list, assoc;
    uint64_t head, count, hvcc = 0, ispe = 0;
    struct box all[128];
    unsigned total = 0;
    bool found = false;
    if (!locate_child(meta, TAG('i','p','r','p'), &props) ||
        !locate_child(props, TAG('i','p','c','o'), &list) ||
        !locate_child(props, TAG('i','p','m','a'), &assoc) ||
        !take(&assoc, 4, &head) || (head & ~UINT64_C(0x01000001)) || !take(&assoc, 4, &count)) return false;
    while (list.n) {
        if (total == 128 || !next(&list, &all[total])) return false;
        ++total;
    }
    while (count--) {
        uint64_t item, links, link;
        if (!take(&assoc, head >> 24 ? 4 : 2, &item) || !take(&assoc, 1, &links)) return false;
        if (item == id && found) return false;
        while (links--) {
            if (!take(&assoc, head & 1 ? 2 : 1, &link)) return false;
            link &= head & 1 ? 0x7fff : 0x7f;
            if (!link || item != id) continue;
            if (link > total) return false;
            struct box b = all[link - 1];
            if (thumbnail && b.type == TAG('h','v','c','C')) {
                if (hvcc || b.contents.n < 23 || b.contents.n > sizeof(p->config) || b.contents.p[0] != 1)
                    return false;
                hvcc = link;
                p->config_size = (uint16_t)b.contents.n;
                memcpy(p->config, b.contents.p, b.contents.n);
            } else if (b.type == TAG('i','s','p','e')) {
                uint64_t version, w, h;
                if (ispe || !take(&b.contents, 4, &version) || version ||
                    !take(&b.contents, 4, &w) || !take(&b.contents, 4, &h) || b.contents.n ||
                    !w || !h || w > 8192 || h > 8192) return false;
                ispe = link;
                if (thumbnail) {
                    if (w < 96 || h < 96 || w > EDGE_MAX || h > EDGE_MAX || ((w | h) & 1)) return false;
                    p->width = (uint32_t)w;
                    p->height = (uint32_t)h;
                } else {
                    p->primary_width = (uint32_t)w;
                    p->primary_height = (uint32_t)h;
                }
            } else if (thumbnail && (b.type == TAG('i','r','o','t') || b.type == TAG('i','m','i','r') ||
                                     b.type == TAG('c','l','a','p'))) {
                /* Album applies the photo's display transform. Our thumbnail is untransformed. */
                return false;
            }
        }
        if (item == id) found = true;
    }
    return found && (!thumbnail || hvcc) && ispe && !assoc.n;
}

int ml_heif_find_preview(int fd, struct ml_heif_preview *result)
{
    struct stat st;
    uint64_t meta_at = 0, meta_size = 0, mdat_lo = 0, mdat_hi = 0;
    if (!result || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 16) return -EINVAL;
    uint64_t end = (uint64_t)st.st_size;
    for (uint64_t pos = 0; pos < end;) {
        unsigned char raw[16];
        uint64_t len, tag;
        if (end - pos < 8 || read_exact(fd, raw, 8, pos)) return -EINVAL;
        struct span head = {raw, 8};
        if (!take(&head, 4, &len) || !take(&head, 4, &tag)) return -EINVAL;
        unsigned header = 8;
        if (len == 1) {
            if (end - pos < 16 || read_exact(fd, raw, 8, pos + 8)) return -EINVAL;
            head = (struct span){raw, 8};
            if (!take(&head, 8, &len)) return -EINVAL;
            header = 16;
        } else if (!len) len = end - pos;
        if (len < header || len > end - pos || (!pos && tag != TAG('f','t','y','p'))) return -EINVAL;
        if (tag == TAG('m','e','t','a')) {
            if (meta_at || len < header + 4 || len - header > META_MAX) return -EINVAL;
            meta_at = pos + header;
            meta_size = len - header;
        } else if (tag == TAG('m','d','a','t')) {
            if (mdat_lo) return -EINVAL;
            mdat_lo = pos + header;
            mdat_hi = pos + len;
        }
        pos += len;
    }
    if (!meta_at || !mdat_lo) return -EINVAL;
    unsigned char *buf = malloc((size_t)meta_size);
    if (!buf) return -ENOMEM;
    int rc = read_exact(fd, buf, (size_t)meta_size, meta_at);
    if (!rc) {
        struct span meta = {buf + 4, (size_t)meta_size - 4};
        uint64_t primary, id, exif, exif_offset;
        uint32_t exif_size;
        struct ml_heif_preview p = {0};
        rc = !memcmp(buf, "\0\0\0\0", 4) && primary_item(meta, &primary) ?
             linked_item(meta, primary, TAG('t','h','m','b'), &id) : -EINVAL;
        if (!rc && (!item_type(meta, id, TAG('h','v','c','1')) ||
                    !item_extent(meta, id, mdat_lo, mdat_hi, &p.offset, &p.size) ||
                    !image_props(meta, id, true, &p) || !image_props(meta, primary, false, &p)))
            rc = -EINVAL;
        if (!rc && !linked_item(meta, primary, TAG('c','d','s','c'), &exif) &&
            item_type(meta, exif, TAG('E','x','i','f')) &&
            item_extent(meta, exif, mdat_lo, mdat_hi, &exif_offset, &exif_size) && exif_size >= 12) {
            unsigned char header[4], magic[4];
            uint64_t start;
            struct span word = {header, 4};
            if (!read_exact(fd, header, 4, exif_offset) && take(&word, 4, &start) &&
                start <= exif_size - 12 && !read_exact(fd, magic, 4, exif_offset + 4 + start) &&
                (!memcmp(magic, "II\x2a\0", 4) || !memcmp(magic, "MM\0\x2a", 4))) {
                p.tiff_offset = exif_offset + 4 + start;
                p.tiff_size = exif_size - 4 - (uint32_t)start;
            }
        }
        if (!rc) {
            p.item = (uint32_t)id;
            *result = p;
        }
    }
    free(buf);
    return rc;
}

static bool append_nal(struct span *data, unsigned words, struct span *out)
{
    uint64_t size;
    if (!take(data, words, &size) || size < 2 || size > data->n || out->n < 4 || size > out->n - 4)
        return false;
    unsigned char *dst = (unsigned char *)out->p;
    memcpy(dst, "\0\0\0\1", 4);
    memcpy(dst + 4, data->p, (size_t)size);
    out->p += 4 + size;
    out->n -= 4 + size;
    data->p += size;
    data->n -= size;
    return true;
}

int ml_heif_preview_annexb(int fd, const struct ml_heif_preview *p, unsigned char **packet, size_t *size)
{
    if (!p || !packet || !size || p->config_size < 23 || p->config_size > sizeof(p->config) ||
        !p->size || p->size > SAMPLE_MAX) return -EINVAL;
    size_t limit = p->size * 2u + p->config_size * 2u;
    unsigned char *encoded = malloc(p->size), *bytes = malloc(limit);
    int rc = -ENOMEM;
    if (!encoded || !bytes) goto done;
    rc = read_exact(fd, encoded, p->size, p->offset);
    if (rc) goto done;
    rc = -EINVAL;
    struct span conf = {p->config + 23, p->config_size - 23u}, pic = {encoded, p->size}, out = {bytes, limit};
    unsigned arrays = p->config[22], words = (p->config[21] & 3) + 1;
    bool vps = false, sps = false, pps = false;
    for (unsigned i = 0; i < arrays; ++i) {
        uint64_t tag, n;
        if (!take(&conf, 1, &tag) || !take(&conf, 2, &n)) goto done;
        unsigned kind = tag & 63;
        if (n) { vps |= kind == 32; sps |= kind == 33; pps |= kind == 34; }
        while (n--) if (!append_nal(&conf, 2, &out)) goto done;
    }
    if (conf.n || !vps || !sps || !pps) goto done;
    while (pic.n) if (!append_nal(&pic, words, &out)) goto done;
    *packet = bytes;
    *size = limit - out.n;
    bytes = NULL;
    rc = 0;
done:
    free(encoded);
    free(bytes);
    return rc;
}
