/* AC204 QMMF still request: keep the native RAW and NV21 outputs. */
#define _GNU_SOURCE
#include "heif_direct_qmmf.h"
#include "heif_burst.h"
#include "heif_native_capture.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define RECORDER "/usr/lib/libqmmf_recorder_service.so"
#define CHI "/usr/lib/hw/com.qti.chi.override.so"
#define CAPTURE "_ZN4qmmf8recorder13CameraContext12CaptureImageENS0_12SnapshotTypeEjRKSt6vectorIN7android8hardware6camera6common4V1_06helper14CameraMetadataESaISA_EERKSt8functionIFvjRNS_12StreamBufferEEE"
#define APPEND "_ZN7android10VectorImpl3addEPKv"
#define RETURN "_ZN4qmmf8recorder13CameraContext24ReturnImageCaptureBufferEji"
#define EXPORTED __attribute__((visibility("default"), noinline))

enum {
    CAMERA_SOURCE_CAPTURE = 0x3de90,
    RECORDER_CAPTURE = 0x50260,
    RECORDER_RETURN = 0x552e0,
    RAW_JPEG_APPEND = 0x505f4,
    RAW_PROXY_APPEND = 0x50618,
    YUV_JPEG_APPEND = 0x5071c,
    YUV_PROXY_APPEND = 0x50734,
    RECORDER_APPEND_SLOT = 0x9cfb8,
    SOURCE_MANAGER = 0x46e20,
    SOURCE_INVOKE = 0x46e10,
    SNAPSHOT_RAW_YUV = 3,
    SNAPSHOT_YUV = 2,
    NV21_BUFFER = 4,
    STREAM_JPEG = 0x21,
    STREAM_RAW16 = 0x20,
    STREAM_FLEX_420 = 0x23,
};

typedef ssize_t (*append_fn)(void *, const void *);
typedef void (*picture_fn)(const void *, const unsigned *, void *);
typedef int (*return_fn)(void *, unsigned, int);
typedef int (*signal_fn)(void *);
typedef int (*trim_fn)(void *);
typedef bool (*stream_active_fn)(void *, void *);

struct native_callback {
    void *storage[2];
    void *manager;
    picture_fn invoke;
};
typedef int (*capture_fn)(void *, unsigned, unsigned, const void *, const struct native_callback *);

struct still_stream {
    uintptr_t object;
    uint32_t size[2], format;
    uint32_t users[3];
    uint32_t allocated;
};

struct camera_stills {
    const struct ml_heif_direct_layout *layout;
    uintptr_t device;
    unsigned id[4]; /* JPEG, RAW, full-size NV21 and proxy. */
    struct still_stream raw, yuv;
};

static _Thread_local const struct camera_stills *submitting;
static _Atomic(const struct ml_heif_direct_layout *) allocating;
static _Atomic(picture_fn) stock_picture;
static pthread_mutex_t shot_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    void *owner;
    struct camera_stills streams;
    return_fn release;
    signal_fn signal;
    void *condition;
    bool inflight, trim_due;
} shot;
static struct {
    struct ml_heif_burst_plan plan;
    struct camera_stills streams;
    void *owner, *condition;
    return_fn release;
    signal_fn signal;
    unsigned submitted, assigned, inflight, completed;
    bool trim_due, return_failed;
} burst_shot;

const struct ml_heif_direct_layout *ml_heif_qmmf_allocation_layout(void)
{
    return atomic_load_explicit(&allocating, memory_order_acquire);
}

static uintptr_t module_base(const void *address, const char *name, uintptr_t offset)
{
    Dl_info info;
    if (!address || !dladdr(address, &info) || !info.dli_fname || strcmp(info.dli_fname, name))
        return 0;
    uintptr_t base = (uintptr_t)info.dli_fbase;
    return !offset || (uintptr_t)address == base + offset ? base : 0;
}

static bool read_memory(uintptr_t address, void *output, size_t length)
{
    if (!address)
        return false;
    struct iovec local = {output, length}, input = {(void *)address, length};
    return process_vm_readv(getpid(), &local, 1, &input, 1, 0) == (ssize_t)length;
}

static uintptr_t pointer_at(uintptr_t object, unsigned offset)
{
    uintptr_t pointer;
    return object && read_memory(object + offset, &pointer, sizeof(pointer)) ? pointer : 0;
}

