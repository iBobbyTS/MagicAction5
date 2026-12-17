/* Stock AC204 photo graph and ordinary single-shot dispatcher. */
#define _GNU_SOURCE
#include "heif_burst.h"
#include "heif_native_capture.h"
#include "heif_preview.h"
#include "heif_direct_layout.h"
#include "heif_direct_raw.h"
#include "heif_raw_blocks.h"
#include "../live_photo/live_photo_capture.h"
#include "../photo_interval_preview.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define BASE "/usr/lib/libgst_frwk_base.so"
#define CAPTURE_READY 0x9b50
#define SOURCE "/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so"
#define TOPMODE "/usr/lib/libdcam_cs_topmode_common_still.so"
#define CAMERA_COMMON "/usr/lib/libdcam_cs_cbb.so"
#define TOPMODE_COMMON "/usr/lib/libdcam_topmode_comm.so"
#define CAMDEV "/usr/lib/libdcam_camdev.so"
#define CAMERA_FRAMEWORK "/usr/lib/libdcam_frwk.so"
#define AUDIO_DEVICE "/usr/lib/libdcam_audiodev.so"
#define GST_ENGINE "/usr/lib/libdcam_frwk_gst_eng.so"
#define DCAM_BASE "/usr/lib/libdcam_base.so"
#define STORAGE "/usr/lib/libdcam_storage_dev.so"
#define NAMES "/usr/lib/libdcam_fnm.so"
#define DCF "/usr/lib/libdcam_fnm_ent2.so"
#define DEMUX "/usr/lib/libdcam_demuxer.so"
#define MUXER "/usr/lib/libdcam_muxer.so"
#define MEDIA_FILE_SERVICE "/usr/lib/libdcam_media_file_mgr_service.so"
#define DCF_NAME_BYTES 768
#define INTERNAL_DCIM "/mnt/media_rw/emulated/DCIM/"
#define META_LIBRARY "/usr/lib/libcamera_metadata.so.0"
#define CAMERA_SERVER "/usr/lib/libdcam_camera_service_server.so"

struct gst_api {
    void *(*parse_bin)(const char *, int, void **);
    int (*add)(void *, void *);
    int (*remove)(void *, void *);
    void *(*request_pad)(void *, const char *);
    void (*release_pad)(void *, void *);
    void *(*get_pad)(void *, const char *);
    int (*link)(void *, void *);
    int (*unlink)(void *, void *);
    void *(*ref)(void *);
    void (*unref)(void *);
    void *(*parent)(void *);
    int (*get_state)(void *, int *, int *, uint64_t);
    void *(*get_element)(void *, const char *);
    void (*get_property)(void *, const char *, ...);
    void (*set_property)(void *, const char *, ...);
    void *(*caps_copy)(void *);
    unsigned (*caps_size)(void *);
    void *(*caps_structure)(void *, unsigned);
    const char *(*structure_name)(const void *);
    int (*structure_int)(const void *, const char *, int *);
    void (*caps_set)(void *, const char *, ...);
    void (*caps_unref)(void *);
    void *(*caps_event)(void *);
    int (*push_event)(void *, void *);
    void *(*allowed_caps)(void *);
};

struct branch {
    void *bin, *src_pad, *sink_pad;
    bool added, linked;
};

struct still_graph {
    struct gst_api gst;
    struct branch branch[2];
    void *pipeline, *source, *raw_config, *raw_caps;
    const struct ml_heif_direct_layout *layout;
};

static pthread_mutex_t graph_lock = PTHREAD_MUTEX_INITIALIZER;
static struct still_graph owned_graph;
static atomic_bool native_direct_ready;
static atomic_uint graph_generation;
static _Atomic(void *) photo_device;
static pthread_mutex_t result_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t observe_until, requested_wall;
static char shot_path[DCF_NAME_BYTES];
static const struct ml_heif_direct_layout *direct_layout;
static _Atomic int raw_output = -1;
static const struct ml_heif_direct_layout *raw_layout;
static bool capture_raw;
static void *direct_source, *direct_jpeg, *direct_raw, *direct_yuv;
static uintptr_t capture_owner;
static int (*direct_capture)(void *, void *, void *, void *, void *, int, unsigned, void *);
static void (*stop_capture_signal)(void *, const char *);
static atomic_bool burst_signal_ready;
static pthread_mutex_t burst_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ml_heif_burst_plan burst_intent;
static uint64_t burst_intent_until;
static _Thread_local struct ml_heif_burst_plan burst_dispatch;
static _Thread_local unsigned burst_requests;
static const void *(*lock_metadata)(const void *);
static int (*unlock_metadata)(const void *, const void *);

struct metadata_entry {
    size_t index;
    uint32_t tag;
    uint8_t type;
    size_t count;
    const void *data;
};
_Static_assert(sizeof(struct metadata_entry) == 32, "unexpected Android capture metadata ABI");
static int (*find_metadata)(const void *, uint32_t, struct metadata_entry *);
static void *(*probe_buffer)(void *);
static unsigned (*buffer_memories)(void *);
struct gst_map_info {
    void *memory;
    int flags;
    unsigned char *data;
    size_t size, maximum;
    void *reserved[8];
};
static int (*map_buffer)(void *, struct gst_map_info *, int);
static void (*unmap_buffer)(void *, struct gst_map_info *);
static void *(*retain_buffer)(void *);
static void (*release_buffer)(void *);

static struct {
    pthread_mutex_t lock;
    struct ml_heif_burst_plan plan;
    const struct ml_heif_direct_layout *layout;
    void *queue[3];
    unsigned next, end, retained;
} bayer = {.lock = PTHREAD_MUTEX_INITIALIZER};


static void *pointer_at(const void *data, size_t offset)
{
    void *out;
    memcpy(&out, (const unsigned char *)data + offset, sizeof(out));
    return out;
}

static uint32_t number_at(const void *data, size_t offset)
{
    uint32_t out;
    memcpy(&out, (const unsigned char *)data + offset, sizeof(out));
    return out;
}

static bool match_caps(const struct gst_api *gst, void *caps, const char *media, int w, int h)
{
    if (!caps || gst->caps_size(caps) != 1)
        return false;
    void *structure = gst->caps_structure(caps, 0);
    if (!structure || strcmp(gst->structure_name(structure), media))
        return false;
    int width = 0, height = 0;
    return gst->structure_int(structure, "width", &width)
        && gst->structure_int(structure, "height", &height) && width == w && height == h;
}

static bool caller_is(const char *path, const void *address, uintptr_t offset, uintptr_t *base)
{
    Dl_info origin;
    if (!dladdr(address, &origin) || !origin.dli_fname)
        return false;
    /* The stock app loads its still controller using a root-relative path. */
    if (strcmp(origin.dli_fname, path) && strcmp(origin.dli_fname, path + 1))
        return false;
    *base = (uintptr_t)origin.dli_fbase;
    return (uintptr_t)address - *base == offset;
}

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec tick;
    return clock_gettime(clock, &tick) ? 0 : (uint64_t)tick.tv_sec * 1000000000 + tick.tv_nsec;
}

static bool read_stock(const void *address, void *value, size_t size)
{
    struct iovec out = {value, size}, in = {(void *)address, size};
    return process_vm_readv(getpid(), &out, 1, &in, 1, 0) == (ssize_t)size;
}

/* Same group and is_capturing method used by the native stream manager. */
static unsigned char *stock_capture_group(void)
{
    unsigned char *device = atomic_load(&photo_device), *engine, *group;
    void *capturing;
    uintptr_t base;
    if (!device || !read_stock(device + 0x3f88, &engine, sizeof(engine)) || !engine ||
        !read_stock(engine + 0x3b0, &group, sizeof(group)) || !group ||
        !read_stock(group + 0x68, &capturing, sizeof(capturing)) ||
        !caller_is(GST_ENGINE, capturing, 0x6620, &base))
        return NULL;
    return group;
}

static bool stock_capture_idle(const unsigned char *group)
{
    unsigned char busy;
    void *finish_timer;
    return group && read_stock(group + 0x414, &busy, sizeof(busy)) && !(busy & 1) &&
           read_stock(group + 0x448, &finish_timer, sizeof(finish_timer)) && !finish_timer;
}

