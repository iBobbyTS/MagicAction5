#define _GNU_SOURCE
#include "heif_raw_blocks.h"
#include "heif_burst.h"
#include "heif_native_capture.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { RAW_BLOCK = 1024 * 1024, RAW_HEADER = 8192, PACKED_CAPACITY = RAW_BLOCK + 8192 };

struct zstd {
    void *library;
    size_t (*compress)(void *, size_t, const void *, size_t, int);
    size_t (*decompress)(void *, size_t, const void *, size_t);
    unsigned (*is_error)(size_t);
};

static int open_zstd(struct zstd *codec)
{
    codec->library = dlopen("/usr/lib/libzstd.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!codec->library)
        return -ENOSYS;
    codec->compress = dlsym(codec->library, "ZSTD_compress");
    codec->decompress = dlsym(codec->library, "ZSTD_decompress");
    codec->is_error = dlsym(codec->library, "ZSTD_isError");
    if (codec->compress && codec->decompress && codec->is_error)
        return 0;
    dlclose(codec->library);
    return -ENOSYS;
}

static void predict(const uint16_t *pixels, uint8_t *packed, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        uint16_t value = (uint16_t)(pixels[i] - (i < 2 ? 0 : pixels[i - 2]));
        packed[i] = value & 0xff;
        packed[count + i] = value >> 8;
    }
}

static void restore(const uint8_t *packed, uint16_t *pixels, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        uint16_t value = (uint16_t)packed[i] | (uint16_t)packed[count + i] << 8;
        pixels[i] = (uint16_t)(value + (i < 2 ? 0 : pixels[i - 2]));
    }
}

int ml_heif_burst_raw_stage(const char *path, const unsigned char *pixels, size_t size,
                            const struct ml_heif_direct_layout *layout, unsigned (*available)(void))
{
    size_t sw = layout->raw_width, sh = layout->raw_height;
    size_t w = layout->width, h = layout->height;
    if (sw < w || sh < h || size != sw * sh * 2 || (sw - w) % 4 || (sh - h) % 4)
        return -EINVAL;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    struct zstd codec;
    int result = open_zstd(&codec);
    if (result)
        goto close_file;
    unsigned char *buffers = malloc(2 * RAW_BLOCK + PACKED_CAPACITY);
    if (!buffers) {
        result = -ENOMEM;
        goto close_codec;
    }
    unsigned char *delta = buffers + RAW_BLOCK, *packed = delta + RAW_BLOCK;
    const size_t row = w * 2, stride = sw * 2;
    const unsigned char *start = pixels + (sh - h) / 2 * stride + sw - w;
    for (size_t offset = 0; offset < row * h;) {
        if (!ml_heif_direct_shutter_active() || !access(ML_HEIF_BURST_ABORT, F_OK) ||
            available() < 804096) {
            result = -ECANCELED;
            break;
        }
        size_t count = row * h - offset;
        if (count > RAW_BLOCK)
            count = RAW_BLOCK;
        for (size_t copied = 0; copied < count;) {
            size_t position = offset + copied;
            size_t column = position % row;
            size_t bytes = row - column;
            if (bytes > count - copied)
                bytes = count - copied;
            memcpy(buffers + copied, start + position / row * stride + column, bytes);
            copied += bytes;
        }
        predict((const uint16_t *)buffers, delta, count / 2);
        size_t encoded = codec.compress(packed, PACKED_CAPACITY, delta, count, -1);
        if (codec.is_error(encoded)) {
            result = -EIO;
            break;
        }
        uint32_t length = (uint32_t)encoded;
        if (write(fd, &length, sizeof(length)) != sizeof(length) ||
            write(fd, packed, encoded) != (ssize_t)encoded) {
            result = -EIO;
            break;
        }
        offset += count;
    }
#ifdef __linux__
    if (!result)
        (void)sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WRITE);
#endif
    free(buffers);
close_codec:
    dlclose(codec.library);
close_file:
    if (close(fd) && !result)
        result = -EIO;
    if (result)
        unlink(path);
    return result;
}

__attribute__((visibility("default")))
int ml_heif_restore_raw_blocks(int input, int output, size_t extent)
{
    struct zstd codec;
    int result = open_zstd(&codec);
    if (result)
        return result;
    unsigned char *buffers = malloc(2 * RAW_BLOCK + PACKED_CAPACITY);
    if (!buffers) {
        dlclose(codec.library);
        return -ENOMEM;
    }
    unsigned char *delta = buffers + RAW_BLOCK, *packed = delta + RAW_BLOCK;
    for (size_t offset = 0; offset < extent;) {
        size_t count = extent - offset;
        if (count > RAW_BLOCK)
            count = RAW_BLOCK;
        uint32_t length;
        if (read(input, &length, sizeof(length)) != sizeof(length) ||
            !length || length > PACKED_CAPACITY || read(input, packed, length) != (ssize_t)length ||
            codec.decompress(delta, count, packed, length) != count) {
            result = -EBADMSG;
            break;
        }
        restore(delta, (uint16_t *)buffers, count / 2);
        if (pwrite(output, buffers, count, RAW_HEADER + offset) != (ssize_t)count) {
            result = -EIO;
            break;
        }
        offset += count;
    }
    unsigned char end;
    if (!result && read(input, &end, 1) != 0)
        result = -EBADMSG;
    free(buffers);
    dlclose(codec.library);
    return result;
}
