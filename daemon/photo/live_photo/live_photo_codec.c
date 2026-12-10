#define _POSIX_C_SOURCE 200809L
#include "live_photo_codec.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GST_TIME_NONE UINT64_MAX
#define GST_STATE_NULL 1
#define GST_STATE_PLAYING 4
#define GST_MESSAGE_EOS 1u
#define GST_MESSAGE_ERROR 2u
#define GST_BUFFER_FLAG_DISCONT (1u << 6)
#define GST_BUFFER_FLAG_CORRUPTED (1u << 8)
#define GST_MAP_READ 1
#define POLL_NS UINT64_C(8000000)
#define STALLED_NS UINT64_C(250000000)

/* Public GStreamer 1.20 AArch64 layouts, cross-checked against the
 * fingerprinted stock runtime. Opaque operations use the installed exports.
 */
enum { MESSAGE_TYPE = 0x40, BUFFER_PTS = 0x48, BUFFER_DURATION = 0x58, BUFFER_OFFSET_END = 0x68 };

typedef struct {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *reserved[4];
} GstMapInfo;

typedef struct {
    unsigned domain;
    int code;
    char *message;
} GError;

_Static_assert(sizeof(void *) == 8, "GStreamer codec target uses LP64");
_Static_assert(offsetof(GstMapInfo, data) == 16 && sizeof(GstMapInfo) == 104,
               "GStreamer 1.20 map ABI mismatch");

static struct {
    int ready;
    int (*is_initialized)(void);
    void *(*parse_launch)(const char *, GError **);
    void *(*bin_get_by_name)(void *, const char *);
    int (*set_state)(void *, int);
    void (*object_unref)(void *);
    void *(*get_bus)(void *);
    void *(*bus_poll)(void *, uint64_t, unsigned);
    void (*parse_error)(void *, GError **, char **);
    void (*message_unref)(void *);
    void (*error_free)(GError *);
    void (*g_free)(void *);
    void *(*sample_ref)(void *);
    void (*sample_unref)(void *);
    void *(*sample_caps)(void *);
    void *(*sample_buffer)(void *);
    void *(*caps_ref)(void *);
    void (*caps_unref)(void *);
    int (*caps_is_fixed)(const void *);
    int (*caps_are_equal)(const void *, const void *);
    void *(*caps_features)(const void *, unsigned);
    void *(*caps_structure)(const void *, unsigned);
    int (*features_contain)(const void *, const char *);
    const char *(*structure_name)(const void *);
    const char *(*structure_string)(const void *, const char *);
    int (*structure_int)(const void *, const char *, int *);
    int (*structure_fraction)(const void *, const char *, int *, int *);
    void *(*buffer_ref)(void *);
    void *(*video_meta)(void *);
    size_t (*buffer_size)(void *);
    unsigned (*buffer_flags)(void *);
    int (*buffer_map)(void *, GstMapInfo *, int);
    void (*buffer_unmap)(void *, GstMapInfo *);
    void (*app_src_set_caps)(void *, const void *);
    int (*app_src_push)(void *, void *);
    void *(*app_sink_pull)(void *, uint64_t);
} gst;

static pthread_once_t gst_once = PTHREAD_ONCE_INIT;