static bool direct_selection(bool *raw)
{
    char text[64] = {0};
    struct stat file;
    int fd = open(ML_HEIF_NATIVE_ENABLE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    ssize_t size = fstat(fd, &file) || !S_ISREG(file.st_mode) || file.st_uid != geteuid() ||
                   (file.st_mode & 0777) != 0600 ? -1 : read(fd, text, sizeof(text) - 1);
    close(fd);
    unsigned width, height, packed, storage;
    char extra;
    if (size <= 0 || size == (ssize_t)sizeof(text) - 1 ||
        sscanf(text, "%u %u %u %u %c", &width, &height, &packed, &storage, &extra) != 4 ||
        !ml_heif_direct_layout(width, height) ||
        packed != 2 || (storage != 1 && (storage != 2 || access(ML_HEIF_DIRECT_RAW_PROFILE, R_OK))))
        return false;
    if (raw)
        *raw = storage == 2;
    return true;
}

int ml_heif_direct_burst_admit(void *camera, bool live_suspended)
{
    if (access(ML_HEIF_NATIVE_ENABLE, F_OK))
        return 0;
    struct { uint32_t duration; uint8_t count; } settings = {0};
    int (*get_burst)(void *, void *) = dlsym(RTLD_NEXT, "cam_event_handler_get_burst_param");
    uintptr_t base;
    if (!camera || !caller_is(CAMERA_SERVER, (const void *)get_burst, 0xdaf90, &base) ||
        get_burst(camera, &settings))
        return -EAGAIN;
    if (settings.count == 1 && !settings.duration)
        return 0;
    /* Wait for the daemon to switch the internal still graph back from RAW. */
    if (!access(ML_HEIF_NATIVE_DIR "hdr-output", F_OK))
        return -EAGAIN;
    if (!stock_capture_idle(stock_capture_group()))
        return -EBUSY;
    bool raw;
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    if (!now || settings.count < 2 || settings.count > ML_HEIF_BURST_MAX ||
        (settings.duration != 1000 && settings.duration != 3000) ||
        !atomic_load(&native_direct_ready) || !atomic_load(&burst_signal_ready) ||
        !direct_selection(&raw) || (raw && (!retain_buffer || !release_buffer)) ||
        (!live_suspended && !access(ML_LIVE_ENABLE, F_OK)) ||
        !access(ML_HEIF_NATIVE_STAMP, F_OK))
        return -EAGAIN;

    pthread_mutex_lock(&result_lock);
    const struct ml_heif_direct_layout *layout = direct_layout;
    pthread_mutex_unlock(&result_lock);
    if (!layout)
        return -EAGAIN;
    struct ml_heif_burst_plan plan = {
        .wall_ns = clock_ns(CLOCK_REALTIME), .width = layout->width, .height = layout->height,
        .count = settings.count, .interval_ms = settings.duration / (settings.count - 1),
        .storage = raw ? 2 : 1,
    };
    if (!ml_heif_burst_wait_for_memory(&plan))
        return -EAGAIN;
    plan.wall_ns = clock_ns(CLOCK_REALTIME);

    pthread_mutex_lock(&burst_lock);
    int result = -EBUSY;
    now = clock_ns(CLOCK_MONOTONIC);
    if (now >= burst_intent_until) {
        burst_intent = plan;
        burst_intent_until = now + UINT64_C(1500000000);
        result = 0;
    }
    pthread_mutex_unlock(&burst_lock);
    return result;
}

static struct ml_heif_burst_plan take_burst_intent(void)
{
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    struct ml_heif_burst_plan plan = {0};
    pthread_mutex_lock(&burst_lock);
    if (now && now < burst_intent_until)
        plan = burst_intent;
    burst_intent_until = 0;
    pthread_mutex_unlock(&burst_lock);
    return plan;
}

int ml_heif_burst_dispatch_begin(const void *params)
{
    struct ml_heif_burst_plan plan = {0};
    if (access(ML_HEIF_BURST_PLAN, F_OK))
        return 0;
    const unsigned char *command = params;
    if (!ml_heif_burst_plan_read(&plan) || !access(ML_HEIF_BURST_ABORT, F_OK) ||
        !params || command[0x14] != plan.count || number_at(params, 0x18) != plan.interval_ms ||
        !ml_heif_direct_shutter_active() || !atomic_load(&burst_signal_ready)) {
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        ml_heif_burst_mark(ML_HEIF_BURST_DONE);
        ml_heif_burst_mark(ML_HEIF_BURST_SUBMITTED);
        return -EAGAIN;
    }
    burst_dispatch = plan;
    burst_requests = 0;
    return 1;
}

int ml_heif_burst_dispatch_end(int result)
{
    if (result || burst_requests != burst_dispatch.count) {
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        if (!burst_requests)
            ml_heif_burst_mark(ML_HEIF_BURST_DONE);
        if (!result)
            result = -EIO;
    }
    ml_heif_burst_receipt(ML_HEIF_BURST_SUBMITTED, burst_dispatch.wall_ns, burst_requests);
    burst_dispatch.wall_ns = 0;
    return result;
}

static int capture_burst_image(void *source, unsigned mode, unsigned count, void *metadata,
                               unsigned flags, void *unused)
{
    (void)flags;
    (void)unused;
    if (!burst_dispatch.wall_ns)
        return 0;
    stop_capture_signal(source, "capture-image");
    if (source != direct_source || mode != 1 || count != 1 ||
        burst_requests >= burst_dispatch.count || !access(ML_HEIF_BURST_ABORT, F_OK)) {
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        return 0;
    }
    void *context = pointer_at(source, 0x130);
    if (!context || number_at(context, 0x20) ||
        !direct_capture(context, direct_jpeg, burst_dispatch.storage == 2 ? direct_raw : NULL,
                        direct_yuv, NULL, mode, count, metadata)) {
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        return 0;
    }
    ++burst_requests;
    return 1;
}

static float metadata_float(const void *packet, uint32_t tag)
{
    struct metadata_entry entry = {0};
    float value = 0;
    if (!find_metadata(packet, tag, &entry) && entry.data && entry.count == 1 && entry.type == 2)
        memcpy(&value, entry.data, sizeof(value));
    return value > 0 && value <= 100 ? value : 0;
}

static float predictive_gain(const void *packet)
{
    struct metadata_entry entry = {0};
    float value = 0;
    if (!find_metadata(packet, 0x80130005, &entry) && entry.data && entry.count == 304 && entry.type == 0)
        memcpy(&value, (const unsigned char *)entry.data + 0x14, sizeof(value));
    return value > 0 && value <= 64 ? value : 0;
}

static void write_lens_gain(const void *packet, uint64_t timestamp)
{
    struct metadata_entry entry = {0};
    if (find_metadata(packet, 0x80b70044, &entry) || !entry.data || entry.count != 13 * 17 * 3 || entry.type != 2)
        return;
    int fd = open(ML_HEIF_DIRECT_GAIN, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    struct stat record;
    struct iovec data[] = {{&timestamp, sizeof(timestamp)}, {(void *)entry.data, entry.count * sizeof(float)}};
    if (!fstat(fd, &record) && S_ISREG(record.st_mode) && record.st_uid == geteuid() &&
        (record.st_mode & 0777) == 0600 && record.st_size < ML_HEIF_DIRECT_GAIN_LIMIT - 4096) {
        ssize_t expected = sizeof(timestamp) + entry.count * sizeof(float);
        if (writev(fd, data, 2) != expected)
            (void)ftruncate(fd, record.st_size);
    }
    close(fd);
}

static void capture_metadata(void *source, const void *metadata, void *unused)
{
    (void)unused;
    uint64_t wall = clock_ns(CLOCK_REALTIME);
    uint64_t monotonic = clock_ns(CLOCK_MONOTONIC);
    pthread_mutex_lock(&result_lock);
    if (source != direct_source || !metadata || !wall || !monotonic ||
        monotonic >= observe_until || !ml_heif_direct_shutter_active())
        goto done;
    const void *packet = lock_metadata(metadata);
    if (!packet)
        goto done;
    struct metadata_entry stamp = {0}, exposure = {0}, iso = {0};
    uint64_t timestamp = 0, shutter = 0;
    uint32_t sensitivity = 0;
    if (!find_metadata(packet, 0xe0010, &stamp) && stamp.data && stamp.count == 1 && stamp.type == 3 &&
        !find_metadata(packet, 0xe0000, &exposure) && exposure.data && exposure.count == 1 && exposure.type == 3 &&
        !find_metadata(packet, 0xe0002, &iso) && iso.data && iso.count == 1 && iso.type == 1) {
        memcpy(&timestamp, stamp.data, sizeof(timestamp));
        memcpy(&shutter, exposure.data, sizeof(shutter));
        memcpy(&sensitivity, iso.data, sizeof(sensitivity));
    }
    float aperture = metadata_float(packet, 0x80000), focal = metadata_float(packet, 0x80002);
    float predictive = 0, adrc = 0, r = 0, g = 0, b = 0;
    if (capture_raw && timestamp && shutter && sensitivity) {
        predictive = predictive_gain(packet);
        adrc = metadata_float(packet, 0x80130020);
        r = metadata_float(packet, 0x8013000b);
        g = metadata_float(packet, 0x8013000c);
        b = metadata_float(packet, 0x8013000d);
        write_lens_gain(packet, timestamp);
    }
    unlock_metadata(metadata, packet);
    if (timestamp && shutter && sensitivity) {
        int fd = open(ML_HEIF_DIRECT_METADATA, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            struct stat info;
            if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == geteuid() &&
                (info.st_mode & 0777) == 0600 && info.st_size < ML_HEIF_DIRECT_METADATA_LIMIT - 1024)
                dprintf(fd, "{\"timestamp_ns\":%llu,\"exposure_ns\":%llu,\"iso\":%u,"
                            "\"received_wall_ns\":%llu,\"requested_wall_ns\":%llu,"
                            "\"aperture\":%.9g,\"focal\":%.9g,\"predictive\":%.9g,"
                            "\"adrc\":%.9g,\"awb\":[%.9g,%.9g,%.9g],\"output\":\"%s\"}\n",
                        (unsigned long long)timestamp, (unsigned long long)shutter, sensitivity,
                            (unsigned long long)wall, (unsigned long long)requested_wall,
                        aperture, focal, predictive, adrc, r, g, b, shot_path);
            close(fd);
        }
    }
done:
    pthread_mutex_unlock(&result_lock);
}

static void bayer_directory(char *path, size_t size, uint64_t wall)
{
    snprintf(path, size, ML_HEIF_BURST_RAW_DIR "%llu", (unsigned long long)wall);
}

static int stage_bayer(void *buffer, const struct ml_heif_direct_layout *layout, const char *directory, bool staged_in_ram)
{
    uint64_t stamp;
    memcpy(&stamp, (const unsigned char *)buffer + 0x68, sizeof(stamp));
    struct gst_map_info map = {0};
    if (!stamp || buffer_memories(buffer) != 1 || !map_buffer(buffer, &map, 1))
        return -EINVAL;
    char temporary[160], ready[160];
    const char *prefix = staged_in_ram ? "raw-" : "";
    snprintf(temporary, sizeof(temporary), "%s/%s%llu.tmp", directory, prefix, (unsigned long long)stamp);
    snprintf(ready, sizeof(ready), "%s/%s%llu.rawz", directory, prefix, (unsigned long long)stamp);
    int result = ml_heif_burst_raw_stage(temporary, map.data, map.size, layout, ml_heif_burst_memory_available);
    unmap_buffer(buffer, &map);
    if (!result && (!access(ready, F_OK) || rename(temporary, ready))) {
        unlink(temporary);
        return -EIO;
    }
    return result;
}

static void *drain_bayer(void *unused)
{
    (void)unused;
    const struct ml_heif_burst_plan plan = bayer.plan;
    const struct ml_heif_direct_layout *layout = bayer.layout;
    char directory[128];
    bayer_directory(directory, sizeof(directory), plan.wall_ns);
    uint64_t deadline = clock_ns(CLOCK_MONOTONIC) + UINT64_C(12000000000);
    unsigned completed = 0;
    bool in_ram = ml_heif_burst_compact_nv21(&plan);
    bool aborting = false;
    while (completed < plan.count) {
        pthread_mutex_lock(&bayer.lock);
        if (!ml_heif_direct_shutter_active() || !access(ML_HEIF_BURST_ABORT, F_OK) ||
            clock_ns(CLOCK_MONOTONIC) >= deadline)
            aborting = true;
        void *buffer = bayer.next < bayer.end ? bayer.queue[bayer.next++ % 3] : NULL;
        if (!buffer && aborting) {
            bayer.plan.wall_ns = 0;
            pthread_mutex_unlock(&bayer.lock);
            goto done;
        }
        pthread_mutex_unlock(&bayer.lock);
        if (!buffer) {
            const struct timespec interval = {.tv_nsec = 2000000};
            nanosleep(&interval, NULL);
            continue;
        }
        uint64_t start = clock_ns(CLOCK_MONOTONIC);
        int result = aborting ? -ECANCELED : stage_bayer(buffer, layout,
                       in_ram ? ML_HEIF_BURST_DIR : directory, in_ram);
        release_buffer(buffer);
        if (!aborting && result) {
            int fd = open(ML_HEIF_NATIVE_REJECT, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) {
                dprintf(fd, "burst Bayer frame %u stage %d after %llu ms\n", completed + 1, result,
                        (unsigned long long)((clock_ns(CLOCK_MONOTONIC) - start) / UINT64_C(1000000)));
                close(fd);
            }
            ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
            aborting = true;
        }
        pthread_mutex_lock(&bayer.lock);
        --bayer.retained;
        pthread_mutex_unlock(&bayer.lock);
        ++completed;
    }
    pthread_mutex_lock(&bayer.lock);
    bayer.plan.wall_ns = 0;
    pthread_mutex_unlock(&bayer.lock);
done:
    if (aborting)
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
    ml_heif_burst_mark(ML_HEIF_BURST_RAW_DONE);
    return NULL;
}

static bool start_bayer(const struct ml_heif_burst_plan *plan, const struct ml_heif_direct_layout *layout)
{
    pthread_mutex_lock(&bayer.lock);
    if (bayer.plan.wall_ns) {
        pthread_mutex_unlock(&bayer.lock);
        return false;
    }
    char directory[128];
    bayer_directory(directory, sizeof(directory), plan->wall_ns);
    if (mkdir(directory, 0700)) {
        pthread_mutex_unlock(&bayer.lock);
        return false;
    }
    char nv21[128] = {0};
    if (ml_heif_burst_compact_nv21(plan) && access(ML_HEIF_RAW_OUTPUT, F_OK)) {
        snprintf(nv21, sizeof(nv21), ML_HEIF_BURST_NV21_DIR "%llu", (unsigned long long)plan->wall_ns);
        if (mkdir(nv21, 0700)) {
            rmdir(directory);
            pthread_mutex_unlock(&bayer.lock);
            return false;
        }
    }
    bayer.plan = *plan;
    bayer.layout = layout;
    bayer.next = bayer.end = bayer.retained = 0;
    pthread_t worker;
    int error = pthread_create(&worker, NULL, drain_bayer, NULL);
    if (error) {
        bayer.plan.wall_ns = 0;
        rmdir(directory);
        if (nv21[0])
            rmdir(nv21);
    } else {
        pthread_detach(worker);
    }
    pthread_mutex_unlock(&bayer.lock);
    return !error;
}

static int drop_direct_raw(void *pad, void *info, void *unused)
{
    (void)pad;
    (void)unused;
    if (!ml_heif_direct_shutter_active())
        return 1;
    void *buffer = probe_buffer(info);
    pthread_mutex_lock(&bayer.lock);
    if (bayer.plan.wall_ns) {
        unsigned limit = bayer.plan.width > 4000 ? 2 : 3;
        if (!buffer || bayer.retained >= limit || bayer.end >= bayer.plan.count ||
            !access(ML_HEIF_BURST_ABORT, F_OK)) {
            ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        } else {
            bayer.queue[bayer.end++ % 3] = retain_buffer(buffer);
            ++bayer.retained;
        }
        pthread_mutex_unlock(&bayer.lock);
        return 0;
    }
    pthread_mutex_unlock(&bayer.lock);
    int fd = atomic_exchange(&raw_output, -1);
    if (fd < 0)
        return 0;
    struct gst_map_info map = {0};
    int result = -EINVAL;
    if (buffer && buffer_memories(buffer) == 1 && map_buffer(buffer, &map, 1)) {
        uint64_t stamp;
        memcpy(&stamp, (const unsigned char *)buffer + 0x68, sizeof(stamp));
        result = ml_heif_direct_raw_write(fd, map.data, map.size, raw_layout, stamp);
        unmap_buffer(buffer, &map);
    }
    close(fd);
    if (result && ml_heif_direct_shutter_active()) {
        int rejected = open(ML_HEIF_NATIVE_REJECT, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (rejected >= 0) {
            dprintf(rejected, "direct RAW buffer (%d)\n", result);
            close(rejected);
        }
    }
    return 0;
}

static void prepare_direct_capture(uintptr_t base, void *owner, void *source, void *pipeline,
                                   const struct gst_api *gst, void *yuv)
{
    void *plugin = dlopen(SOURCE, RTLD_NOLOAD | RTLD_NOW);
    void *metadata = dlopen(META_LIBRARY, RTLD_NOLOAD | RTLD_NOW);
    if (!plugin || !metadata)
        goto done;
    int (*capture)(void *, void *, void *, void *, void *, int, unsigned, void *) =
        dlsym(plugin, "gst_qmmf_context_capture_image");
    lock_metadata = dlsym(metadata, "_ZNK7android8hardware6camera6common4V1_06helper14CameraMetadata10getAndLockEv");
    unlock_metadata = dlsym(metadata, "_ZNK7android8hardware6camera6common4V1_06helper14CameraMetadata6unlockEPK15camera_metadata");
    find_metadata = dlsym(metadata, "find_camera_metadata_ro_entry");
    unsigned long (*connect)(void *, const char *, void (*)(void),
                             void *, void *, int) = dlsym(RTLD_DEFAULT, "g_signal_connect_data");
    unsigned long (*find_handler)(void *, unsigned, unsigned, unsigned, void *, void *, void *) =
        dlsym(RTLD_DEFAULT, "g_signal_handler_find");
    unsigned long (*add_probe)(void *, unsigned, int (*)(void *, void *, void *),
                               void *, void *) = dlsym(RTLD_DEFAULT, "gst_pad_add_probe");
    unsigned (*quark)(const char *) = dlsym(RTLD_DEFAULT, "g_quark_from_static_string");
    void *(*get_data)(void *, unsigned) = dlsym(RTLD_DEFAULT, "g_object_get_qdata");
    void (*set_data)(void *, unsigned, void *) = dlsym(RTLD_DEFAULT, "g_object_set_qdata");
    probe_buffer = dlsym(RTLD_DEFAULT, "gst_pad_probe_info_get_buffer");
    buffer_memories = dlsym(RTLD_DEFAULT, "gst_buffer_n_memory");
    map_buffer = dlsym(RTLD_DEFAULT, "gst_buffer_map");
    unmap_buffer = dlsym(RTLD_DEFAULT, "gst_buffer_unmap");
    retain_buffer = dlsym(RTLD_DEFAULT, "gst_mini_object_ref");
    release_buffer = dlsym(RTLD_DEFAULT, "gst_mini_object_unref");
    Dl_info loc;
    if (!capture || !lock_metadata || !unlock_metadata || !find_metadata || !connect || !find_handler ||
        !add_probe || !quark || !get_data || !set_data
        || !probe_buffer || !buffer_memories || !map_buffer || !unmap_buffer
        || !dladdr((void *)capture, &loc) || !loc.dli_fname || strcmp(loc.dli_fname, SOURCE))
        goto done;
    void *sink = gst->get_element(pipeline, "raw_sink");
    if (!sink)
        goto done;
    void *pad = gst->get_pad(sink, "sink");
    gst->unref(sink);
    if (!pad)
        goto done;
    unsigned key = quark("magicaction5-direct-heif-raw-probe");
    bool raw_filter = get_data(pad, key) != NULL;
    if (!raw_filter && add_probe(pad, 16, drop_direct_raw, NULL, NULL)) {
        set_data(pad, key, (void *)(uintptr_t)1);
        raw_filter = true;
    }
    gst->unref(pad);
    if (!raw_filter)
        goto done;
    capture_owner = base + 0x4f020;
    pthread_mutex_lock(&result_lock);
    direct_source = source;
    direct_jpeg = pointer_at(owner, 0xf8);
    direct_raw = pointer_at(owner, 0x190);
    direct_yuv = yuv;
    direct_capture = capture;
    if (!find_handler(source, 1u << 3, 0, 0, NULL, (void *)capture_metadata, NULL) &&
        !connect(source, "result-metadata", (void (*)(void))capture_metadata, NULL, NULL, 0))
        direct_capture = NULL;
    stop_capture_signal = dlsym(RTLD_DEFAULT, "g_signal_stop_emission_by_name");
    /* The pinned djiqmmfsrc capture-image action has a RUN_LAST stock
     * handler. An ordinary handler can take just our scoped burst frames. */
    atomic_store(&burst_signal_ready, direct_capture && stop_capture_signal &&
        (find_handler(source, 1u << 3, 0, 0, NULL, (void *)capture_burst_image, NULL) ||
         connect(source, "capture-image", (void (*)(void))capture_burst_image, NULL, NULL, 0)));
    pthread_mutex_unlock(&result_lock);
done:
    if (metadata)
        dlclose(metadata);
    if (plugin)
        dlclose(plugin);
}

static bool object_in(const struct gst_api *gst, void *object, void *container)
{
    void *parent = gst->parent(object);
    if (parent)
        gst->unref(parent);
    return parent == container;
}

static void branch_cleanup(const struct gst_api *gst, void *pipeline, void *source,
                           const struct branch *branch)
{
    if (branch->linked)
        gst->unlink(branch->src_pad, branch->sink_pad);
    if (branch->src_pad && object_in(gst, branch->src_pad, source))
        gst->release_pad(source, branch->src_pad);
    if (branch->src_pad)
        gst->unref(branch->src_pad);
    if (branch->sink_pad)
        gst->unref(branch->sink_pad);
    if (branch->added && object_in(gst, branch->bin, pipeline))
        gst->remove(pipeline, branch->bin);
    else if (branch->bin && !branch->added)
        gst->unref(branch->bin);
}

static void finish_still_graph(struct still_graph *graph)
{
    const struct gst_api *gst = &graph->gst;
    void *caps = NULL;
    gst->get_property(graph->raw_config, "caps", &caps, NULL);
    if (match_caps(gst, caps, "video/x-bayer", graph->layout->raw_width, graph->layout->raw_height))
        gst->set_property(graph->raw_config, "caps", graph->raw_caps, NULL);
    if (caps)
        gst->caps_unref(caps);
    for (unsigned i = 2; i != 0; --i) {
        const struct branch *branch = &graph->branch[i - 1];
        branch_cleanup(gst, graph->pipeline, graph->source, branch);
        gst->unref(branch->bin);
    }
    gst->caps_unref(graph->raw_caps);
    gst->unref(graph->raw_config);
    gst->unref(graph->source);
    gst->unref(graph->pipeline);
}

static bool owns_still_graph(void *pipeline)
{
    pthread_mutex_lock(&graph_lock);
    bool owned = owned_graph.pipeline && (!pipeline || pipeline == owned_graph.pipeline);
    pthread_mutex_unlock(&graph_lock);
    return owned;
}

static bool release_still_graph(void *pipeline)
{
    struct still_graph graph = {0};
    pthread_mutex_lock(&graph_lock);
    if (owned_graph.pipeline && (!pipeline || pipeline == owned_graph.pipeline)) {
        int current = 0, pending_state = 0;
        owned_graph.gst.get_state(owned_graph.pipeline, &current, &pending_state, 0);
        if ((current != 1 && current != 2) || pending_state != 0) {
            pthread_mutex_unlock(&graph_lock);
            return false;
        }
        graph = owned_graph;
        memset(&owned_graph, 0, sizeof(owned_graph));
    }
    pthread_mutex_unlock(&graph_lock);
    if (graph.pipeline)
        finish_still_graph(&graph);
    return true;
}

static bool add_branch(const struct gst_api *gst, struct branch *branch, void *pipeline, void *source,
                       const char *description)
{
    branch->bin = gst->parse_bin(description, 1, NULL);
    if (!branch->bin)
        return false;
    branch->added = gst->add(pipeline, branch->bin);
    if (!branch->added)
        return false;
    branch->src_pad = gst->request_pad(source, "image_%u");
    branch->sink_pad = gst->get_pad(branch->bin, "sink");
    if (!branch->src_pad || !branch->sink_pad)
        return false;
    branch->linked = gst->link(branch->src_pad, branch->sink_pad) == 0;
    return branch->linked;
}

static int setup_still_pads(uintptr_t base, void *pipeline)
{
    struct gst_api gst = {
        .parse_bin = dlsym(RTLD_DEFAULT, "gst_parse_bin_from_description"),
        .add = dlsym(RTLD_DEFAULT, "gst_bin_add"),
        .remove = dlsym(RTLD_DEFAULT, "gst_bin_remove"),
        .request_pad = dlsym(RTLD_DEFAULT, "gst_element_request_pad_simple"),
        .release_pad = dlsym(RTLD_DEFAULT, "gst_element_release_request_pad"),
        .get_pad = dlsym(RTLD_DEFAULT, "gst_element_get_static_pad"),
        .link = dlsym(RTLD_DEFAULT, "gst_pad_link"),
        .unlink = dlsym(RTLD_DEFAULT, "gst_pad_unlink"),
        .ref = dlsym(RTLD_DEFAULT, "gst_object_ref"),
        .unref = dlsym(RTLD_DEFAULT, "gst_object_unref"),
        .parent = dlsym(RTLD_DEFAULT, "gst_object_get_parent"),
        .get_state = dlsym(RTLD_DEFAULT, "gst_element_get_state"),
        .get_element = dlsym(RTLD_DEFAULT, "gst_bin_get_by_name"),
        .get_property = dlsym(RTLD_DEFAULT, "g_object_get"),
        .set_property = dlsym(RTLD_DEFAULT, "g_object_set"),
        .caps_copy = dlsym(RTLD_DEFAULT, "gst_caps_copy"),
        .caps_size = dlsym(RTLD_DEFAULT, "gst_caps_get_size"),
        .caps_structure = dlsym(RTLD_DEFAULT, "gst_caps_get_structure"),
        .structure_name = dlsym(RTLD_DEFAULT, "gst_structure_get_name"),
        .structure_int = dlsym(RTLD_DEFAULT, "gst_structure_get_int"),
        .caps_set = dlsym(RTLD_DEFAULT, "gst_caps_set_simple"),
        .caps_unref = dlsym(RTLD_DEFAULT, "gst_mini_object_unref"),
        .caps_event = dlsym(RTLD_DEFAULT, "gst_event_new_caps"),
        .push_event = dlsym(RTLD_DEFAULT, "gst_pad_push_event"),
        .allowed_caps = dlsym(RTLD_DEFAULT, "gst_pad_get_allowed_caps"),

    };
    if (!gst.parse_bin || !gst.add || !gst.remove || !gst.request_pad || !gst.release_pad
        || !gst.get_pad || !gst.link || !gst.unlink || !gst.ref || !gst.unref || !gst.parent ||
        !gst.get_state || !gst.get_element
        || !gst.get_property || !gst.set_property || !gst.caps_copy || !gst.caps_size
        || !gst.caps_structure || !gst.structure_name || !gst.structure_int || !gst.caps_set || !gst.caps_unref
        || !gst.caps_event || !gst.push_event || !gst.allowed_caps)
        return -ENOSYS;

    const void *owner = pointer_at((void *)base, 0x4f020);
    if (!owner || pointer_at(owner, 8) != pipeline || number_at(owner, 0x28))
        return -EINVAL;
    void *source = pointer_at(owner, 0x38);
    void *raw_pad = pointer_at(owner, 0x190);
    if (!source || !pointer_at(owner, 0xf8) || !raw_pad)
        return -ENOTSUP;
    void *jpeg_config = gst.get_element(pipeline, "jpeg_config");
    void *raw_config = gst.get_element(pipeline, "raw_config");
    void *jpeg_caps = NULL, *raw_caps = NULL;
    if (jpeg_config)
        gst.get_property(jpeg_config, "caps", &jpeg_caps, NULL);
    if (raw_config)
        gst.get_property(raw_config, "caps", &raw_caps, NULL);
    const struct ml_heif_direct_layout *layout = NULL;
    if (jpeg_caps && gst.caps_size(jpeg_caps) == 1) {
        void *structure = gst.caps_structure(jpeg_caps, 0);
        int width = 0, height = 0;
        if (structure && !strcmp(gst.structure_name(structure), "image/jpeg") &&
            gst.structure_int(structure, "width", &width) && gst.structure_int(structure, "height", &height))
            layout = ml_heif_direct_layout(width, height);
    }
    bool matched = layout && match_caps(&gst, raw_caps, "video/x-bayer", layout->width, layout->height);
    void *sensor_caps = matched ? gst.caps_copy(raw_caps) : NULL;
    if (jpeg_caps)
        gst.caps_unref(jpeg_caps);
    if (jpeg_config)
        gst.unref(jpeg_config);
    if (!sensor_caps) {
        if (raw_caps)
            gst.caps_unref(raw_caps);
        if (raw_config)
            gst.unref(raw_config);
        return -ENOTSUP;
    }
    gst.caps_set(sensor_caps, "width", (uintptr_t)24, layout->raw_width,
                 "height", (uintptr_t)24, layout->raw_height, NULL);

    char descriptions[2][180];
    const char *description = "capsfilter caps=\"video/x-raw,format=NV21,width=%u,height=%u,framerate=30/1\""
                              " ! fakesink sync=false async=false enable-last-sample=false";
    snprintf(descriptions[0], sizeof(descriptions[0]), description, layout->width, layout->height);
    snprintf(descriptions[1], sizeof(descriptions[1]), description, layout->proxy_width, 720);
    struct branch branches[2] = {0};
    bool keep = true;
    unsigned added = 0;
    for (; added < 2; ++added) {
        if (!add_branch(&gst, &branches[added], pipeline, source, descriptions[added])) {
            keep = false;
            break;
        }
    }
    bool raw_changed = keep;
    if (keep) {
        gst.set_property(raw_config, "caps", sensor_caps, NULL);
        void *event = gst.caps_event(sensor_caps);
        if (event)
            gst.push_event(raw_pad, event);
        void *allowed = gst.allowed_caps(raw_pad);
        keep = match_caps(&gst, allowed, "video/x-bayer", layout->raw_width, layout->raw_height);
        if (allowed)
            gst.caps_unref(allowed);
    }
    if (keep) {
        direct_layout = layout;
        prepare_direct_capture(base, (void *)owner, source, pipeline, &gst, branches[0].src_pad);
        keep = direct_capture && direct_source == source && direct_yuv == branches[0].src_pad;
        if (!keep)
            direct_layout = NULL;
    }
    if (!keep && raw_changed) {
        gst.set_property(raw_config, "caps", raw_caps, NULL);
        void *event = gst.caps_event(raw_caps);
        if (event)
            gst.push_event(raw_pad, event);
    }
    gst.caps_unref(sensor_caps);
    if (!keep) {
        for (unsigned i = 2; i != 0; --i)
            branch_cleanup(&gst, pipeline, source, &branches[i - 1]);
        gst.caps_unref(raw_caps);
        gst.unref(raw_config);
        return -EIO;
    }

    pthread_mutex_lock(&graph_lock);
    owned_graph = (struct still_graph){
        .gst = gst, .branch = {branches[0], branches[1]},
        .pipeline = gst.ref(pipeline), .source = gst.ref(source),
        .raw_config = raw_config, .raw_caps = raw_caps, .layout = layout,
    };
    for (unsigned i = 0; i < 2; ++i)
        gst.ref(branches[i].bin);
    pthread_mutex_unlock(&graph_lock);
    return 2;
}

__attribute__((visibility("default"), noinline))
int gst_frwk_update_pipeline_state(void *pipeline, void *context, int state)
{
    typedef int (*stock_fn)(void *, void *, int);
    stock_fn stock = dlsym(RTLD_NEXT, "gst_frwk_update_pipeline_state");
    if (!stock || stock == gst_frwk_update_pipeline_state)
        return 0;
    if (state == 1 && owns_still_graph(pipeline)) {
        atomic_store(&native_direct_ready, false);
        atomic_store(&burst_signal_ready, false);
        atomic_fetch_add(&graph_generation, 1);
        unlink(ML_HEIF_DIRECT_APP);
        int result = stock(pipeline, context, state);
        release_still_graph(pipeline);
        return result;
    }
    uintptr_t base;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (state != 2 || !caller_is(BASE, caller, CAPTURE_READY, &base))
        return stock(pipeline, context, state);
    atomic_store(&native_direct_ready, false);
    atomic_store(&burst_signal_ready, false);
    atomic_fetch_add(&graph_generation, 1);
    unlink(ML_HEIF_DIRECT_APP);
    pthread_mutex_lock(&result_lock);
    direct_layout = NULL;
    direct_capture = NULL;
    observe_until = 0;
    pthread_mutex_unlock(&result_lock);
    bool released = release_still_graph(NULL);
    if (released && direct_selection(NULL))
        setup_still_pads(base, pipeline);
    return stock(pipeline, context, state);
}

__attribute__((visibility("default"), noinline))
int gst_qmmf_context_create_image_stream(void *context, void *jpeg, void *raw, void *main, void *proxy)
{
    typedef int (*stock_fn)(void *, void *, void *, void *, void *);
    typedef uintptr_t (*type_fn)(void);
    static _Atomic(stock_fn) actual;
    static _Atomic(type_fn) pad_type;
    stock_fn stock = atomic_load(&actual);
    if (!stock) {
        void *library = dlopen(SOURCE, RTLD_NOLOAD | RTLD_NOW);
        if (library) {
            stock = dlsym(library, "gst_qmmf_context_create_image_stream");
            type_fn kind = dlsym(library, "qmmfsrc_image_pad_get_type");
            Dl_info location;
            if (!stock || stock == gst_qmmf_context_create_image_stream
                || !dladdr((void *)stock, &location) || !location.dli_fname
                || strcmp(location.dli_fname, SOURCE)
                || (uintptr_t)stock != (uintptr_t)location.dli_fbase + 0x1c550)
                stock = NULL;
            if (stock) {
                atomic_store(&pad_type, kind);
                atomic_store(&actual, stock);
            }
            dlclose(library);
        }
        if (!stock)
            return 0;
    }
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    Dl_info location;
    const struct ml_heif_direct_layout *layout = direct_layout;
    if (!layout || direct_jpeg != jpeg || direct_raw != raw || direct_yuv != main ||
        !dladdr(caller, &location) || !location.dli_fname
        || strcmp(location.dli_fname, SOURCE) || !context || number_at(context, 0x20)
        || !jpeg || !raw || !main || !proxy)
        return stock(context, jpeg, raw, main, proxy);
    uintptr_t origin = (uintptr_t)caller - (uintptr_t)location.dli_fbase;
    if (origin != 0xe124 && origin != 0xe2c8 && origin != 0xe328 && origin != 0xf9c0)
        return stock(context, jpeg, raw, main, proxy);
    type_fn image_type = atomic_load(&pad_type);
    int (*is_type)(void *, uintptr_t) = dlsym(RTLD_DEFAULT, "g_type_check_instance_is_a");
    void (*lock)(void *) = dlsym(RTLD_DEFAULT, "g_mutex_lock");
    void (*unlock)(void *) = dlsym(RTLD_DEFAULT, "g_mutex_unlock");
    void *(*allowed)(void *) = dlsym(RTLD_DEFAULT, "gst_pad_get_allowed_caps");
    struct gst_api format = {
        .caps_size = dlsym(RTLD_DEFAULT, "gst_caps_get_size"),
        .caps_structure = dlsym(RTLD_DEFAULT, "gst_caps_get_structure"),
        .structure_name = dlsym(RTLD_DEFAULT, "gst_structure_get_name"),
        .structure_int = dlsym(RTLD_DEFAULT, "gst_structure_get_int"),
        .caps_unref = dlsym(RTLD_DEFAULT, "gst_mini_object_unref"),
    };
    if (!image_type || !is_type || !lock || !unlock || !allowed || !format.caps_size
        || !format.caps_structure || !format.structure_name || !format.structure_int || !format.caps_unref)
        return stock(context, jpeg, raw, main, proxy);
    uintptr_t tag = image_type();
    if (!tag || !is_type(jpeg, tag) || !is_type(raw, tag) || !is_type(main, tag) || !is_type(proxy, tag))
        return stock(context, jpeg, raw, main, proxy);

    void *caps = allowed(raw);
    bool expected = match_caps(&format, caps, "video/x-bayer", layout->raw_width, layout->raw_height);
    bool original_crop = match_caps(&format, caps, "video/x-bayer", layout->width, layout->height);
    if (caps)
        format.caps_unref(caps);
    unsigned prior_w = number_at(raw, 0x294), prior_h = number_at(raw, 0x298);
    bool changed = (expected || original_crop) && prior_w == layout->width && prior_h == layout->height
        && number_at(raw, 0x2a4) == 16 && number_at(raw, 0x2a0) - 0x1000 < 5
        && number_at(jpeg, 0x294) == layout->width && number_at(jpeg, 0x298) == layout->height
        && number_at(main, 0x294) == layout->width && number_at(main, 0x298) == layout->height
        && number_at(proxy, 0x294) == layout->proxy_width && number_at(proxy, 0x298) == 720;
    if (changed) {
        void *mutex = (unsigned char *)raw + 0x288;
        const uint32_t size[] = {layout->raw_width, layout->raw_height};
        lock(mutex);
        memcpy((unsigned char *)raw + 0x294, size, sizeof(size));
        unlock(mutex);
    }
    unsigned requested_w = number_at(raw, 0x294), requested_h = number_at(raw, 0x298);
    int result = stock(context, jpeg, raw, main, proxy);
    if (result && direct_capture && requested_w == layout->raw_width && requested_h == layout->raw_height) {
        atomic_store(&native_direct_ready, true);
        int fd = open(ML_HEIF_DIRECT_APP, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            dprintf(fd, "%ld %u %u\n", (long)getpid(), layout->width, layout->height);
            close(fd);
        }
    }
    return result;
}

/* The stock single-photo call passes this JPEG name request to the selected
 * volume's DCF manager. Its last field is a wall-clock time_t value. */
struct dcf_request {
    uint32_t media, image, reserved[7];
    uint8_t file, extension, attribute, unused;
    uint64_t wall_seconds;
};
_Static_assert(offsetof(struct dcf_request, wall_seconds) == 0x28, "DCF name ABI");
struct dcf_name {
    char *name;
    uint32_t capacity;
};

static bool known_symbol(const void *symbol, const char *path, uintptr_t offset)
{
    uintptr_t base;
    return symbol && caller_is(path, symbol, offset, &base);
}

#define INTERVAL_AUDIO_LEASE ML_LIVE_RECORD_DIR "/interval-audio"
enum { AUDIO_SUSPEND=0x502001b, AUDIO_RESUME=0x502001c };
typedef int (*audio_set_fn)(void *,unsigned,const void *,int);
static _Atomic(void *) audio_device;
static _Atomic(void *) interval_audio_held;

__attribute__((visibility("default"), noinline))
int cs_audiodev_uni_set(void *device,unsigned command,const void *value,int length)
{
    audio_set_fn stock=dlsym(RTLD_NEXT,"cs_audiodev_uni_set");
    if (!stock || stock==cs_audiodev_uni_set)
        return -ENOSYS;
    if (device && known_symbol((const void *)stock,AUDIO_DEVICE,0x1b4a0)) {
        atomic_store(&audio_device,device);
        if (command==AUDIO_RESUME && atomic_load(&interval_audio_held)==device)
            return 0;
    }
    return stock(device,command,value,length);
}

int ml_interval_audio_sync(int allow_pause)
{
    audio_set_fn set=dlsym(RTLD_NEXT,"cs_audiodev_uni_set");
    unsigned char (*suspended)(void *)=dlsym(RTLD_DEFAULT,"cs_audiodev_get_system_suspend");
    void *device=atomic_load(&audio_device), *held=atomic_load(&interval_audio_held);
    struct stat st;
    bool pause=allow_pause && !lstat(INTERVAL_AUDIO_LEASE,&st) && S_ISREG(st.st_mode) &&
        st.st_uid==geteuid() && (st.st_mode&0777)==0600 && st.st_size==0;
    if ((pause && held==device && held) || (!pause && !held))
        return 0;
    if (!device || !known_symbol((const void *)set,AUDIO_DEVICE,0x1b4a0) ||
        !known_symbol((const void *)suspended,AUDIO_DEVICE,0x1edd0))
        return pause?0:-EAGAIN;
    if (pause && suspended(device))
        return 0;
    atomic_store(&interval_audio_held,pause?device:NULL);
    int result=set(device,pause?AUDIO_SUSPEND:AUDIO_RESUME,NULL,0);
    if (result)
        atomic_store(&interval_audio_held,held);
    return result;
}

typedef int (*imu_start_fn)(void *, void *);
static _Atomic(void *) imu_bus, imu_publish;
static _Atomic bool interval_stop_imu, interval_imu_paused;

__attribute__((visibility("default"), noinline))
int cam_ssc_client_start_gyro_process(void *bus, void *publish)
{
    imu_start_fn start=dlsym(RTLD_NEXT,"cam_ssc_client_start_gyro_process");
    if (!start || start==cam_ssc_client_start_gyro_process)
        return -ENOSYS;
    int result=start(bus,publish);
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if (!result && bus && publish && known_symbol((const void *)start,CAMERA_FRAMEWORK,0x23cd0) &&
        known_symbol(caller,CAMERA_FRAMEWORK,0x1c75c)) {
        atomic_store(&imu_bus,bus);
        atomic_store(&imu_publish,publish);
    }
    return result;
}

/* Do the SSC changes on the camera looper, alongside the stock ISP change. */
__attribute__((visibility("default"), noinline))
int stream_group_mgr_stop_streaming(void *manager)
{
    int (*stop)(void *)=dlsym(RTLD_NEXT,"stream_group_mgr_stop_streaming");
    if (!stop || stop==stream_group_mgr_stop_streaming)
        return -ENOSYS;
    int result=stop(manager);
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if (!result && atomic_load(&interval_stop_imu) && atomic_load(&imu_publish) &&
        known_symbol((const void *)stop,CAMERA_FRAMEWORK,0x15110) && known_symbol(caller,CAMERA_FRAMEWORK,0xbe64)) {
        int (*pause)(void)=dlsym(RTLD_DEFAULT,"cam_ssc_client_stop_gyro_process");
        void **active=dlsym(RTLD_DEFAULT,"camera_gravity_ptr");
        if (known_symbol((const void *)pause,CAMERA_FRAMEWORK,0x24190) &&
            known_symbol(active,CAMERA_FRAMEWORK,0x48040) && *active && !pause())
            atomic_store(&interval_imu_paused,true);
    }
    return result;
}

__attribute__((visibility("default"), noinline))
int stream_group_mgr_start_streaming(void *manager, const void *params, void **group)
{
    int (*start)(void *,const void *,void **)=dlsym(RTLD_NEXT,"stream_group_mgr_start_streaming");
    if (!start || start==stream_group_mgr_start_streaming)
        return -ENOSYS;
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if (atomic_load(&interval_imu_paused) && known_symbol((const void *)start,CAMERA_FRAMEWORK,0x14df0) &&
        known_symbol(caller,CAMERA_FRAMEWORK,0xc3a0)) {
        int result=cam_ssc_client_start_gyro_process(atomic_load(&imu_bus),atomic_load(&imu_publish));
        if (result)
            return result;
        atomic_store(&interval_imu_paused,false);
    }
    return start(manager,params,group);
}

/* `camdev_*_streaming` stops and restarts the native photo graph. The
   controller calls it on the same Binder path as a stock format update. */
static int change_photo_preview(void *device, bool start)
{
    int (*stop)(void *) = dlsym(RTLD_DEFAULT, "camdev_stop_streaming");
    int (*run)(void *, const void *) = dlsym(RTLD_DEFAULT, "camdev_start_streaming");
    int (*state)(void *) = dlsym(RTLD_DEFAULT, "camdev_get_streaming_state");
    if (!device || !known_symbol((const void *)stop, CAMDEV, 0x603b0) ||
        !known_symbol((const void *)run, CAMDEV, 0x5feb0) ||
        !known_symbol((const void *)state, CAMDEV, 0x29e90))
        return -EAGAIN;
    int current=state(device);
    if (start)
        return current==2 ? 0 : run(device, NULL);
    return current==2 ? stop(device) : -EAGAIN;
}

#define INTERVAL_PREVIEW_REQUEST ML_LIVE_RECORD_DIR "/interval-preview"
static pthread_mutex_t interval_preview_lock = PTHREAD_MUTEX_INITIALIZER;
static void *interval_paused_device;

int ml_interval_preview_resume(void)
{
    pthread_mutex_lock(&interval_preview_lock);
    void *dev=interval_paused_device;
    int rc=0;
    if (dev && dev==atomic_load(&photo_device))
        rc=change_photo_preview(dev,true);
    if (!rc)
        interval_paused_device=NULL;
    pthread_mutex_unlock(&interval_preview_lock);
    return rc;
}

int ml_interval_preview_apply(const void *format)
{
    struct {
        uint64_t pid, deadline;
        uint32_t size, aspect;
    } request;
    int fd=open(INTERVAL_PREVIEW_REQUEST,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)
        return errno==ENOENT ? 0 : -errno;
    struct stat info, current;
    bool valid=!fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_uid==geteuid() &&
        (info.st_mode&0777)==0600 && read(fd,&request,sizeof(request))==sizeof(request);
    close(fd);
    uint64_t now=clock_ns(CLOCK_MONOTONIC);
    if(!valid || request.pid!=(uint64_t)getpid() || !now || request.deadline<=now ||
       request.deadline-now>UINT64_C(2000000000) || request.size!=number_at(format,8) ||
       request.aspect!=number_at(format,0) ||
       (access(ML_HEIF_NATIVE_ENABLE,F_OK)==0 && access(ML_HEIF_RAW_OUTPUT,F_OK)!=0) ||
       access(ML_HEIF_NATIVE_STAMP,F_OK)==0 || access(ML_LIVE_ENABLE,F_OK)==0 ||
       lstat(INTERVAL_PREVIEW_REQUEST,&current) || current.st_ino!=info.st_ino ||
       current.st_dev!=info.st_dev)
        return 0;

    pthread_mutex_lock(&interval_preview_lock);
    void *device=atomic_load(&photo_device);
    int rc=-EAGAIN;
    if(device && !interval_paused_device && !unlink(INTERVAL_PREVIEW_REQUEST)) {
        atomic_store(&interval_stop_imu,true);
        rc=change_photo_preview(device,false);
        atomic_store(&interval_stop_imu,false);
        if(!rc)
            interval_paused_device=device;
    }
    pthread_mutex_unlock(&interval_preview_lock);
    return rc;
}

static void *photo_storage_device(void *still)
{
    void *(*current_device)(void *) = dlsym(RTLD_DEFAULT, "cs_storage_manager_get_current_storage_dev");
    unsigned char *mode, *storage;
    uint32_t index;
    if (!still || !read_stock((unsigned char *)still + 0x10, &mode, sizeof(mode)) || !mode ||
        !read_stock(mode + 0x88, &storage, sizeof(storage)) || !storage ||
        !read_stock(storage + 0x90, &index, sizeof(index)) || index >= 4 ||
        !known_symbol((const void *)current_device, CAMERA_COMMON, 0x66020))
        return NULL;
    return current_device(storage);
}

__attribute__((visibility("default"), noinline))
int camdev_stream_ctrl(void *device, const void *params, void *result)
{
    int (*stock)(void *, const void *, void *) = dlsym(RTLD_NEXT, "camdev_stream_ctrl");
    if (!stock || stock == camdev_stream_ctrl)
        return -EIO;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    static const unsigned char liveview[] = {1, 1, 'l', 'i', 'v', 'e', 'v', 'i', 'e', 'w', '0', 0};
    bool primary = device && params && known_symbol(caller, TOPMODE_COMMON, 0x7260c) &&
                   !memcmp(params, liveview, sizeof(liveview));
    int status = stock(device, params, result);
    if (!status && primary)
        atomic_store(&photo_device, device);
    return status;
}

int ml_heif_refresh_preview(const void *format)
{
    struct refresh_request {
        uint64_t pid, deadline;
        uint32_t size, aspect;
    } request;
    int fd = open(ML_HEIF_DIRECT_REFRESH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    struct stat file, current;
    bool valid = !fstat(fd, &file) && S_ISREG(file.st_mode) && file.st_uid == geteuid() &&
                 (file.st_mode & 0777) == 0600 && file.st_size == sizeof(request) &&
                 read(fd, &request, sizeof(request)) == sizeof(request);
    close(fd);
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    if (!valid || request.pid != (uint64_t)getpid() || !now || request.deadline <= now ||
        request.deadline - now > UINT64_C(10000000000) ||
        request.size != number_at(format, 8) || request.aspect != number_at(format, 0) ||
        lstat(ML_HEIF_DIRECT_REFRESH, &current) || file.st_ino != current.st_ino || file.st_dev != current.st_dev)
        return 0;

    int lock = open(ML_HEIF_NATIVE_REBUILD, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (lock < 0)
        return -EAGAIN;
    bool active = flock(lock, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK;
    close(lock);
    if (!active || access(ML_HEIF_NATIVE_STAMP, F_OK) == 0 || unlink(ML_HEIF_DIRECT_REFRESH))
        return -EAGAIN;

    void *device = atomic_load(&photo_device);
    int status = change_photo_preview(device,false);
    return status ? status : change_photo_preview(device,true);
}

/* The normal storage callback sends this pair on the still controller's
 * looper after every write. The direct worker releases its shutter receipt
 * once encoding or error cleanup finishes. */
static struct {
    void *still;
    void *tree;
    void *mode;
    void *source;
    unsigned generation;
    uint64_t deadline;
    uint64_t burst_wall;
    uint64_t catalog_wall;
    unsigned catalog_count;
    void *catalog_device;
    unsigned char *group;
    int (*event)(void *, unsigned, const void *, unsigned);
    int (*publish)(unsigned, const void *, unsigned);
} pending;

typedef void (*storage_shots_fn)(void *, int, uint32_t *);
static struct {
    pthread_mutex_t lock;
    void *device;
    int count;
    int reserved;
} burst_storage = {.lock = PTHREAD_MUTEX_INITIALIZER};

__attribute__((visibility("default"), noinline))
void storage_dev_calc_remain_shots(void *storage, int delta, uint32_t *remaining)
{
    storage_shots_fn stock = dlsym(RTLD_NEXT, "storage_dev_calc_remain_shots");
    if (!stock || stock == storage_dev_calc_remain_shots)
        return;
    stock(storage, delta, remaining);
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (!known_symbol(caller, TOPMODE, 0x1e748))
        return;
    pthread_mutex_lock(&burst_storage.lock);
    if (burst_storage.count && storage == burst_storage.device &&
        delta >= -burst_storage.reserved && delta <= burst_storage.count - burst_storage.reserved)
        burst_storage.reserved += delta;
    pthread_mutex_unlock(&burst_storage.lock);
}

static void settle_burst_storage(void)
{
    pthread_mutex_lock(&burst_storage.lock);
    void *device = burst_storage.device;
    int reserved = burst_storage.reserved;
    burst_storage.device = NULL;
    burst_storage.count = 0;
    burst_storage.reserved = 0;
    pthread_mutex_unlock(&burst_storage.lock);
    void *owners[3];
    if (!reserved || !pending.still || !read_stock(pending.still, owners, sizeof(owners)) ||
        owners[0] != pending.tree || owners[2] != pending.mode ||
        device != photo_storage_device(pending.still))
        return;
    storage_shots_fn stock = dlsym(RTLD_NEXT, "storage_dev_calc_remain_shots");
    if (!known_symbol((const void *)stock, STORAGE, 0x109b0))
        return;
    uint32_t remaining;
    stock(device, -reserved, &remaining);
}

static bool complete_stock_burst(void)
{
    uint64_t drained = 0;
    int fd = open(ML_HEIF_BURST_DRAINED, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    ssize_t length = read(fd, &drained, sizeof(drained));
    close(fd);
    if (length != sizeof(drained) || drained != pending.burst_wall)
        return false;

    unsigned char *group = stock_capture_group();
    if (!group || group != pending.group)
        return false;
    if (stock_capture_idle(group))
        return false;
    void *looper, *finish_timer;
    uint32_t operation;
    unsigned char busy;
    int (*send)(void *, unsigned long, unsigned long, void *) =
        dlsym(RTLD_DEFAULT, "looper_message_send_and_wait");
    if (!known_symbol((const void *)send, DCAM_BASE, 0x57470) ||
        !read_stock(group + 0x250, &looper, sizeof(looper)) || !looper ||
        !read_stock(group + 0x40c, &operation, sizeof(operation)) || operation == 0x16 ||
        !read_stock(group + 0x414, &busy, sizeof(busy)) || busy != 1 ||
        !read_stock(group + 0x448, &finish_timer, sizeof(finish_timer)) || finish_timer)
        return false;

    /* The native final JPEG callback clears its counter and flags, then
     * schedules capture-finished on the stream group's own looper. Here
     * the matching receipt accounts for the last NV21 and Bayer buffers. */
    uint32_t zero = 0;
    struct iovec local[] = {{&zero, 4}, {&zero, 1}, {&zero, 1}};
    struct iovec remote[] = {{group + 0x43c, 4}, {group + 0x420, 1}, {group + 0x414, 1}};
    if (process_vm_writev(getpid(), local, 3, remote, 3, 0) != 6)
        return false;
    unlink(ML_HEIF_BURST_DRAINED);
    return send(looper, 0xc8c, 0, NULL) == 0;
}

static const uint32_t dng_extension = 1;

struct catalog_photo_info {
    uint32_t uuid;
    uint16_t kind;
    unsigned char reserved[0x20 - 6];
    uint32_t thm, thm_size, scr, scr_size, xmp, xmp_size;
    void *exif;
    uint32_t exif_size;
    unsigned char tail[512 - 0x44];
};
_Static_assert(offsetof(struct catalog_photo_info, thm) == 0x20 &&
               offsetof(struct catalog_photo_info, exif) == 0x38 &&
               offsetof(struct catalog_photo_info, exif_size) == 0x40, "photo demux ABI");

static bool burst_photo_path(char path[DCF_NAME_BYTES], const char *parent, unsigned frame);

static bool internal_heic_still(const char *path)
{
    static const char allowed[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-/";
    size_t size = path ? strnlen(path, DCF_NAME_BYTES) : 0;
    if (size < sizeof(INTERNAL_DCIM) + 12 || size >= DCF_NAME_BYTES ||
        strncmp(path, INTERNAL_DCIM "DJI_", sizeof(INTERNAL_DCIM "DJI_") - 1) ||
        strcmp(path + size - 5, ".HEIC") || strspn(path, allowed) != size - 5)
        return false;
    if (strcmp(path + size - 7, "_D.HEIC")) {
        const char *tail = path + size - 11;
        if (strncmp(tail, "_D_0", 4) || strspn(tail + 4, "0123456789") != 2 ||
            !memcmp(tail + 4, "00", 2) || memcmp(tail + 4, "30", 2) > 0)
            return false;
    }
    const char *name = strchr(path + sizeof(INTERNAL_DCIM) - 1, '/');
    return name && !strncmp(name, "/DJI_", 5) && strchr(name + 1, '/') == NULL;
}

/* DCF's media kind is a separate field from the actual file name. Teach the
 * native photo manager to accept an existing HEIC still as media kind 0;
 * the database, disk and callers continue to use the actual HEIC name. */
__attribute__((visibility("default"), noinline))
int DjiEntDCF_MediaTypeGet(const char *path, uint32_t *media)
{
    int (*stock)(const char *, uint32_t *) = dlsym(RTLD_NEXT, "DjiEntDCF_MediaTypeGet");
    if (!stock || stock == DjiEntDCF_MediaTypeGet)
        return -ENOSYS;
    struct stat st;
    if (media && known_symbol((const void *)stock, DCF, 0x2feb0) && internal_heic_still(path)) {
        int result = lstat(path, &st);
        /* Metadata lookup reclassifies a group even after registration.
         * A virtual parent has no inode: require the real first frame. */
        if (result && errno == ENOENT && !strcmp(path + strlen(path) - 7, "_D.HEIC")) {
            char first[DCF_NAME_BYTES];
            if (burst_photo_path(first, path, 1)) result = lstat(first, &st);
        }
        if (!result && S_ISREG(st.st_mode) && st.st_size > 0) {
            *media = 0;
            return 0;
        }
    }
    return stock(path, media);
}

struct photo_publication {
    uint64_t wall, device, inode, size, mtime_ns;
};
_Static_assert(sizeof(struct photo_publication) == 40, "photo publication ABI");

static struct {
    pthread_mutex_t lock;
    struct photo_publication files[30];
    unsigned count;
    void *storage, *handler;
    uint64_t expires;
    bool running;
    char path[DCF_NAME_BYTES];
} catalog = {.lock = PTHREAD_MUTEX_INITIALIZER};

static struct dcf_request dng_name_request(uint64_t wall)
{
    return (struct dcf_request){.image = dng_extension, .file = 1, .extension = 1,
                               .wall_seconds = wall / UINT64_C(1000000000)};
}

static bool same_published_file(const struct photo_publication *file, const struct stat *st)
{
    uint64_t mtime = (uint64_t)st->st_mtim.tv_sec * UINT64_C(1000000000) + st->st_mtim.tv_nsec;
    return S_ISREG(st->st_mode) && file->device == (uint64_t)st->st_dev &&
           file->inode == st->st_ino && file->size == (uint64_t)st->st_size && file->mtime_ns == mtime;
}

struct dcf_subfile_request {
    struct dcf_request name;
    uint8_t type;
    char parent[DCF_NAME_BYTES - 1];
    uint8_t alternate;
};
_Static_assert(offsetof(struct dcf_subfile_request, parent) == 0x31, "DCF subfile name ABI");

static bool burst_photo_path(char path[DCF_NAME_BYTES], const char *parent, unsigned frame)
{
    size_t size = strnlen(parent, DCF_NAME_BYTES);
    if (size < 7 || size + 4 >= DCF_NAME_BYTES || !frame || frame > 30)
        return false;
    const char *suffix = strrchr(parent, '.');
    if (!suffix || (strcmp(suffix, ".DNG") && strcmp(suffix, ".HEIC") && strcmp(suffix, ".JPG")))
        return false;
    return snprintf(path, DCF_NAME_BYTES, "%.*s_%03u%s", (int)(suffix - parent), parent, frame, suffix) == (int)size + 4;
}

/* The group name returned by DCF is a virtual .JPG. Verify it by exact
 * database identity and a real child, not a reverse lookup on a parent that
 * has no inode. Never replace an existing JPG or an unrelated group. */
static bool heic_subfile(void *names, char parent[DCF_NAME_BYTES], char path[DCF_NAME_BYTES], unsigned frame)
{
    size_t len = strnlen(parent, DCF_NAME_BYTES);
    struct stat st;
    if (len < sizeof(INTERNAL_DCIM) || len + 5 >= DCF_NAME_BYTES || strcmp(parent + len - 4, ".JPG") ||
        strncmp(parent, INTERNAL_DCIM, sizeof(INTERNAL_DCIM) - 1) || !lstat(parent, &st) || errno != ENOENT ||
        !burst_photo_path(path, parent, frame) || !lstat(path, &st) || errno != ENOENT)
        return false;
    memcpy(parent + len - 4, ".HEIC", 6);
    if (!internal_heic_still(parent) || !burst_photo_path(path, parent, frame) || !internal_heic_still(path) ||
        lstat(path, &st) || !S_ISREG(st.st_mode) || !st.st_size)
        return false;
    int (*basic)(void *, const char *, void *) = dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_file_basic_info");
    struct catalog_photo_info group = {0}, item = {0};
    return known_symbol((const void *)basic, NAMES, 0xa8c0) &&
           !basic(names, parent, &group) && group.kind == 3 && group.uuid &&
           !basic(names, path, &item) && item.uuid == group.uuid && item.kind == 3;
}

__attribute__((visibility("default"), noinline))
int cam_file_name_manager_get_group_name_by_idx(void *names, uint32_t type, uint32_t index, struct dcf_name *out)
{
    int (*stock)(void *, uint32_t, uint32_t, struct dcf_name *) =
        dlsym(RTLD_NEXT, "cam_file_name_manager_get_group_name_by_idx");
    if (!stock || stock == cam_file_name_manager_get_group_name_by_idx) return -ENOSYS;
    int rc = stock(names, type, index, out);
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (rc || type != 5 || !names || !out || !out->name ||
        !known_symbol((const void *)stock, NAMES, 0x6e60) || !known_symbol(caller, MEDIA_FILE_SERVICE, 0x27a78))
        return rc;
    size_t cap = out->capacity < DCF_NAME_BYTES ? out->capacity : DCF_NAME_BYTES;
    size_t len = strnlen(out->name, cap);
    if (len + 1 >= cap) return rc;
    char parent[DCF_NAME_BYTES], first[DCF_NAME_BYTES];
    memcpy(parent, out->name, len + 1);
    if (heic_subfile(names, parent, first, 1))
        memcpy(out->name, parent, len + 2);
    return rc;
}

/* AC204's album asks for the JPEG representative even for non-JPEG
 * bursts. Only resolve a registered subframe in read-only album queries. */
__attribute__((visibility("default"), noinline))
int cam_file_name_manager_get_subfile_by_no(void *names, uint32_t index, uint32_t frame,
                                           uint32_t extension, struct dcf_name *out)
{
    int (*stock)(void *, uint32_t, uint32_t, uint32_t, struct dcf_name *) =
        dlsym(RTLD_NEXT, "cam_file_name_manager_get_subfile_by_no");
    if (!stock || stock == cam_file_name_manager_get_subfile_by_no)
        return -ENOSYS;
    int result = stock(names, index, frame, extension, out);
    if ((result && result != -1001) || extension > 1 || !names || !frame || frame > 30 ||
        !out || !out->name || !out->capacity || !known_symbol((const void *)stock, NAMES, 0x7ca0))
        return result;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (!known_symbol(caller, MEDIA_FILE_SERVICE, 0x28e4c) &&  /* group */
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x2a1d4) &&  /* subgroup */
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x2ba24))    /* file detail */
        return result;

    int (*group)(void *, uint32_t, uint32_t, struct dcf_name *) =
        dlsym(RTLD_NEXT, "cam_file_name_manager_get_group_name_by_idx");
    int (*summary)(void *, uint32_t, void *) =
        dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_subfile_summary");
    if (!known_symbol((const void *)group, NAMES, 0x6e60) ||
        !known_symbol((const void *)summary, NAMES, 0x7f60))
        return result;
    uint32_t range[8] = {0};
    if (summary(names, index, range) || range[0] < 2 || range[0] > 30 ||
        range[1] != 1 || frame > range[0])
        return result;

    char parent[DCF_NAME_BYTES] = {0}, path[DCF_NAME_BYTES];
    struct dcf_name name = {.name = parent, .capacity = DCF_NAME_BYTES - 1};
    if (group(names, 5, index, &name) || strncmp(parent, INTERNAL_DCIM, sizeof(INTERNAL_DCIM) - 1) ||
        !burst_photo_path(path, parent, frame) || !strcmp(parent + strlen(parent) - 5, ".HEIC"))
        return result;
    size_t size = strlen(path);
    if (size >= out->capacity)
        return result;
    struct stat info;
    memcpy(path + size - 4, ".JPG", 5);
    /* The per-frame selector (ext=0) may succeed with a synthesized JPG
     * name before checking that it exists. Never override a real JPG. */
    if ((!result && strcmp(out->name, path)) || !lstat(path, &info) || errno != ENOENT)
        return result;
    if (!strcmp(parent + strlen(parent) - 4, ".DNG")) {
        memcpy(path + size - 4, ".DNG", 5);
    } else {
        if (size + 1 >= out->capacity || !heic_subfile(names, parent, path, frame))
            return result;
        size++;
    }
    if (lstat(path, &info) || !S_ISREG(info.st_mode) || !info.st_size)
        return result;
    memcpy(out->name, path, size + 1);
    return 0;
}

/* AC204's native photo demuxer fills file metadata and its embedded image
 * record. Keep the image blob and EXIF storage alive until registration ends. */
static int register_photo(void *storage, const char *path, const struct photo_publication *file,
                          const char *parent, unsigned frame, uint32_t *index)
{
    bool heic = internal_heic_still(path);
    int (*read_exif)(const char *, int, void *) = dlsym(RTLD_DEFAULT, "read_exif_info");
    typedef int (*catalog_set)(void *, const char *, const void *);
    void *(*manager)(void *) = dlsym(RTLD_DEFAULT, "storage_dev_get_filename_manager");
    int (*ready)(void *) = dlsym(RTLD_DEFAULT, "is_storage_dev_normal_work");
    int (*parse)(const char *, void *) = dlsym(RTLD_DEFAULT, "cam_demux_photo_file_db_info");
    int (*confirm)(void *, const struct dcf_request *, const char *) =
        dlsym(RTLD_DEFAULT, "cam_file_name_manager_confirm_name_used");
    int (*find)(void *, const char *, uint32_t *) = dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_idx_by_name");
    catalog_set basic = dlsym(RTLD_DEFAULT, "cam_file_name_manager_set_file_basic_info");
    catalog_set image = dlsym(RTLD_DEFAULT, "cam_file_name_manager_set_image_info");
    int (*subgen)(void *, const struct dcf_subfile_request *, struct dcf_name *) =
        dlsym(RTLD_DEFAULT, "cam_file_name_manager_gen_subfile");
    int (*subconfirm)(void *, const struct dcf_subfile_request *, const char *) =
        dlsym(RTLD_DEFAULT, "cam_file_name_manager_confirm_subfile_used");
    int (*subbasic)(void *, const char *, const char *, const void *) =
        dlsym(RTLD_DEFAULT, "cam_fname_mgr_set_subfile_basic_info");
    int (*subimage)(void *, const char *, const char *, const void *) =
        dlsym(RTLD_DEFAULT, "cam_fname_mgr_set_subfile_image_info");
    if (!known_symbol((const void *)manager, STORAGE, 0x3eca0) ||
        !known_symbol((const void *)ready, STORAGE, 0x2b780) ||
        (heic ? !known_symbol((const void *)read_exif, MUXER, 0x2c8f0) :
                !known_symbol((const void *)parse, DEMUX, 0x1f70)) ||
        !known_symbol((const void *)confirm, NAMES, 0x2c60) ||
        !known_symbol((const void *)find, NAMES, 0x7420) ||
        !known_symbol((const void *)basic, NAMES, 0xa330) ||
        !known_symbol((const void *)image, NAMES, 0xab80) ||
        (frame && (!known_symbol((const void *)subgen, NAMES, 0x2f30) ||
                   !known_symbol((const void *)subconfirm, NAMES, 0x31f0) ||
                   !known_symbol((const void *)subbasic, NAMES, 0x11770) ||
                   !known_symbol((const void *)subimage, NAMES, 0x11960))))
        return -ENOSYS;
    void *names = ready(storage) ? manager(storage) : NULL, *method;
    char volume[sizeof("/mnt/media_rw/emulated")];
    if (!names || !read_stock(names, &method, sizeof(method)) || !known_symbol(method, DCF, 0x11300) ||
        !read_stock((const char *)names + 0x270, volume, sizeof(volume)) ||
        memcmp(volume, "/mnt/media_rw/emulated", sizeof(volume)))
        return -ENODEV;

    struct catalog_photo_info info = {0};
    _Alignas(8) unsigned char exif[64] = {0};
    info.exif = exif;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -errno;
    struct stat st;
    int rc = -EINVAL;
    bool valid = !fstat(fd, &st) && same_published_file(file, &st) && file->size <= INT_MAX;
    if (valid && heic) {
        struct ml_heif_preview thumb;
        char fd_path[40];
        snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", fd);
        valid = !ml_heif_find_preview(fd, &thumb) && thumb.tiff_offset && thumb.tiff_size &&
                !read_exif(fd_path, (int)thumb.tiff_offset, exif);
        if (valid) {
            memcpy(exif + 0x24, &thumb.primary_width, sizeof(thumb.primary_width));
            memcpy(exif + 0x28, &thumb.primary_height, sizeof(thumb.primary_height));
            info.thm = info.scr = (uint32_t)thumb.offset;
            info.thm_size = info.scr_size = thumb.size;
            info.exif_size = sizeof(exif);
        }
    } else if (valid) {
        unsigned char thm[2], scr[2];
        valid = !parse(path, &info) && info.thm && info.thm_size > 4 && info.scr_size > 4 &&
                (uint64_t)info.thm + info.thm_size <= info.scr &&
                (uint64_t)info.scr + info.scr_size <= file->size && info.exif_size == sizeof(exif) &&
                pread(fd, thm, sizeof(thm), info.thm) == sizeof(thm) && thm[0] == 0xff && thm[1] == 0xd8 &&
                pread(fd, scr, sizeof(scr), info.scr) == sizeof(scr) && scr[0] == 0xff && scr[1] == 0xd8;
    }
    if (valid && !lstat(path, &st) && same_published_file(file, &st) && ready(storage) && manager(storage) == names) {
        struct dcf_request request = heic ? (struct dcf_request){.file = 1, .extension = 1,
            .wall_seconds = file->wall / UINT64_C(1000000000)} : dng_name_request(file->wall);
        info.uuid = (uint32_t)(file->wall ^ (file->wall >> 32));
        if (!info.uuid)
            info.uuid = 1;
        info.kind = frame ? 3 : 1;
        if (!frame) {
            rc = confirm(names, &request, path);
            if (!rc)
                rc = find(names, path, index);
            if (!rc)
                rc = basic(names, path, &info);
            if (!rc)
                rc = image(names, path, &info.thm);
        } else {
            /* Stock bursts use a virtual group parent and type 13 subfiles. */
            rc = frame == 1 ? confirm(names, &request, parent) : 0;
            if (!rc && frame == 1)
                rc = find(names, parent, index);
            if (!rc && frame == 1)
                rc = basic(names, parent, &info);
            struct dcf_subfile_request sub = {.name = request, .type = 13};
            sub.name.extension = 0;
            memcpy(sub.parent, parent, strlen(parent) + 1);
            char generated[DCF_NAME_BYTES] = {0};
            struct dcf_name output = {.name = generated, .capacity = DCF_NAME_BYTES - 1};
            if (!rc)
                rc = subgen(names, &sub, &output);
            if (!rc && strcmp(generated, path))
                rc = -EINVAL;
            /* DjiEntDCF_SubFileSummaryUpdate understands only the factory
             * photo enum. Only its counter receives a JPG designator; both
             * persistent records below use the verified HEIC filename. */
            if (!rc && heic)
                memcpy(generated + strlen(generated) - 5, ".JPG", 5);
            if (!rc)
                rc = subconfirm(names, &sub, generated);
            if (!rc)
                rc = subbasic(names, parent, path, &info);
            if (!rc)
                rc = subimage(names, parent, path, &info.thm);
        }
    }
    close(fd);
    return rc;
}

/* Stock photo lookups synthesize a JPG path from the DCF stem. Borrow the
 * true HEIC path only when its exact native basic row exists and the JPG
 * does not. Keep deletion, star and all real stock images unchanged. */
__attribute__((visibility("default"), noinline))
int cam_file_name_manager_get_name_by_idx(void *names, uint32_t type, uint32_t index, struct dcf_name *out)
{
    int (*stock)(void *, uint32_t, uint32_t, struct dcf_name *) =
        dlsym(RTLD_NEXT, "cam_file_name_manager_get_name_by_idx");
    if (!stock || stock == cam_file_name_manager_get_name_by_idx)
        return -ENOSYS;
    int rc = stock(names, type, index, out);
    if (rc || (type != 1 && type != 5) || !out || !out->name || !out->capacity ||
        !known_symbol((const void *)stock, NAMES, 0x6b80))
        return rc;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (!known_symbol(caller, MEDIA_FILE_SERVICE, 0x2717c) &&
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x27318) &&
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x29aa4) &&
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x2abb4) &&
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x2af10) &&
        !known_symbol(caller, MEDIA_FILE_SERVICE, 0x2f9fc))
        return rc;
    size_t cap = out->capacity < DCF_NAME_BYTES ? out->capacity : DCF_NAME_BYTES;
    size_t len = strnlen(out->name, cap);
    struct stat st;
    if (len < sizeof(INTERNAL_DCIM) || len + 1 >= cap || strcmp(out->name + len - 4, ".JPG") ||
        strncmp(out->name, INTERNAL_DCIM, sizeof(INTERNAL_DCIM) - 1) ||
        !lstat(out->name, &st) || errno != ENOENT)
        return rc;
    char path[DCF_NAME_BYTES];
    memcpy(path, out->name, len - 4);
    memcpy(path + len - 4, ".HEIC", 6);
    if (!internal_heic_still(path) || lstat(path, &st) || !S_ISREG(st.st_mode) || !st.st_size)
        return rc;
    int (*basic)(void *, const char *, void *) = dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_file_basic_info");
    int (*find)(void *, const char *, uint32_t *) = dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_idx_by_name");
    struct catalog_photo_info info = {0};
    uint32_t found = 0;
    if (known_symbol((const void *)basic, NAMES, 0xa8c0) && known_symbol((const void *)find, NAMES, 0x7420) &&
        !find(names, path, &found) && found == index && !basic(names, path, &info) && info.uuid && info.kind == 1)
        memcpy(out->name, path, len + 2);
    return rc;
}

/* A separate read-only album enum classifies the still before it sends the
 * filename to ImageLoader. For our exact native HEIC record, use the normal
 * photo designator; this is not the rescan or physical extension mapping. */
__attribute__((visibility("default"), noinline))
int cam_fname_mgr_fname_to_ext(void *names, const char *path, uint32_t *extension)
{
    int (*stock)(void *, const char *, uint32_t *) = dlsym(RTLD_NEXT, "cam_fname_mgr_fname_to_ext");
    if (!stock || stock == cam_fname_mgr_fname_to_ext) return -ENOSYS;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    if (names && extension && internal_heic_still(path) && known_symbol((const void *)stock, NAMES, 0x100d0) &&
        (known_symbol(caller, MEDIA_FILE_SERVICE, 0x275d0) ||
         known_symbol(caller, MEDIA_FILE_SERVICE, 0x276c4) ||
         known_symbol(caller, MEDIA_FILE_SERVICE, 0x29470))) {
        int (*basic)(void *, const char *, void *) = dlsym(RTLD_DEFAULT, "cam_file_name_manager_get_file_basic_info");
        struct catalog_photo_info info = {0};
        if (known_symbol((const void *)basic, NAMES, 0xa8c0) && !basic(names, path, &info) && info.uuid &&
            (info.kind == 1 || info.kind == 3)) {
            *extension = 0;
            return 0;
        }
    }
    return stock(names, path, extension);
}

/* Preflight every frame before confirming a virtual parent. A worker can
 * preserve originals without thumbnails on resource exhaustion; such a
 * partial group must not take over the stock album. */
static bool complete_heic_group(void)
{
    char path[DCF_NAME_BYTES];
    struct stat st;
    if (!lstat(catalog.path, &st) || errno != ENOENT) return false;
    for (unsigned i = 0; i < catalog.count; i++) {
        if (!burst_photo_path(path, catalog.path, i + 1) || !internal_heic_still(path)) return false;
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return false;
        struct ml_heif_preview preview;
        bool ok = !fstat(fd, &st) && same_published_file(&catalog.files[i], &st) &&
                  !ml_heif_find_preview(fd, &preview) && preview.tiff_offset && preview.tiff_size;
        close(fd);
        if (!ok) return false;
        memcpy(path + strlen(path) - 5, ".JPG", 5);
        if (!lstat(path, &st) || errno != ENOENT) return false;
    }
    return true;
}

static int register_published_photo(void *handler, void *token, uint64_t delay)
{
    (void)delay;
    uint64_t wall = (uintptr_t)token;
    pthread_mutex_lock(&catalog.lock);
    if (catalog.files[0].wall != wall || catalog.handler != handler || catalog.running) {
        pthread_mutex_unlock(&catalog.lock);
        return -EINVAL;
    }
    uint64_t now = clock_ns(CLOCK_BOOTTIME);
    if (!now || now >= catalog.expires) {
        catalog.files[0].wall = 0;
        pthread_mutex_unlock(&catalog.lock);
        return -ETIMEDOUT;
    }
    catalog.running = true;
    pthread_mutex_unlock(&catalog.lock);

    void *current;
    uint32_t index = 0;
    int rc = -ENODEV;
    bool heic = internal_heic_still(catalog.path);
    bool group = heic && catalog.count > 1;
    if (read_stock((const char *)catalog.storage + 0x1d8, &current, sizeof(current)) && current == handler &&
        (!group || complete_heic_group())) {
        for (unsigned i = 0; i < catalog.count; ++i) {
            unsigned frame = catalog.count == 1 ? 0 : i + 1;
            char subpath[DCF_NAME_BYTES];
            const char *path = catalog.path;
            if (frame) {
                if (!burst_photo_path(subpath, catalog.path, frame)) {
                    rc = -EINVAL;
                    break;
                }
                path = subpath;
            }
            rc = register_photo(catalog.storage, path, &catalog.files[i], catalog.path, frame, &index);
            fprintf(stderr, "MagicAction5: %s catalog result=%d index=%u %s\n", heic ? "HEIC" : "DNG", rc, index, path);
            if (rc)
                break;
        }
    }

    pthread_mutex_lock(&catalog.lock);
    catalog.files[0].wall = 0;
    catalog.running = false;
    pthread_mutex_unlock(&catalog.lock);
    return rc;
}

static bool catalog_busy(uint64_t now, bool heic_only)
{
    pthread_mutex_lock(&catalog.lock);
    bool busy = (catalog.running || (catalog.files[0].wall && now < catalog.expires)) &&
                (!heic_only || internal_heic_still(catalog.path));
    pthread_mutex_unlock(&catalog.lock);
    return busy;
}

static bool read_photo_publications(struct photo_publication *files, unsigned count, uint64_t wall)
{
    if (!wall || !count || count > 30) return false;
    int fd = open(ML_HEIF_PHOTO_PUBLISHED, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    size_t size = count * sizeof(*files);
    struct stat st;
    bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                 (st.st_mode & 0777) == 0600 && st.st_size == (off_t)size &&
                 read(fd, files, size) == (ssize_t)size;
    close(fd);
    for (unsigned i = 0; valid && i < count; ++i)
        valid = files[i].wall == wall;
    return valid;
}

static bool schedule_photo_catalog(void *storage, const struct photo_publication *files,
                                   unsigned count, uint64_t now)
{
    uint64_t wall = files[0].wall;
    void *handler, *looper;
    int (*run)(void *, int (*)(void *, void *, uint64_t), void *, uint64_t) =
        dlsym(RTLD_DEFAULT, "looper_handler_run");
    if (!known_symbol((const void *)run, DCAM_BASE, 0x57960) ||
        !read_stock((const char *)storage + 0x1d8, &handler, sizeof(handler)) || !handler ||
        !read_stock(handler, &looper, sizeof(looper)) || !looper)
        return false;
    pthread_mutex_lock(&catalog.lock);
    if (catalog.running || (catalog.files[0].wall && now < catalog.expires)) {
        pthread_mutex_unlock(&catalog.lock);
        return false;
    }
    pthread_mutex_lock(&result_lock);
    bool current_shot = requested_wall == wall;
    if (current_shot)
        memcpy(catalog.path, shot_path, sizeof(catalog.path));
    pthread_mutex_unlock(&result_lock);
    if (!current_shot) {
        pthread_mutex_unlock(&catalog.lock);
        return false;
    }
    memcpy(catalog.files, files, count * sizeof(*files));
    catalog.count = count;
    catalog.storage = storage;
    catalog.handler = handler;
    catalog.expires = now + UINT64_C(3000000000);
    pthread_mutex_unlock(&catalog.lock);
    if (!run(handler, register_published_photo, (void *)(uintptr_t)wall, 0))
        return true;
    pthread_mutex_lock(&catalog.lock);
    if (!catalog.running && catalog.files[0].wall == wall)
        catalog.files[0].wall = 0;
    pthread_mutex_unlock(&catalog.lock);
    return false;
}

static void queue_published_photo(uint64_t now)
{
    struct photo_publication files[30];
    if (pending.catalog_device && pending.catalog_device == photo_storage_device(pending.still) &&
        read_photo_publications(files, pending.catalog_count, pending.catalog_wall))
        schedule_photo_catalog(pending.catalog_device, files, pending.catalog_count, now);
}

/* The HEIC encoder can release the still controller before it publishes.
 * Wait separately, bound to the one reserved filename, not to its shutter
 * buffer lease. A bare HEIC is not shown as an unplayable album entry. */
struct heic_catalog_wait {
    void *still, *tree, *mode, *storage;
    uint64_t wall, expires;
    struct photo_publication rejected;
    char path[DCF_NAME_BYTES];
};

/* Owned by the still looper, like pending. The timer carries only a wall
 * token so an old callback cannot consume a newer shot's receipt. */
static struct heic_catalog_wait waiting_heic;

static void queue_waiting_heic(uint64_t now)
{
    struct heic_catalog_wait *shot = &waiting_heic;
    if (!shot->wall)
        return;
    pthread_mutex_lock(&result_lock);
    bool current = requested_wall == shot->wall;
    pthread_mutex_unlock(&result_lock);
    void *owners[3];
    if (!now || now >= shot->expires || !current ||
        !read_stock(shot->still, owners, sizeof(owners)) || owners[0] != shot->tree || owners[2] != shot->mode ||
        shot->storage != photo_storage_device(shot->still)) {
        shot->wall = 0;
        return;
    }
    struct photo_publication file;
    if (read_photo_publications(&file, 1, shot->wall) && memcmp(&file, &shot->rejected, sizeof(file))) {
        int fd = open(shot->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            struct stat st;
            struct ml_heif_preview preview;
            int rc = !fstat(fd, &st) && same_published_file(&file, &st) ? ml_heif_find_preview(fd, &preview) : -EINVAL;
            close(fd);
            if (rc) {
                shot->rejected = file;
                fprintf(stderr, "MagicAction5: HEIC catalog waiting for single preview (%d) wall=%llu %s\n",
                        rc, (unsigned long long)shot->wall, shot->path);
            } else if (schedule_photo_catalog(shot->storage, &file, 1, now)) {
                shot->wall = 0;
            }
        }
    }
}

static int64_t await_single_heic(void *token, unsigned removed)
{
    if ((uintptr_t)token != waiting_heic.wall)
        return -1;
    if (removed) {
        waiting_heic.wall = 0;
        return -1;
    }
    queue_waiting_heic(clock_ns(CLOCK_BOOTTIME));
    return waiting_heic.wall ? 250000 : -1;
}

static int64_t finish_direct_capture(void *unused, unsigned removed)
{
    (void)unused;
    bool active = ml_heif_direct_shutter_active();
    if (!removed && pending.burst_wall && !active)
        settle_burst_storage();
    if (removed || !pending.still || !atomic_load(&native_direct_ready) ||
        direct_source != pending.source || pending.generation != atomic_load(&graph_generation))
        goto stop;
    uint64_t now = clock_ns(CLOCK_BOOTTIME);
    if (active && now && (now < pending.deadline || pending.burst_wall))
        return 50000;
    /* Queue the published group before stock completion can return. */
    void *owners[3];
    struct iovec local = {owners, sizeof(owners)}, remote = {pending.still, sizeof(owners)};
    bool owned = now && process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == sizeof(owners) &&
                 owners[0] == pending.tree && owners[2] == pending.mode;
    if (owned && !active) {
        queue_published_photo(now);
        queue_waiting_heic(now);
    }
    if (pending.burst_wall && !active && complete_stock_burst())
        goto stop;
    if (owned) {
        pending.event(pending.tree, 0x08008009, NULL, 0);
        if (atomic_load(&native_direct_ready) && direct_source == pending.source &&
            pending.generation == atomic_load(&graph_generation) &&
            process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == sizeof(owners) &&
            owners[0] == pending.tree && owners[2] == pending.mode) {
            unsigned char *status = (unsigned char *)pending.still + 0x20;
            status[2] = 0;
            pending.publish(0x08020003, status, 7);
        }
    }
stop: {
    int fd = atomic_exchange(&raw_output, -1);
    if (fd >= 0)
        close(fd);
    pending.still = NULL;
    return -1;
}
}

static bool select_photo_path(void *device, uint64_t wall, bool *dng, char path[DCF_NAME_BYTES])
{
    void *(*name_manager)(void *) = dlsym(RTLD_DEFAULT, "storage_dev_get_filename_manager");
    int (*ready)(void *) = dlsym(RTLD_DEFAULT, "is_storage_dev_normal_work");
    int (*generate)(void *, const struct dcf_request *, struct dcf_name *) =
        dlsym(RTLD_DEFAULT, "cam_file_name_manager_gen_name");
    if (!known_symbol((const void *)name_manager, STORAGE, 0x3eca0) ||
        !known_symbol((const void *)ready, STORAGE, 0x2b780) ||
        !known_symbol((const void *)generate, NAMES, 0x29a0))
        return false;
    void *names = device && ready(device) ? name_manager(device) : NULL;
    if (!names || !known_symbol(pointer_at(names, 0), DCF, 0x11300))
        return false;
    char volume[sizeof("/mnt/media_rw/emulated")];
    *dng = *dng && read_stock((const char *)names + 0x270, volume, sizeof(volume)) &&
        !memcmp(volume, "/mnt/media_rw/emulated", sizeof(volume));
    struct dcf_request request = *dng ? dng_name_request(wall) :
        (struct dcf_request){.file = 1, .extension = 1, .wall_seconds = wall / UINT64_C(1000000000)};
    struct dcf_name output = {.name = path, .capacity = DCF_NAME_BYTES - 1};
    if (generate(names, &request, &output))
        return false;

    static const char media_root[] = "/mnt/media_rw/";
    static const char valid[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-/";
    size_t size = strnlen(path, DCF_NAME_BYTES);
    if (size < sizeof(media_root) + 10 || size >= DCF_NAME_BYTES - 1 ||
        strncmp(path, media_root, sizeof(media_root) - 1) || strcmp(path + size - 4, *dng ? ".DNG" : ".JPG") ||
        strspn(path, valid) != size - 4)
        return false;
    char *dcim = strchr(path + sizeof(media_root) - 1, '/');
    if (!dcim || strncmp(dcim, "/DCIM/DJI_", 10) || !strchr(dcim + 10, '/'))
        return false;
    if (*dng)
        return !strncmp(path, INTERNAL_DCIM, sizeof(INTERNAL_DCIM) - 1);
    memcpy(path + size - 4, ".HEIC", sizeof(".HEIC"));
    return true;
}

/* Implemented with the existing Live Photo ring and shutter receipt. */
int ml_live_photo_arm_direct(uint64_t wall);
void ml_live_photo_cancel_direct(uint64_t wall);

static void cancel_shutter(uint64_t wall)
{
    pthread_mutex_lock(&result_lock);
    observe_until = 0;
    pthread_mutex_unlock(&result_lock);
    ml_live_photo_cancel_direct(wall);
    int fd = atomic_exchange(&raw_output, -1);
    if (fd >= 0) {
        close(fd);
        unlink(ML_HEIF_DIRECT_RAW);
    }
    if (ml_heif_direct_shutter_active()) {
        unlink(ML_HEIF_NATIVE_REQUEST);
        unlink(ML_HEIF_DIRECT_METADATA);
        unlink(ML_HEIF_DIRECT_SHUTTER);
        unlink(ML_HEIF_NATIVE_STAMP);
    }
}

static bool publish_burst_plan(const struct ml_heif_burst_plan *plan)
{
    if (mkdir(ML_HEIF_BURST_DIR, 0700))
        return false;
    const char temporary[] = ML_HEIF_BURST_DIR "/plan.tmp";
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    bool ready = false;
    if (fd >= 0) {
        bool written = write(fd, plan, sizeof(*plan)) == sizeof(*plan);
        ready = !close(fd) && written && !link(temporary, ML_HEIF_BURST_PLAN);
        unlink(temporary);
    }
    if (!ready)
        rmdir(ML_HEIF_BURST_DIR);
    return ready;
}

__attribute__((visibility("default"), noinline))
int cs_comm_still_topmode_start_capture(void *still, unsigned use, unsigned count)
{
    typedef int (*stock_fn)(void *, unsigned, unsigned);
    stock_fn stock = dlsym(RTLD_NEXT, "cs_comm_still_topmode_start_capture");
    if (!stock || stock == cs_comm_still_topmode_start_capture)
        return -EIO;
    uintptr_t base;
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    bool raw = false;
    bool direct = direct_selection(&raw);
    if (!atomic_load(&native_direct_ready))
        return !access(ML_HEIF_RAW_OUTPUT, F_OK) ? -EAGAIN : stock(still, use, count);
    if (!direct || !still || !known_symbol((const void *)stock, TOPMODE, 0xc910))
        return -EAGAIN;
    bool ordinary = !use && !count && caller_is(TOPMODE, caller, 0x61220, &base);
    bool timed = !use && count == 1 &&
                 (caller_is(TOPMODE, caller, 0x61fcc, &base) ||
                  caller_is(TOPMODE, caller, 0x625d0, &base) ||
                  caller_is(TOPMODE, caller, 0x62e80, &base));
    if (!ordinary && !timed)
        return -EAGAIN;
    if (pending.still)
        return -EBUSY;
    unsigned char *group = stock_capture_group();
    if (!stock_capture_idle(group))
        return -EBUSY;

    struct ml_heif_burst_plan burst = take_burst_intent();
    if (timed && !burst.wall_ns)
        return -EAGAIN;
    const void *owner = pointer_at((void *)capture_owner, 0);
    const struct ml_heif_direct_layout *layout = direct_layout;
    if (!layout || !owner || pointer_at(owner, 0x38) != direct_source ||
        pointer_at(owner, 0xf8) != direct_jpeg || pointer_at(owner, 0x190) != direct_raw)
        return -EAGAIN;
    void *context = pointer_at(direct_source, 0x130);
    if (!context || number_at(context, 0x20))
        return -EBUSY;
    uint64_t wall = clock_ns(CLOCK_REALTIME);
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    uint64_t boot = clock_ns(CLOCK_BOOTTIME);
    int (*event)(void *, unsigned, const void *, unsigned) = dlsym(RTLD_DEFAULT, "fs_tree_param_on_internal_event");
    int (*publish)(unsigned, const void *, unsigned) = dlsym(RTLD_DEFAULT, "topmode_publish_info");
    void *(*timer)(uint64_t, int64_t (*)(void *, unsigned), void *) = dlsym(RTLD_DEFAULT, "looper_add_timer");
    void (*remove_timer)(void *) = dlsym(RTLD_DEFAULT, "looper_remove_timer");
    if (!wall || !now || !boot ||
        !known_symbol((const void *)timer, "/usr/lib/libdcam_base.so", 0x58410) ||
        !known_symbol((const void *)remove_timer, "/usr/lib/libdcam_base.so", 0x586c0) ||
        !known_symbol((const void *)event, "/usr/lib/libdcam_state_util.so", 0x2120) ||
        !known_symbol((const void *)publish, "/usr/lib/libdcam_topmode_comm.so", 0xbb50))
        return -EIO;
    if (burst.wall_ns && ((burst.storage == 2) != raw || layout->width != burst.width || layout->height != burst.height ||
                          !atomic_load(&burst_signal_ready) || !ml_heif_burst_fits(&burst)))
        return -EAGAIN;
    // A shot whose controller finished before encoding may still have an
    // unread publication. Enqueue it before DCF can reserve another name.
    queue_waiting_heic(boot);
    if (catalog_busy(boot, true))
        return -EBUSY;
    int reserved = ml_heif_request_direct_shutter();
    if (reserved != 1)
        return reserved < 0 ? reserved : -EAGAIN;

    bool dng = raw && !access(ML_HEIF_RAW_OUTPUT, F_OK);
    uint64_t shot_wall = burst.wall_ns ? burst.wall_ns : wall;
    if (dng && catalog_busy(boot, false)) {
        cancel_shutter(wall);
        return -EBUSY;
    }
    void *photo_storage = photo_storage_device(still);
    char path[DCF_NAME_BYTES] = {0};
    if (!select_photo_path(photo_storage, shot_wall, &dng, path) ||
        (access(ML_HEIF_RAW_OUTPUT, F_OK) && ml_live_photo_arm_direct(wall) < 0)) {
        cancel_shutter(wall);
        return -EAGAIN;
    }
    if (raw && !burst.wall_ns) {
        int fd = ml_heif_direct_raw_open(layout);
        if (fd < 0) {
            cancel_shutter(wall);
            return fd;
        }
        raw_layout = layout;
        atomic_store(&raw_output, fd);
    }
    pthread_mutex_lock(&result_lock);
    memcpy(shot_path, path, sizeof(shot_path));
    requested_wall = shot_wall;
    capture_raw = raw;
    observe_until = now + (burst.wall_ns || layout->width > 4000 ?
                           UINT64_C(8000000000) : UINT64_C(2500000000));
    pthread_mutex_unlock(&result_lock);

    pending.still = still;
    pending.tree = pointer_at(still, 0);
    pending.mode = pointer_at(still, 0x10);
    pending.source = direct_source;
    pending.generation = atomic_load(&graph_generation);
    pending.group = group;
    pending.burst_wall = burst.wall_ns;
    bool catalog_on_finish = dng || (burst.wall_ns && internal_heic_still(path));
    pending.catalog_wall = catalog_on_finish ? shot_wall : 0;
    pending.catalog_count = catalog_on_finish ? (burst.wall_ns ? burst.count : 1) : 0;
    pending.catalog_device = catalog_on_finish ? photo_storage : NULL;
    pending.event = event;
    pending.publish = publish;
    pending.deadline = boot + (raw && burst.wall_ns ? UINT64_C(42000000000) : UINT64_C(22000000000));
    void *storage = burst.wall_ns ? photo_storage : NULL;
    void *completion = pending.tree && pending.mode && (!burst.wall_ns || storage) ?
                       timer(50000, finish_direct_capture, NULL) : NULL;
    if (!completion) {
        pending.still = NULL;
        cancel_shutter(wall);
        return -EIO;
    }
    if (burst.wall_ns) {
        if (!publish_burst_plan(&burst)) {
            remove_timer(completion);
            pending.still = NULL;
            cancel_shutter(wall);
            return -EAGAIN;
        }
        int result = -EAGAIN;
        if (!raw || start_bayer(&burst, layout)) {
            // The stock counter is charged by a later topmode event.
            pthread_mutex_lock(&burst_storage.lock);
            burst_storage.device = storage;
            burst_storage.count = burst.count;
            pthread_mutex_unlock(&burst_storage.lock);
            result = stock(still, use, count);
        }
        if (result) {
            ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
            ml_heif_burst_mark(ML_HEIF_BURST_DONE);
            ml_heif_burst_mark(ML_HEIF_BURST_SUBMITTED);
        }
        return result;
    }
    if (!direct_capture(context, direct_jpeg, direct_raw, direct_yuv, NULL, 1, 1, NULL)) {
        remove_timer(completion);
        pending.still = NULL;
        cancel_shutter(wall);
        return -EIO;
    }
    if (!dng && photo_storage && internal_heic_still(path) && access(ML_LIVE_ENABLE, F_OK)) {
        waiting_heic = (struct heic_catalog_wait){
            .still = still, .tree = pending.tree, .mode = pending.mode, .storage = photo_storage,
            .wall = shot_wall, .expires = boot + UINT64_C(35000000000),
        };
        memcpy(waiting_heic.path, path, sizeof(waiting_heic.path));
        timer(250000, await_single_heic, (void *)(uintptr_t)shot_wall);
    }
    return 0;
}