static unsigned word_at(const void *object, unsigned offset)
{
    unsigned word;
    memcpy(&word, (const unsigned char *)object + offset, sizeof(word));
    return word;
}

static bool read_stills(uintptr_t context, struct camera_stills *stills)
{
    uintptr_t device = pointer_at(context, 8);
    uintptr_t base = module_base((void *)pointer_at(device, 0), ML_HEIF_ADAPTOR, 0x3bbf0);
    uintptr_t camera = pointer_at(device, 0x2a0);
    uintptr_t hal = pointer_at(camera, 0x80);
    if (!base || !camera || hal != camera - 0x10 ||
        !read_memory(context + 0x698, stills->id, sizeof(stills->id)))
        return false;

    uintptr_t config = pointer_at(hal, 0xdefc0);
    unsigned count;
    uintptr_t addresses[8];
    if (!read_memory(config, &count, sizeof(count)) || count < 5 || count > 8 ||
        !read_memory(pointer_at(config, 8), addresses, count * sizeof(addresses[0])))
        return false;

    struct still_stream outputs[4] = {0};
    for (unsigned i = 0; i < count; ++i) {
        unsigned descriptor[6], id;
        uintptr_t stream = addresses[i] - 8;
        if (pointer_at(stream, 0) != base + 0x3c2d0 ||
            !read_memory(addresses[i], descriptor, sizeof(descriptor)) ||
            descriptor[0] || descriptor[4] != 0x20033 ||
            !read_memory(stream + 0xd4, &id, sizeof(id)))
            continue;
        for (unsigned slot = 0; slot < 4; ++slot) {
            if (id != stills->id[slot])
                continue;
            struct still_stream *output = &outputs[slot];
            if (output->object || !id ||
                !read_memory(stream + 0x118, output->users, sizeof(output->users)) ||
                !read_memory(stream + 0x1e8, &output->allocated, sizeof(output->allocated)) ||
                output->allocated > descriptor[5])
                return false;
            output->object = stream;
            output->size[0] = descriptor[1];
            output->size[1] = descriptor[2];
            output->format = descriptor[3];
        }
    }
    const struct ml_heif_direct_layout *layout = ml_heif_direct_layout(outputs[2].size[0], outputs[2].size[1]);
    if (!layout || outputs[0].format != STREAM_JPEG || outputs[1].format != STREAM_RAW16 ||
        outputs[2].format != STREAM_FLEX_420 || outputs[3].format != STREAM_FLEX_420 ||
        outputs[0].size[0] != layout->width || outputs[0].size[1] != layout->height ||
        outputs[1].size[0] != layout->raw_width || outputs[1].size[1] != layout->raw_height ||
        outputs[3].size[0] != layout->proxy_width || outputs[3].size[1] != 720 ||
        pointer_at(hal, 0xdefc0) != config || pointer_at(context, 8) != device)
        return false;
    stills->layout = layout;
    stills->device = device;
    stills->raw = outputs[1];
    stills->yuv = outputs[2];
    return true;
}

static void *snapshot_condition(signal_fn *signal)
{
    void *library = dlopen(CHI, RTLD_NOLOAD | RTLD_NOW);
    if (!library)
        return NULL;
    void *(*extension)(void) = dlsym(library, "_ZN15ExtensionModule11GetInstanceEv");
    *signal = (signal_fn)dlsym(library, "_ZN9Condition6SignalEv");
    uintptr_t base = module_base((void *)extension, CHI, 0);
    uintptr_t usecase = base && module_base((void *)*signal, CHI, 0) == base ?
                        pointer_at((uintptr_t)extension(), 0x108) : 0;
    unsigned id, count;
    uintptr_t condition = 0;
    if (pointer_at(usecase, 0) == base + 0x3c4290 &&
        read_memory(usecase + 0x78, &id, sizeof(id)) && id == 7 &&
        read_memory(usecase + 0x7c7cf80, &count, sizeof(count)) && count && count <= 10) {
        for (unsigned i = 0; i < count; ++i) {
            uintptr_t feature = pointer_at(usecase, 0x7c7cce8 + i * sizeof(uintptr_t));
            if (pointer_at(feature, 0) != base + 0x3c92d0)
                continue;
            if (condition || !pointer_at(feature, 0x454940)) {
                condition = 0;
                break;
            }
            condition = pointer_at(feature, 0x454948);
        }
    }
    dlclose(library);
    return (void *)condition;
}

