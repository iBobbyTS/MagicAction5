/* Incremental 4:2:0 decode for the AC204's LP64 libjpeg 6b ABI. */
#include <dlfcn.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    JPEG_VERSION = 62, JPEG_SIZE = 632, ERROR_SIZE = 168,
    IMAGE_WIDTH = 48, IMAGE_HEIGHT = 52, JPEG_COLOUR = 60, RAW_OUTPUT = 92,
    OUTPUT_WIDTH = 136, OUTPUT_HEIGHT = 140, VERTICAL_FACTOR = 412, DCT_SIZE = 416,
    MCU_LINES = 16,
};

struct jpeg_error {
    _Alignas(max_align_t) unsigned char native[ERROR_SIZE];
    jmp_buf abort;
};

struct jpeg_reader {
    _Alignas(max_align_t) unsigned char native[JPEG_SIZE];
    struct jpeg_error error;
    void *library;
    void (*destroy)(void *);
    unsigned (*read_raw)(void *, unsigned char ***, unsigned);
    int (*finish)(void *);
    unsigned width, height, used, lines;
    int created;
    unsigned char *stripe;
};

static void jpeg_failure(void *decoder)
{
    struct jpeg_error *error;
    memcpy(&error, decoder, sizeof(error));
    longjmp(error->abort, 1);
}

static unsigned jpeg_field(const struct jpeg_reader *reader, unsigned offset)
{
    unsigned field;
    memcpy(&field, reader->native + offset, sizeof(field));
    return field;
}

__attribute__((visibility("default")))
void ml_heif_jpeg_close(struct jpeg_reader *reader)
{
    if (!reader)
        return;
    if (reader->created && setjmp(reader->error.abort) == 0)
        reader->destroy(reader->native);
    if (reader->library)
        dlclose(reader->library);
    free(reader->stripe);
    free(reader);
}

__attribute__((visibility("default")))
struct jpeg_reader *ml_heif_jpeg_open(const unsigned char *data, size_t bytes, unsigned width, unsigned height)
{
    if (!data || !bytes || !width || width > 8192 || width % 16 || !height || height > 6000 || height % 2)
        return NULL;
    struct jpeg_reader *reader = calloc(1, sizeof(*reader));
    if (!reader)
        return NULL;
    reader->library = dlopen("/usr/lib/libjpeg.so.62", RTLD_NOW | RTLD_LOCAL);
    if (!reader->library)
        goto failed;
    void *(*error_manager)(void *) = dlsym(reader->library, "jpeg_std_error");
    void (*create)(void *, int, size_t) = dlsym(reader->library, "jpeg_CreateDecompress");
    void (*source)(void *, const unsigned char *, unsigned long) = dlsym(reader->library, "jpeg_mem_src");
    int (*header)(void *, int) = dlsym(reader->library, "jpeg_read_header");
    int (*start)(void *) = dlsym(reader->library, "jpeg_start_decompress");
    reader->destroy = dlsym(reader->library, "jpeg_destroy_decompress");
    reader->read_raw = dlsym(reader->library, "jpeg_read_raw_data");
    reader->finish = dlsym(reader->library, "jpeg_finish_decompress");
    if (!error_manager || !create || !source || !header || !start ||
        !reader->destroy || !reader->read_raw || !reader->finish)
        goto failed;
    void *error = error_manager(reader->error.native);
    memcpy(reader->native, &error, sizeof(error));
    void (*on_error)(void *) = jpeg_failure;
    memcpy(reader->error.native, &on_error, sizeof(on_error));
    if (setjmp(reader->error.abort))
        goto failed;
    create(reader->native, JPEG_VERSION, JPEG_SIZE);
    reader->created = 1;
    source(reader->native, data, bytes);
    if (header(reader->native, 1) != 1 || jpeg_field(reader, IMAGE_WIDTH) != width ||
        jpeg_field(reader, IMAGE_HEIGHT) != height || jpeg_field(reader, JPEG_COLOUR) != 3)
        goto failed;
    int enabled = 1;
    memcpy(reader->native + RAW_OUTPUT, &enabled, sizeof(enabled));
    if (!start(reader->native) || jpeg_field(reader, VERTICAL_FACTOR) != 2 || jpeg_field(reader, DCT_SIZE) != 8 ||
        jpeg_field(reader, OUTPUT_WIDTH) != width || jpeg_field(reader, OUTPUT_HEIGHT) != height)
        goto failed;
    reader->stripe = malloc(MCU_LINES * width * 3 / 2);
    if (!reader->stripe)
        goto failed;
    reader->width = width;
    reader->height = height;
    reader->used = MCU_LINES;
    return reader;
failed:
    ml_heif_jpeg_close(reader);
    return NULL;
}

__attribute__((visibility("default")))
int ml_heif_jpeg_rows(struct jpeg_reader *reader, unsigned rows, unsigned char *output)
{
    if (!reader || !output || !rows || rows % 2 || rows > reader->height - reader->lines)
        return -1;
    if (setjmp(reader->error.abort))
        return -1;
    unsigned width = reader->width;
    size_t luma = (size_t)rows * width;
    unsigned char *u = reader->stripe + MCU_LINES * width;
    unsigned char *v = u + MCU_LINES * width / 4;
    for (unsigned copied = 0; copied < rows;) {
        if (reader->used == MCU_LINES) {
            unsigned char *y_rows[MCU_LINES], *u_rows[MCU_LINES / 2], *v_rows[MCU_LINES / 2];
            unsigned char **planes[3] = {y_rows, u_rows, v_rows};
            for (unsigned i = 0; i < MCU_LINES; i++)
                y_rows[i] = reader->stripe + i * width;
            for (unsigned i = 0; i < MCU_LINES / 2; i++) {
                u_rows[i] = u + i * (width / 2);
                v_rows[i] = v + i * (width / 2);
            }
            if (reader->read_raw(reader->native, planes, MCU_LINES) != MCU_LINES)
                return -1;
            reader->used = 0;
        }
        unsigned take = MCU_LINES - reader->used;
        if (take > rows - copied)
            take = rows - copied;
        memcpy(output + copied * width, reader->stripe + reader->used * width, take * width);
        memcpy(output + luma + copied * width / 4, u + reader->used * width / 4, take * width / 4);
        memcpy(output + luma + luma / 4 + copied * width / 4, v + reader->used * width / 4, take * width / 4);
        reader->used += take;
        reader->lines += take;
        copied += take;
    }
    return reader->lines != reader->height || reader->finish(reader->native) ? 0 : -1;
}
