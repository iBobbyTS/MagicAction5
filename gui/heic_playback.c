/* Decode the matched HEVC thumbnail only, then hand pixels to the same
 * MPF carrier as DNG playback. AC204 system FFmpeg 5, not the vendor fork
 * at /usr/lib/libavcodec.so (a different ABI). */
#include "dng_preview.h"
#include "../daemon/photo/heic/heif_preview.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stable prefix of libavutil 57 AVFrame. No direct access to AVCodecContext. */
struct frame57 {
    uint8_t *data[8];
    int linesize[8];
    uint8_t **extended_data;
    int width, height, nb_samples, format;
};

static struct {
    unsigned (*codec_version)(void), (*util_version)(void);
    void *(*find)(const char *);
    void *(*alloc_context)(const void *);
    void (*free_context)(void **);
    int (*open_codec)(void *, const void *, void *);
    int (*send)(void *, const void *);
    int (*receive)(void *, struct frame57 *);
    void *(*alloc_packet)(void);
    void (*free_packet)(void **);
    int (*packet_data)(void *, uint8_t *, int);
    struct frame57 *(*alloc_frame)(void);
    void (*free_frame)(struct frame57 **);
    void *(*alloc_zero)(size_t);
    void (*free_data)(void *);
    int (*opt_int)(void *, const char *, int64_t, int);
    const char *(*pix_name)(int);
    void *(*jpeg_init)(void);
    int (*jpeg_compress)(void *, const uint8_t **, int, const int *, int, int,
                         unsigned char **, unsigned long *, int, int);
    void (*jpeg_free)(unsigned char *);
    int (*jpeg_destroy)(void *);
    void *decoder;
} api;
static pthread_once_t configured = PTHREAD_ONCE_INIT;

static void setup(void)
{
    void *codec = dlopen("/lib/libavcodec.so.59", RTLD_NOW | RTLD_LOCAL);
    void *util = dlopen("/lib/libavutil.so.57", RTLD_NOW | RTLD_LOCAL);
    void *jpeg = dlopen("/usr/lib/libturbojpeg.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!codec || !util || !jpeg) return;
#define LOAD(lib, field, symbol) do { api.field = dlsym(lib, symbol); if (!api.field) return; } while (0)
    LOAD(codec, codec_version, "avcodec_version");
    LOAD(util, util_version, "avutil_version");
    if (api.codec_version() != 0x3b1264 || api.util_version() != 0x391164) return;
    LOAD(codec, find, "avcodec_find_decoder_by_name");
    LOAD(codec, alloc_context, "avcodec_alloc_context3");
    LOAD(codec, free_context, "avcodec_free_context");
    LOAD(codec, open_codec, "avcodec_open2");
    LOAD(codec, send, "avcodec_send_packet");
    LOAD(codec, receive, "avcodec_receive_frame");
    LOAD(codec, alloc_packet, "av_packet_alloc");
    LOAD(codec, free_packet, "av_packet_free");
    LOAD(codec, packet_data, "av_packet_from_data");
    LOAD(util, alloc_frame, "av_frame_alloc");
    LOAD(util, free_frame, "av_frame_free");
    LOAD(util, alloc_zero, "av_mallocz");
    LOAD(util, free_data, "av_free");
    LOAD(util, opt_int, "av_opt_set_int");
    LOAD(util, pix_name, "av_get_pix_fmt_name");
    LOAD(jpeg, jpeg_init, "tjInitCompress");
    LOAD(jpeg, jpeg_compress, "tjCompressFromYUVPlanes");
    LOAD(jpeg, jpeg_free, "tjFree");
    LOAD(jpeg, jpeg_destroy, "tjDestroy");
#undef LOAD
    api.decoder = api.find("hevc");
}

int ml_heic_read_preview(int fd, struct MlDngPreview *result)
{
    pthread_once(&configured, setup);
    if (!api.decoder) return -ENOSYS;
    struct ml_heif_preview preview;
    int rc = ml_heif_find_preview(fd, &preview);
    if (rc) return rc;
    unsigned char *bytes;
    size_t size;
    rc = ml_heif_preview_annexb(fd, &preview, &bytes, &size);
    if (rc) return rc;

    void *context = api.alloc_context(api.decoder), *packet = api.alloc_packet(), *jpeg = NULL;
    struct frame57 *frame = api.alloc_frame();
    unsigned char *padded = api.alloc_zero(size + 64), *encoded = NULL;
    rc = -ENOMEM;
    if (!context || !packet || !frame || !padded) goto done;
    memcpy(padded, bytes, size);
    rc = -EINVAL;
    if (api.packet_data(packet, padded, (int)size) < 0) goto done;
    padded = NULL; /* packet now owns it */
    if (api.opt_int(context, "max_pixels", 512 * 512, 0) < 0 ||
        api.open_codec(context, api.decoder, NULL) < 0 || api.send(context, packet) < 0) goto done;
    int decoded = api.receive(context, frame);
    if (decoded == -EAGAIN && api.send(context, NULL) >= 0) decoded = api.receive(context, frame);
    if (decoded < 0 || frame->width != (int)preview.width || frame->height != (int)preview.height) goto done;
    const char *format = api.pix_name(frame->format);
    if (!format || (strcmp(format, "yuv420p") && strcmp(format, "yuvj420p"))) goto done;
    const uint8_t *planes[] = {frame->data[0], frame->data[1], frame->data[2]};
    if (!planes[0] || !planes[1] || !planes[2] || frame->linesize[0] < frame->width ||
        frame->linesize[1] < frame->width / 2 || frame->linesize[2] < frame->width / 2) goto done;
    jpeg = api.jpeg_init();
    unsigned long length = 0;
    if (!jpeg || api.jpeg_compress(jpeg, planes, frame->width, frame->linesize, frame->height,
                                   2 /* TJSAMP_420 */, &encoded, &length, 85, 0) ||
        length < 4 || length > 512 * 1024 || encoded[0] != 0xff || encoded[1] != 0xd8) goto done;
    uint8_t *copy = malloc(length);
    if (!copy) { rc = -ENOMEM; goto done; }
    memcpy(copy, encoded, length);
    *result = (struct MlDngPreview){copy, length, preview.width, preview.height};
    fprintf(stderr, "MagicAction5: HEIC thmb item=%u %ux%u extent=%llu:%u\n",
            preview.item, preview.width, preview.height, (unsigned long long)preview.offset, preview.size);
    rc = 0;
done:
    if (encoded) api.jpeg_free(encoded);
    if (jpeg) api.jpeg_destroy(jpeg);
    if (padded) api.free_data(padded);
    api.free_frame(&frame);
    api.free_packet(&packet);
    api.free_context(&context);
    free(bytes);
    return rc;
}