static bool still_idle(const struct still_stream *still)
{
    return !still->users[0] && !still->users[1] && !still->users[2];
}

static bool allocation_installed(const struct camera_stills *stills)
{
    uintptr_t allocator = pointer_at(stills->yuv.object, 0xc8);
    uintptr_t table = pointer_at(allocator, 0);
    return ml_heif_qmmf_allocator_matches(pointer_at(table, 0x10));
}

static bool trim_stills(void *owner, const struct camera_stills *expected, bool independent)
{
    /* The caller owns a live CameraContext. The adaptor serializes stream
     * removal with this lock. Validate both streams and check the request
     * handler before entering the native per-stream buffer release. */
    void *library = dlopen(ML_HEIF_ADAPTOR, RTLD_NOLOAD | RTLD_NOW);
    if (!library)
        return false;
    trim_fn trim = (trim_fn)dlsym(library, "_ZN4qmmf13cameraadaptor13Camera3Stream8TearDownEv");
    stream_active_fn active = (stream_active_fn)dlsym(
        library, "_ZN4qmmf13cameraadaptor21Camera3RequestHandler14IsStreamActiveERNS0_13Camera3StreamE");
    uintptr_t base = module_base((void *)trim, ML_HEIF_ADAPTOR, 0x21690);
    uintptr_t device = pointer_at((uintptr_t)owner, 8);
    pthread_mutex_t *lock = (void *)(device + 0xe8);
    bool released = false;
    if (base && module_base((void *)active, ML_HEIF_ADAPTOR, 0x1f5b0) == base &&
        device == expected->device && pointer_at(device, 0) == base + 0x3bbf0 &&
        !pthread_mutex_trylock(lock)) {
        struct camera_stills current;
        if (read_stills((uintptr_t)owner, &current) &&
            current.yuv.object == expected->yuv.object && current.raw.object == expected->raw.object &&
            (independent || (still_idle(&current.yuv) && still_idle(&current.raw)))) {
            bool yuv_idle = still_idle(&current.yuv) &&
                            !active((void *)(device + 0x580), (void *)current.yuv.object);
            bool raw_idle = still_idle(&current.raw) &&
                            !active((void *)(device + 0x580), (void *)current.raw.object);
            if (independent || (yuv_idle && raw_idle)) {
                int yuv = yuv_idle && current.yuv.allocated ? trim((void *)current.yuv.object) : 0;
                int raw = raw_idle && current.raw.allocated ? trim((void *)current.raw.object) : 0;
                released = yuv_idle && raw_idle && !yuv && !raw;
            }
        }
        pthread_mutex_unlock(lock);
    }
    dlclose(library);
    return released;
}

static void reclaim_stills(void *owner)
{
    struct camera_stills expected;
    struct ml_heif_burst_plan plan;
    bool active = ml_heif_direct_shutter_active();
    bool grouped = active && ml_heif_burst_plan_read(&plan);
    pthread_mutex_lock(&shot_lock);
    bool current = grouped && burst_shot.owner == owner && burst_shot.plan.wall_ns == plan.wall_ns;
    // L 4:3 can hold a RAW request after the preceding NV21 buffer returned.
    // The stock per-stream guards let either pool be freed independently.
    bool independent = current && plan.storage == 2 && plan.width == 7296 && plan.count == 9 &&
                       !burst_shot.return_failed;
    bool pressure = current && (independent || !burst_shot.inflight) && plan.storage == 2 && plan.width > 4000 &&
                    plan.count >= 6 && ml_heif_burst_memory_available() < 1050000u;
    bool burst = current && (burst_shot.trim_due || pressure);
    bool single = active && !grouped && shot.trim_due && shot.owner == owner;
    if (burst) {
        expected = burst_shot.streams;
        burst_shot.trim_due = false;
    } else if (single) {
        expected = shot.streams;
        shot.trim_due = false;
    }
    pthread_mutex_unlock(&shot_lock);
    if ((burst || single) && !trim_stills(owner, &expected, independent)) {
        pthread_mutex_lock(&shot_lock);
        if (burst && burst_shot.plan.wall_ns == plan.wall_ns && burst_shot.owner == owner &&
            burst_shot.streams.raw.object == expected.raw.object)
            burst_shot.trim_due = true;
        if (single && shot.owner == owner && shot.streams.raw.object == expected.raw.object)
            shot.trim_due = true;
        pthread_mutex_unlock(&shot_lock);
    }
}