static void load_gst(void)
{
    void *core = dlopen("libgstreamer-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    void *app = dlopen("libgstapp-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    void *video = dlopen("libgstvideo-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!core || !app || !video)
        return;

#define LOAD(handle, member, name) do {                           \
        void *symbol = dlsym(handle, name);                       \
        if (!symbol)                                             \
            return;                                              \
        memcpy(&gst.member, &symbol, sizeof(gst.member));         \
    } while (0)
    LOAD(core, is_initialized, "gst_is_initialized");
    LOAD(core, parse_launch, "gst_parse_launch");
    LOAD(core, bin_get_by_name, "gst_bin_get_by_name");
    LOAD(core, set_state, "gst_element_set_state");
    LOAD(core, object_unref, "gst_object_unref");
    LOAD(core, get_bus, "gst_element_get_bus");
    LOAD(core, bus_poll, "gst_bus_timed_pop_filtered");
    LOAD(core, parse_error, "gst_message_parse_error");
    LOAD(core, message_unref, "gst_message_unref");
    LOAD(core, error_free, "g_error_free");
    LOAD(core, g_free, "g_free");
    LOAD(core, sample_ref, "gst_sample_ref");
    LOAD(core, sample_unref, "gst_sample_unref");
    LOAD(core, sample_caps, "gst_sample_get_caps");
    LOAD(core, sample_buffer, "gst_sample_get_buffer");
    LOAD(core, caps_ref, "gst_caps_ref");
    LOAD(core, caps_unref, "gst_caps_unref");
    LOAD(core, caps_is_fixed, "gst_caps_is_fixed");
    LOAD(core, caps_are_equal, "gst_caps_is_equal");
    LOAD(core, caps_features, "gst_caps_get_features");
    LOAD(core, caps_structure, "gst_caps_get_structure");
    LOAD(core, features_contain, "gst_caps_features_contains");
    LOAD(core, structure_name, "gst_structure_get_name");
    LOAD(core, structure_string, "gst_structure_get_string");
    LOAD(core, structure_int, "gst_structure_get_int");
    LOAD(core, structure_fraction, "gst_structure_get_fraction");
    LOAD(core, buffer_ref, "gst_buffer_ref");
    LOAD(core, buffer_size, "gst_buffer_get_size");
    LOAD(core, buffer_flags, "gst_buffer_get_flags");
    LOAD(core, buffer_map, "gst_buffer_map");
    LOAD(core, buffer_unmap, "gst_buffer_unmap");
    LOAD(video, video_meta, "gst_buffer_get_video_meta");
    LOAD(app, app_src_set_caps, "gst_app_src_set_caps");
    LOAD(app, app_src_push, "gst_app_src_push_buffer");
    LOAD(app, app_sink_pull, "gst_app_sink_try_pull_sample");
#undef LOAD
    gst.ready = 1;
}

struct retained_sample {
    void *sample;
    uint64_t pts;
};

struct ml_live_codec {
    void *pipeline;
    void *source;
    void *sink;
    void *bus;
    void *caps;
    struct retained_sample raw[ML_LIVE_CODEC_RAW_LIMIT];
    _Atomic unsigned raw_used;
    pthread_t worker;
    _Atomic(void *) pending;
    _Atomic int stop;
    _Atomic int failure;
    ml_live_au_callback output;
    void *opaque;
};

static const char encoder_pipeline[] =
    "appsrc name=source format=time is-live=true block=false do-timestamp=false "
    "max-buffers=3 max-bytes=0 emit-signals=false ! "
    "djicamc2venc b-frames=0 control-rate=1 target-bitrate=8000000 idr-interval=15 ! "
    "video/x-h265,profile=main,stream-format=byte-stream,alignment=au ! "
    "h265parse config-interval=-1 ! video/x-h265,stream-format=byte-stream,alignment=au ! "
    "appsink name=output sync=false async=false max-buffers=2 wait-on-eos=false "
    "enable-last-sample=false";

static uint64_t buffer_time(const void *buffer, size_t offset)
{
    uint64_t time;
    memcpy(&time, (const uint8_t *)buffer + offset, sizeof(time));
    return time;
}

static int caps_supported(const void *caps)
{
    if (!caps || !gst.caps_is_fixed(caps))
        return 0;
    const void *structure = gst.caps_structure(caps, 0);
    const void *features = gst.caps_features(caps, 0);
    if (!structure || !features || strcmp(gst.structure_name(structure), "video/x-raw") ||
        !gst.features_contain(features, "memory:GBM"))
        return 0;
    const char *format = gst.structure_string(structure, "format");
    const char *compression = gst.structure_string(structure, "compression");
    int width, height, numerator, denominator;
    return format && !strcmp(format, "NV12") && compression && !strcmp(compression, "ubwc") &&
           gst.structure_int(structure, "width", &width) && width > 0 && width <= 1280 &&
           gst.structure_int(structure, "height", &height) && height > 0 && height <= 720 &&
           gst.structure_fraction(structure, "framerate", &numerator, &denominator) &&
           numerator > 0 && denominator > 0 && (int64_t)numerator <= (int64_t)denominator * 30;
}

static void raw_done(struct ml_live_codec *codec, void *sample)
{
    gst.sample_unref(sample);
    atomic_fetch_sub_explicit(&codec->raw_used, 1, memory_order_relaxed);
}

static int raw_reserve(struct ml_live_codec *codec)
{
    unsigned used = atomic_load_explicit(&codec->raw_used, memory_order_relaxed);
    return used < ML_LIVE_CODEC_RAW_LIMIT &&
           atomic_compare_exchange_strong_explicit(&codec->raw_used, &used, used + 1,
                                                   memory_order_relaxed, memory_order_relaxed);
}

static void release_slot(struct ml_live_codec *codec, struct retained_sample *entry)
{
    raw_done(codec, entry->sample);
    *entry = (struct retained_sample){0};
}

static int complete_input(struct ml_live_codec *codec, uint64_t pts)
{
    for (size_t i = 0; i < ML_LIVE_CODEC_RAW_LIMIT; i++) {
        struct retained_sample *entry = &codec->raw[i];
        if (entry->sample && entry->pts == pts) {
            release_slot(codec, entry);
            return 1;
        }
    }
    return 0;
}

/* Scan the access unit's prefix. h265parse repeats VPS/SPS/PPS at each IDR.
 * A parameter-only buffer has no frame to deliver.
 */
static int access_unit(const uint8_t *data, size_t bytes, unsigned *flags)
{
    unsigned parameter_sets = 0;
    for (size_t i = 0; i + 4 < bytes; i++) {
        if (data[i] || data[i + 1] || data[i + 2] != 1)
            continue;
        unsigned nal = ((unsigned)data[i + 3] >> 1) & 0x3fu;
        if (nal <= 31) {
            if (nal >= 16 && nal <= 21 && parameter_sets == 7)
                *flags |= ML_LIVE_AU_KEYFRAME;
            return 1;
        }
        if (nal >= 32 && nal <= 34)
            parameter_sets |= 1u << (nal - 32);
        i += 4;
    }
    return 0;
}

static int output_sample(struct ml_live_codec *codec, void *sample)
{
    void *buffer = gst.sample_buffer(sample);
    size_t size = buffer ? gst.buffer_size(buffer) : 0;
    if (!size || size > ML_LIVE_CACHE_MAX_AU_BYTES)
        return EMSGSIZE;
    unsigned native_flags = gst.buffer_flags(buffer);
    if (native_flags & GST_BUFFER_FLAG_CORRUPTED)
        return EIO;
    uint64_t pts = buffer_time(buffer, BUFFER_PTS);
    uint64_t duration = buffer_time(buffer, BUFFER_DURATION);
    GstMapInfo map = {0};
    if (!gst.buffer_map(buffer, &map, GST_MAP_READ))
        return EIO;
    unsigned flags = (native_flags & GST_BUFFER_FLAG_DISCONT) ? ML_LIVE_AU_DISCONTINUITY : 0u;
    int error = 0;
    if (map.size > ML_LIVE_CACHE_MAX_AU_BYTES)
        error = EMSGSIZE;
    else if (access_unit(map.data, map.size, &flags)) {
        if (pts == GST_TIME_NONE || !complete_input(codec, pts))
            error = EIO;
        else
            codec->output(codec->opaque, map.data, map.size, pts,
                          duration == GST_TIME_NONE ? 0 : duration, flags);
    }
    gst.buffer_unmap(buffer, &map);
    return error;
}

static void log_gst_error(const char *operation, GError *error)
{
    if (error) {
        fprintf(stderr, "magicaction5: Live Photo encoder %s: %s\n", operation, error->message);
        gst.error_free(error);
    }
}

static int check_bus(struct ml_live_codec *codec)
{
    void *message = gst.bus_poll(codec->bus, 0, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (!message)
        return 0;
    unsigned type;
    memcpy(&type, (const uint8_t *)message + MESSAGE_TYPE, sizeof(type));
    if (type == GST_MESSAGE_ERROR) {
        GError *error = NULL;
        char *debug = NULL;
        gst.parse_error(message, &error, &debug);
        log_gst_error("runtime", error);
        gst.g_free(debug);
    }
    gst.message_unref(message);
    return type == GST_MESSAGE_EOS ? EPIPE : EIO;
}

static int push_sample(struct ml_live_codec *codec, void *sample)
{
    void *caps = gst.sample_caps(sample);
    void *buffer = gst.sample_buffer(sample);
    if (!caps || !buffer || !gst.caps_are_equal(caps, codec->caps) || !gst.video_meta(buffer)) {
        raw_done(codec, sample);
        return EINVAL;
    }
    uint64_t pts = buffer_time(buffer, BUFFER_PTS);
    if (pts == GST_TIME_NONE) {
        raw_done(codec, sample);
        return EINVAL;
    }

    struct retained_sample *empty = NULL;
    for (size_t i = 0; i < ML_LIVE_CODEC_RAW_LIMIT; i++) {
        struct retained_sample *entry = &codec->raw[i];
        if (entry->sample && entry->pts == pts) {
            raw_done(codec, sample);
            return EINVAL;
        }
        if (!entry->sample && !empty)
            empty = entry;
    }
    if (!empty) {
        raw_done(codec, sample);
        return ENOBUFS;
    }
    *empty = (struct retained_sample){sample, pts};
    /* A new GstBuffer would require transferring memory-tagged GstVideoMeta
     * and can cause GStreamer to copy UBWC pixels. Feed the native reference
     * and retain its sample until the corresponding encoded frame is emitted.
     * appsrc owns the passed reference even when it reports flushing.
     */
    if (gst.app_src_push(codec->source, gst.buffer_ref(buffer)) == 0)
        return 0;
    release_slot(codec, empty);
    return EPIPE;
}

static void release_pending(struct ml_live_codec *codec)
{
    void *pending = atomic_exchange_explicit(&codec->pending, NULL, memory_order_acq_rel);
    if (pending)
        raw_done(codec, pending);
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void *encode(void *opaque)
{
    struct ml_live_codec *codec = opaque;
    int error = 0;
    uint64_t full_since = 0;
    while (!atomic_load_explicit(&codec->stop, memory_order_relaxed)) {
        error = check_bus(codec);
        if (error)
            break;
        void *input = atomic_exchange_explicit(&codec->pending, NULL, memory_order_acq_rel);
        if (input && (error = push_sample(codec, input)) != 0)
            break;
        void *output = gst.app_sink_pull(codec->sink, POLL_NS);
        if (output) {
            error = output_sample(codec, output);
            gst.sample_unref(output);
            if (error)
                break;
        }
        if (atomic_load_explicit(&codec->raw_used, memory_order_relaxed) < ML_LIVE_CODEC_RAW_LIMIT) {
            full_since = 0;
        } else {
            uint64_t now = monotonic_ns();
            if (!full_since)
                full_since = now;
            else if (now && now - full_since >= STALLED_NS) {
                /* Do not pin all three preview references if the driver
                 * stalls or requires a deeper raw queue than this mode allows.
                 */
                error = ETIMEDOUT;
                break;
            }
        }
    }
    atomic_store_explicit(&codec->failure, error, memory_order_release);
    atomic_store_explicit(&codec->stop, 1, memory_order_release);
    release_pending(codec);
    gst.set_state(codec->pipeline, GST_STATE_NULL);
    for (size_t i = 0; i < ML_LIVE_CODEC_RAW_LIMIT; i++) {
        if (codec->raw[i].sample)
            release_slot(codec, &codec->raw[i]);
    }
    return NULL;
}

static void destroy(struct ml_live_codec *codec)
{
    if (codec->bus)
        gst.object_unref(codec->bus);
    if (codec->sink)
        gst.object_unref(codec->sink);
    if (codec->source)
        gst.object_unref(codec->source);
    if (codec->pipeline)
        gst.object_unref(codec->pipeline);
    if (codec->caps)
        gst.caps_unref(codec->caps);
    free(codec);
}

struct ml_live_codec *ml_live_codec_open(void *prototype_sample, ml_live_au_callback output,
                                        void *opaque)
{
    if (!prototype_sample || !output) {
        errno = EINVAL;
        return NULL;
    }
    pthread_once(&gst_once, load_gst);
    if (!gst.ready || !gst.is_initialized()) {
        errno = ENOTSUP;
        return NULL;
    }
    void *caps = gst.sample_caps(prototype_sample);
    if (!caps_supported(caps)) {
        errno = ENOTSUP;
        return NULL;
    }

    struct ml_live_codec *codec = calloc(1, sizeof(*codec));
    if (!codec)
        return NULL;
    atomic_init(&codec->raw_used, 0);
    atomic_init(&codec->pending, NULL);
    atomic_init(&codec->stop, 0);
    atomic_init(&codec->failure, 0);
    codec->output = output;
    codec->opaque = opaque;
    codec->caps = gst.caps_ref(caps);

    GError *parse_error = NULL;
    int error = ENOTSUP;
    codec->pipeline = gst.parse_launch(encoder_pipeline, &parse_error);
    if (parse_error || !codec->pipeline) {
        log_gst_error("pipeline", parse_error);
        goto fail;
    }
    codec->source = gst.bin_get_by_name(codec->pipeline, "source");
    codec->sink = gst.bin_get_by_name(codec->pipeline, "output");
    codec->bus = gst.get_bus(codec->pipeline);
    if (!codec->source || !codec->sink || !codec->bus)
        goto fail;
    gst.app_src_set_caps(codec->source, codec->caps);
    if (!gst.set_state(codec->pipeline, GST_STATE_PLAYING)) {
        error = EIO;
        goto fail;
    }
    error = pthread_create(&codec->worker, NULL, encode, codec);
    if (error)
        goto fail;
    return codec;

fail:
    if (codec->pipeline)
        gst.set_state(codec->pipeline, GST_STATE_NULL);
    destroy(codec);
    errno = error;
    return NULL;
}

int ml_live_codec_submit(struct ml_live_codec *codec, void *sample)
{
    if (!codec || !sample) {
        errno = EINVAL;
        return -1;
    }
    if (atomic_load_explicit(&codec->stop, memory_order_acquire)) {
        int error = ml_live_codec_failed(codec);
        errno = error ? error : EPIPE;
        return -1;
    }
    if (atomic_load_explicit(&codec->pending, memory_order_relaxed) || !raw_reserve(codec))
        return 1;

    void *ref = gst.sample_ref(sample);
    void *empty = NULL;
    if (atomic_compare_exchange_strong_explicit(&codec->pending, &empty, ref,
                                                memory_order_release, memory_order_relaxed))
        return 0;
    raw_done(codec, ref);
    return 1;
}

int ml_live_codec_sample_timing(void *sample, uint64_t *pts_ns, uint64_t *source_ns)
{
    if (!sample || !pts_ns || !source_ns) {
        errno = EINVAL;
        return -1;
    }
    pthread_once(&gst_once, load_gst);
    if (!gst.ready) {
        errno = ENOTSUP;
        return -1;
    }
    void *buffer = gst.sample_buffer(sample);
    if (buffer && buffer_time(buffer, BUFFER_PTS) != GST_TIME_NONE) {
        *pts_ns = buffer_time(buffer, BUFFER_PTS);
        *source_ns = buffer_time(buffer, BUFFER_OFFSET_END);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int ml_live_codec_failed(const struct ml_live_codec *codec)
{
    return codec ? atomic_load_explicit(&codec->failure, memory_order_acquire) : EINVAL;
}

void ml_live_codec_close(struct ml_live_codec *codec)
{
    if (!codec)
        return;
    atomic_store_explicit(&codec->stop, 1, memory_order_release);
    pthread_join(codec->worker, NULL);
    release_pending(codec);
    destroy(codec);
}