EXPORTED ssize_t ml_heif_append(void *vector, const void *value) __asm__(APPEND);
ssize_t ml_heif_append(void *vector, const void *value)
{
    static _Atomic(append_fn) original;
    append_fn append = atomic_load_explicit(&original, memory_order_relaxed);
    if (!append) {
        append = (append_fn)dlsym(RTLD_NEXT, APPEND);
        if (!append || append == ml_heif_append)
            return -ENOSYS;
        atomic_store_explicit(&original, append, memory_order_relaxed);
    }
    if (submitting && value) {
        const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
        uintptr_t base = module_base(caller, RECORDER, 0);
        uintptr_t offset = (uintptr_t)caller - base;
        if (base &&
            (((offset == RAW_JPEG_APPEND || offset == YUV_JPEG_APPEND) &&
              !memcmp(value, &submitting->id[0], sizeof(unsigned))) ||
             ((offset == RAW_PROXY_APPEND || offset == YUV_PROXY_APPEND) &&
              !memcmp(value, &submitting->id[3], sizeof(unsigned)))))
            return 0;
    }
    return append(vector, value);
}

EXPORTED int ml_heif_return(void *owner, unsigned camera, int fd) __asm__(RETURN);
int ml_heif_return(void *owner, unsigned camera, int fd)
{
    static _Atomic(return_fn) original;
    return_fn stock = atomic_load_explicit(&original, memory_order_relaxed);
    if (!stock) {
        stock = (return_fn)dlsym(RTLD_NEXT, RETURN);
        if (!stock || stock == ml_heif_return)
            return -ENOSYS;
        atomic_store_explicit(&original, stock, memory_order_relaxed);
    }
    int result = stock(owner, camera, fd);
    if (!result && camera == 0 && ml_heif_direct_shutter_active())
        reclaim_stills(owner);
    return result;
}

static void receive_picture(const void *closure, const unsigned *index, void *buffer)
{
    pthread_mutex_lock(&shot_lock);
    if (!shot.inflight || !buffer || word_at(buffer, 0xd8) != shot.streams.id[2] || word_at(buffer, 0xd4)) {
        pthread_mutex_unlock(&shot_lock);
        atomic_load(&stock_picture)(closure, index, buffer);
        return;
    }
    const struct ml_heif_direct_layout *layout = shot.streams.layout;
    void *owner = shot.owner;
    return_fn release = shot.release;
    signal_fn signal = shot.signal;
    void *condition = shot.condition;
    pthread_mutex_unlock(&shot_lock);

    uint64_t timestamp;
    memcpy(&timestamp, (unsigned char *)buffer + 0xc8, sizeof(timestamp));
    struct ml_heif_direct_frame frame = {timestamp, layout->width, layout->height};
    int fd = (int)word_at(buffer, 0xe8);
    int ticket = -EINVAL;
    if (word_at(buffer, 0) == NV21_BUFFER && word_at(buffer, 4) == 2 &&
        word_at(buffer, 0x10) == layout->width && word_at(buffer, 0x14) == layout->height &&
        word_at(buffer, 0x20) == layout->stride && !word_at(buffer, 0x18))
        ticket = ml_heif_stage_direct_frame(fd, &frame, word_at(buffer, 8), word_at(buffer, 0x30));
    int returned = release(owner, 0, fd);
    int signalled = returned ? -EIO : signal(condition);

    pthread_mutex_lock(&shot_lock);
    shot.trim_due = !returned && !signalled &&
                    (layout->width > 4000 || !access(ML_HEIF_RAW_OUTPUT, F_OK));
    pthread_mutex_unlock(&shot_lock);
    reclaim_stills(owner);
    if (ticket < 0)
        ml_heif_reject_direct_frame("direct NV21 frame");
    else if (!returned && !signalled) {
        if (ml_heif_publish_direct_frame(ticket, &frame))
            ml_heif_reject_direct_frame("direct NV21 publish");
    } else {
        close(ticket);
        ml_heif_reject_direct_frame("direct NV21 return");
    }
    pthread_mutex_lock(&shot_lock);
    shot.inflight = false;
    atomic_store(&allocating, NULL);
    pthread_mutex_unlock(&shot_lock);
}

static void receive_burst_picture(const void *closure, const unsigned *index, void *buffer)
{
    pthread_mutex_lock(&shot_lock);
    if (!burst_shot.inflight || !buffer || word_at(buffer, 0xd8) != burst_shot.streams.id[2]) {
        pthread_mutex_unlock(&shot_lock);
        atomic_load(&stock_picture)(closure, index, buffer);
        return;
    }
    struct ml_heif_burst_plan plan = burst_shot.plan;
    unsigned order = ++burst_shot.assigned;
    void *owner = burst_shot.owner, *condition = burst_shot.condition;
    return_fn release = burst_shot.release;
    signal_fn signal = burst_shot.signal;
    pthread_mutex_unlock(&shot_lock);

    uint64_t timestamp;
    memcpy(&timestamp, (unsigned char *)buffer + 0xc8, sizeof(timestamp));
    struct ml_heif_direct_frame frame = {timestamp, plan.width, plan.height};
    int fd = (int)word_at(buffer, 0xe8);
    int result = -EINVAL;
    if (!word_at(buffer, 0xd4) && word_at(buffer, 0) == NV21_BUFFER && word_at(buffer, 4) == 2 &&
        word_at(buffer, 0x10) == plan.width && word_at(buffer, 0x14) == plan.height &&
        !word_at(buffer, 0x18)) {
        if (!access(ML_HEIF_RAW_OUTPUT, F_OK)) {
            if (order <= plan.count && access(ML_HEIF_BURST_ABORT, F_OK))
                ml_heif_stage_burst_preview(fd, &frame, word_at(buffer, 8), word_at(buffer, 0x30));
            result = timestamp ? 0 : -EINVAL;
        } else {
            result = ml_heif_burst_stage(fd, &frame, &plan, order, word_at(buffer, 8), word_at(buffer, 0x30));
        }
    }
    int returned = fd < 3 ? -EINVAL : release(owner, 0, fd);
    int signalled = returned ? -EIO : signal(condition);
    if (result || returned || signalled) {
        ml_heif_burst_mark(ML_HEIF_BURST_ABORT);
        char reason[80];
        snprintf(reason, sizeof(reason), "burst NV21 frame %u stage %d return %d signal %d",
                 order, result, returned, signalled);
        ml_heif_reject_direct_frame(reason);
    }

    pthread_mutex_lock(&shot_lock);
    burst_shot.return_failed |= returned || signalled;
    --burst_shot.inflight;
    if (!burst_shot.inflight)
        atomic_store(&allocating, NULL);
    bool done = ++burst_shot.completed == plan.count;
    if (!burst_shot.inflight && !burst_shot.return_failed)
        ml_heif_burst_receipt(ML_HEIF_BURST_DMA_DRAINED, plan.wall_ns, burst_shot.completed);
    bool quiescing = done || (!burst_shot.inflight && !access(ML_HEIF_BURST_ABORT, F_OK));
    if (quiescing && !returned && !signalled && plan.width > 4000)
        burst_shot.trim_due = true;
    pthread_mutex_unlock(&shot_lock);
    if (quiescing || (plan.storage == 2 && plan.width > 4000))
        reclaim_stills(owner);
    if (done)
        ml_heif_burst_mark(ML_HEIF_BURST_DONE);
}

EXPORTED int ml_heif_capture(void *owner, unsigned type, unsigned count,
                             const void *metadata, const struct native_callback *callback) __asm__(CAPTURE);
int ml_heif_capture(void *owner, unsigned type, unsigned count,
                    const void *metadata, const struct native_callback *callback)
{
    capture_fn stock = (capture_fn)dlsym(RTLD_NEXT, CAPTURE);
    if (!stock || stock == ml_heif_capture)
        return -ENOSYS;
    if ((type != SNAPSHOT_RAW_YUV && type != SNAPSHOT_YUV) ||
        count != 1 || submitting || !ml_heif_direct_shutter_active())
        return stock(owner, type, count, metadata, callback);
    struct ml_heif_burst_plan plan = {0};
    bool burst = ml_heif_burst_plan_read(&plan);
    if (!burst && type == SNAPSHOT_YUV)
        return stock(owner, type, count, metadata, callback);
    if (burst && ((plan.storage == 2) != (type == SNAPSHOT_RAW_YUV) ||
                  !access(ML_HEIF_BURST_ABORT, F_OK)))
        return -EAGAIN;

    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    uintptr_t base = module_base(caller, RECORDER, CAMERA_SOURCE_CAPTURE);
    return_fn release = (return_fn)dlsym(RTLD_NEXT, RETURN);
    struct camera_stills stills;
    signal_fn signal = NULL;
    if (!base || module_base((void *)stock, RECORDER, RECORDER_CAPTURE) != base ||
        module_base((void *)release, RECORDER, RECORDER_RETURN) != base ||
        pointer_at(base, RECORDER_APPEND_SLOT) != (uintptr_t)ml_heif_append ||
        pointer_at((uintptr_t)owner, 0) != base + 0x9bf10 || !callback ||
        (uintptr_t)callback->manager != base + SOURCE_MANAGER ||
        (uintptr_t)callback->invoke != base + SOURCE_INVOKE) {
        ml_heif_reject_direct_frame("direct QMMF binding");
        return -EAGAIN;
    }
    if (!read_stills((uintptr_t)owner, &stills) || !allocation_installed(&stills)) {
        ml_heif_reject_direct_frame("direct QMMF streams");
        return -EAGAIN;
    }
    if (!burst && (!still_idle(&stills.yuv) || !still_idle(&stills.raw))) {
        ml_heif_reject_direct_frame("direct QMMF still busy");
        return -EBUSY;
    }
    void *condition = snapshot_condition(&signal);
    if (!condition) {
        ml_heif_reject_direct_frame("direct CHI snapshot");
        return -EAGAIN;
    }

    if (burst) {
        pthread_mutex_lock(&shot_lock);
        bool first = burst_shot.plan.wall_ns != plan.wall_ns;
        if (shot.inflight || (first && (burst_shot.inflight || !still_idle(&stills.yuv))) ||
            (!first && (burst_shot.owner != owner || burst_shot.streams.yuv.object != stills.yuv.object ||
                        burst_shot.condition != condition || burst_shot.submitted >= plan.count ||
                        burst_shot.inflight >= 4))) {
            pthread_mutex_unlock(&shot_lock);
            ml_heif_reject_direct_frame("burst QMMF still busy");
            return -EBUSY;
        }
        if (first) {
            memset(&burst_shot, 0, sizeof(burst_shot));
            burst_shot.plan = plan;
            burst_shot.streams = stills;
            burst_shot.owner = owner;
            burst_shot.condition = condition;
            burst_shot.release = release;
            burst_shot.signal = signal;
        }
        ++burst_shot.submitted;
        ++burst_shot.inflight;
        atomic_store(&stock_picture, callback->invoke);
        atomic_store_explicit(&allocating, stills.layout, memory_order_release);
        pthread_mutex_unlock(&shot_lock);
        struct native_callback wrapped = *callback;
        wrapped.invoke = receive_burst_picture;
        submitting = &stills;
        int result = stock(owner, type, count, metadata, &wrapped);
        submitting = NULL;
        if (result) {
            pthread_mutex_lock(&shot_lock);
            if (--burst_shot.inflight == 0)
                atomic_store(&allocating, NULL);
            pthread_mutex_unlock(&shot_lock);
            ml_heif_reject_direct_frame("burst QMMF request");
        }
        return result;
    }

    pthread_mutex_lock(&shot_lock);
    if (shot.inflight || burst_shot.inflight) {
        pthread_mutex_unlock(&shot_lock);
        return -EBUSY;
    }
    shot.owner = owner;
    shot.streams = stills;
    shot.release = release;
    shot.signal = signal;
    shot.condition = condition;
    shot.inflight = true;
    shot.trim_due = false;
    atomic_store(&stock_picture, callback->invoke);
    atomic_store_explicit(&allocating, stills.layout, memory_order_release);
    pthread_mutex_unlock(&shot_lock);

    if (stills.layout->width > 4000)
        trim_stills(owner, &stills, false);
    struct native_callback wrapped = *callback;
    wrapped.invoke = receive_picture;
    submitting = &stills;
    int result = stock(owner, type, count, metadata, &wrapped);
    submitting = NULL;
    if (result) {
        ml_heif_reject_direct_frame("direct QMMF request");
        pthread_mutex_lock(&shot_lock);
        shot.inflight = false;
        atomic_store(&allocating, NULL);
        pthread_mutex_unlock(&shot_lock);
    }
    return result;
}
