/* Restore the stock low-rate proxy (the stream the camera plays back) with
 * the profile's official 3D LUT before the native encoder sees it. The stock
 * proxy callback pulls one sample from proxy_yuv_sink, reads its buffer with
 * gst_sample_get_buffer (only for an optional YUV dump) and pushes the sample
 * to proxy_yuv_src. Only that call site is intercepted; main and viewfinder
 * streams never pass here.
 *
 * The proxy encoder never reads pixels through the CPU. libdjicamc2engine
 * imports every frame by the dma-buf fd of its memory (ImportGraphicBuffer
 * -> ImportHandleInfo -> gst_fd_memory_get_fd) and encodes it zero-copy, so
 * a buffer without a dma-buf is ignored (observed: a system-memory copy was
 * pushed for every frame and the low-rate file stayed Log). Two ways work:
 * in place when the camera's fd allows a CPU write mapping, otherwise the
 * sample gets a buffer over our own writable dma-buf from the camera heap.
 * A dma-buf opened read-only cannot be write-mapped at all (EACCES), and the
 * heap exporters here answer DMA_BUF_SYNC with ENOTTY; both ioctls are issued
 * anyway and their results ignored. */
#define _GNU_SOURCE
#include "video_color_state.h"
#include "proxy_restore.h"
#include "lrv_switch.h"
#include "../../../gui/sha256.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#ifndef DMA_BUF_SYNC_RW
#define DMA_BUF_SYNC_RW (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#endif
#ifndef DMA_BUF_SYNC
#define DMA_BUF_SYNC _IOW('Z', 0x58, struct dma_buf_sync)
#endif
/* include/uapi/linux/dma-heap.h: _IOWR('H', 0, struct dma_heap_allocation_data) */
struct heap_allocation { uint64_t len; uint32_t fd, fd_flags, pad; uint64_t heap_flags; };
#define HEAP_ALLOC _IOWR('H', 0, struct heap_allocation)

#define FRWK "/usr/lib/libgst_frwk_base.so"
#define FRWK_SHA "3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6"
#define SAMPLE_CALLER 0x124a4
#define CONTROL ML_LOG_RUNTIME "proxy-restore"
#define STATS ML_LOG_RUNTIME "proxy-stats"
#define BIND_STATE ML_LOG_RUNTIME "proxy-bind"
/* Opt-in for the substitute path; off until the stock encoder is shown to
 * import a dma-buf of ours. */
#define COPY_CONTROL ML_LOG_RUNTIME "proxy-copy"
#define COLOR_DIR "/data/magicaction5/video/color/"
#define EXPORT __attribute__((visibility("default"),noinline))
#define CALLER __builtin_extract_return_addr(__builtin_return_address(0))

/* GstMapInfo of GStreamer 1.20 on aarch64. */
struct map_info {
    void *memory;
    int flags;
    unsigned char *data;
    size_t size, maximum;
    void *reserved[8];
};
/* GStreamer 1.20 GstVideoMeta on aarch64: GstMeta(16), buffer, six uint32,
 * four gsize offsets, four gint strides. Every field is range-checked. */
struct video_meta {
    int type, pad;
    void *info, *buffer;
    uint32_t flags, format, id, width, height, planes;
    uint64_t offset[4];
    int32_t stride[4];
};
/* GstCopyFlags of GStreamer 1. */
enum { COPY_FLAGS = 1, COPY_TIMESTAMPS = 2 };
/* GstFdMemoryFlags of GStreamer 1. */
enum { FD_KEEP_MAPPED = 1, FD_DONT_CLOSE = 4 };

static struct {
    void *(*get_buffer)(void *);
    unsigned (*memories)(void *);
    size_t (*buffer_size)(void *);
    void *(*buffer_new)(void);
    void (*append_memory)(void *, void *);
    int (*copy_into)(void *, void *, int, size_t, size_t);
    void (*set_buffer)(void *, void *);
    void (*unref)(void *);
    int (*memory_map)(void *, struct map_info *, int);
    void (*memory_unmap)(void *, struct map_info *);
    const struct video_meta *(*meta)(void *);
    void *(*add_video_meta)(void *, int, unsigned, unsigned, unsigned, unsigned, const size_t *, const int *);
    const char *(*format_name)(uint32_t);
    void *(*peek_memory)(void *, unsigned);
    void *(*iterate_meta)(void *, void **);
    int (*remove_meta)(void *, void *);
    int (*is_fd_memory)(void *);
    int (*fd_of)(void *);
    void *(*fd_allocator_new)(void);
    void *(*fd_alloc)(void *, int, size_t, int);
    uintptr_t base;
} gs;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static int64_t clock_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* The record framework may be dlopen'ed outside the global scope, where
 * dlsym(RTLD_DEFAULT) cannot see it. Ask the loader for the image instead;
 * the file hash remains the identity check. The FD allocator lives in
 * libgstallocators-1.0, which the camera source plugin loads long after the
 * first gst_sample_get_buffer call, so it is opened explicitly. The outcome
 * is published once. */
static uintptr_t frwk_base;

static int find_frwk(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    if (!info->dlpi_name || strcmp(info->dlpi_name, FRWK))
        return 0;
    frwk_base = info->dlpi_addr;
    return 1;
}

static void publish_bind(const char *outcome)
{
    int fd = open(BIND_STATE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, outcome, strlen(outcome)) < 0)
            (void)0;
        close(fd);
    }
}

static void bind_gstreamer(void)
{
    char actual[65], text[48];
    void *allocators = dlopen("libgstallocators-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    gs.get_buffer = dlsym(RTLD_NEXT, "gst_sample_get_buffer");
    gs.memories = dlsym(RTLD_DEFAULT, "gst_buffer_n_memory");
    gs.buffer_size = dlsym(RTLD_DEFAULT, "gst_buffer_get_size");
    gs.buffer_new = dlsym(RTLD_DEFAULT, "gst_buffer_new");
    gs.append_memory = dlsym(RTLD_DEFAULT, "gst_buffer_append_memory");
    gs.copy_into = dlsym(RTLD_DEFAULT, "gst_buffer_copy_into");
    gs.set_buffer = dlsym(RTLD_DEFAULT, "gst_sample_set_buffer");
    gs.unref = dlsym(RTLD_DEFAULT, "gst_mini_object_unref");
    gs.memory_map = dlsym(RTLD_DEFAULT, "gst_memory_map");
    gs.memory_unmap = dlsym(RTLD_DEFAULT, "gst_memory_unmap");
    gs.meta = dlsym(RTLD_DEFAULT, "gst_buffer_get_video_meta");
    gs.add_video_meta = dlsym(RTLD_DEFAULT, "gst_buffer_add_video_meta_full");
    gs.format_name = dlsym(RTLD_DEFAULT, "gst_video_format_to_string");
    gs.peek_memory = dlsym(RTLD_DEFAULT, "gst_buffer_peek_memory");
    gs.iterate_meta = dlsym(RTLD_DEFAULT, "gst_buffer_iterate_meta");
    gs.remove_meta = dlsym(RTLD_DEFAULT, "gst_buffer_remove_meta");
    gs.is_fd_memory = allocators ? dlsym(allocators, "gst_is_fd_memory") : dlsym(RTLD_DEFAULT, "gst_is_fd_memory");
    gs.fd_of = allocators ? dlsym(allocators, "gst_fd_memory_get_fd") : dlsym(RTLD_DEFAULT, "gst_fd_memory_get_fd");
    gs.fd_allocator_new = allocators ? dlsym(allocators, "gst_fd_allocator_new") : dlsym(RTLD_DEFAULT, "gst_fd_allocator_new");
    gs.fd_alloc = allocators ? dlsym(allocators, "gst_fd_allocator_alloc") : dlsym(RTLD_DEFAULT, "gst_fd_allocator_alloc");
    dl_iterate_phdr(find_frwk, NULL);
    if (!gs.get_buffer || !gs.memories || !gs.buffer_size || !gs.buffer_new || !gs.append_memory || !gs.copy_into ||
        !gs.set_buffer || !gs.unref || !gs.memory_map || !gs.memory_unmap || !gs.meta || !gs.add_video_meta ||
        !gs.format_name || !gs.peek_memory || !gs.iterate_meta || !gs.remove_meta || !gs.is_fd_memory || !gs.fd_of || !gs.fd_allocator_new || !gs.fd_alloc) {
        publish_bind("no gstreamer symbols\n");
        return;
    }
    if (!frwk_base) {
        publish_bind("record framework not loaded yet\n");
        return;
    }
    if (access(FRWK, R_OK) || ac_sha256_file(FRWK, actual) || strcmp(actual, FRWK_SHA)) {
        publish_bind("record framework hash mismatch\n");
        return;
    }
    gs.base = frwk_base;
    snprintf(text, sizeof text, "ok base %llx\n", (unsigned long long)gs.base);
    publish_bind(text);
}

/* ---- tables ---- */
static const struct { const char *name, *sha; } tables[] = {
    [ML_COLOR_DLOG - 1] = { "dlog", "c32f436c3eb43b8496459c86af2b271b04417a14bdf1de470dfb2bed2d5042c3" },
    [ML_COLOR_CLOG2 - 1] = { "clog2", "b0d00713074527890a852543768b030ea55be3f10b8d33017ff68b95826893d6" },
};
static struct { unsigned char *data; struct ml_proxy_lut lut; int state; } loaded[2]; /* 0 unknown, 1 ok, -1 unusable */

static const struct ml_proxy_lut *table(int profile)
{
    unsigned i = profile - 1;
    if ((profile != ML_COLOR_DLOG && profile != ML_COLOR_CLOG2) || loaded[i].state)
        return loaded[i].state > 0 ? &loaded[i].lut : NULL;
    char path[96], sha[65];
    const unsigned header = 40, capacity = header + 65u * 65 * 65 * 3;
    snprintf(path, sizeof path, COLOR_DIR "%s.plf", tables[i].name);
    if (ac_sha256_file(path, sha) || strcmp(sha, tables[i].sha)) {
        loaded[i].state = -1;
        return NULL;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    unsigned char *data = fd >= 0 ? malloc(capacity) : NULL;
    ssize_t n = data ? read(fd, data, capacity) : -1;
    if (fd >= 0)
        close(fd);
    if (!data || n <= (ssize_t)header || memcmp(data, "MA5P", 4) || data[4] != 1 ||
        (unsigned)data[5] * data[5] * data[5] * 3 + header != (unsigned)n) {
        free(data);
        loaded[i].state = -1;
        return NULL;
    }
    loaded[i].data = data;
    loaded[i].lut.edge = data[5];
    loaded[i].lut.rgb = data + header;
    loaded[i].state = 1;
    return &loaded[i].lut;
}

/* ---- workers: the calling streaming thread plus two persistent helpers.
 * A job sequence number keeps helpers from repeating a finished frame. ---- */
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_work = PTHREAD_COND_INITIALIZER, pool_done = PTHREAD_COND_INITIALIZER;
static struct { const struct ml_proxy_lut *lut; uint8_t *y, *uv; size_t ys, uvs; unsigned width, height; } job;
static _Atomic unsigned job_seq, done_count;
static pthread_t helpers[2];
static int helpers_started;

static void *helper(void *index)
{
    unsigned seen = 0, part = (unsigned)(uintptr_t)index + 1;
    for (;;) {
        pthread_mutex_lock(&pool_lock);
        while (atomic_load(&job_seq) == seen)
            pthread_cond_wait(&pool_work, &pool_lock);
        seen = atomic_load(&job_seq);
        struct ml_proxy_lut lut = *job.lut;
        uint8_t *y = job.y, *uv = job.uv;
        size_t ys = job.ys, uvs = job.uvs;
        unsigned width = job.width, rows = job.height / 3 & ~1u, y0 = part * rows;
        unsigned y1 = part == 2 ? job.height : y0 + rows;
        pthread_mutex_unlock(&pool_lock);
        ml_proxy_restore_rows(&lut, y, ys, uv, uvs, width, y0, y1);
        pthread_mutex_lock(&pool_lock);
        atomic_fetch_add(&done_count, 1);
        pthread_cond_broadcast(&pool_done);
        pthread_mutex_unlock(&pool_lock);
    }
    return NULL;
}

static int start_helpers(void)
{
    while (helpers_started < 2)
        if (pthread_create(&helpers[helpers_started], NULL, helper, (void *)(uintptr_t)helpers_started))
            return 0;
        else
            helpers_started++;
    return 1;
}

static int restore_image(const struct ml_proxy_lut *lut, struct map_info *map, const struct video_meta *m)
{
    unsigned width = m->width, height = m->height;
    size_t end = (size_t)m->offset[1] + (size_t)m->stride[1] * (height / 2);
    if (width < 2 || height < 6 || (width | height) & 1 || m->planes != 2 || m->stride[0] < (int32_t)width ||
        m->stride[1] < (int32_t)width || m->offset[1] < m->offset[0] + (uint64_t)m->stride[0] * height || end > map->size)
        return 0;
    uint8_t *y = map->data + m->offset[0], *uv = map->data + m->offset[1];
    size_t ys = m->stride[0], uvs = m->stride[1];
    if (height % 6 == 0 && start_helpers()) {
        pthread_mutex_lock(&pool_lock);
        job.lut = lut; job.y = y; job.uv = uv; job.ys = ys; job.uvs = uvs; job.width = width; job.height = height;
        atomic_store(&done_count, 0);
        atomic_fetch_add(&job_seq, 1);
        pthread_cond_broadcast(&pool_work);
        pthread_mutex_unlock(&pool_lock);
        ml_proxy_restore_rows(lut, y, ys, uv, uvs, width, 0, height / 3);
        pthread_mutex_lock(&pool_lock);
        while (atomic_load(&done_count) != 2)
            pthread_cond_wait(&pool_done, &pool_lock);
        atomic_store(&done_count, 0);
        pthread_mutex_unlock(&pool_lock);
    } else {
        ml_proxy_restore_rows(lut, y, ys, uv, uvs, width, 0, height);
    }
    return 1;
}

/* CPU access to a dma-buf needs the exporter's cache maintenance unless the
 * SoC is IO coherent. The heap exporters here do not implement it (ENOTTY). */
static void dma_sync(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = { .flags = flags };
    (void)ioctl(fd, DMA_BUF_SYNC, &sync);
}

static int restore_mapped(const struct ml_proxy_lut *lut, void *memory, int fd, const struct video_meta *meta)
{
    struct map_info map = {0};
    if (!gs.memory_map(memory, &map, 3))
        return 0;
    int done;
    dma_sync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
    done = map.data && restore_image(lut, &map, meta);
    dma_sync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
    gs.memory_unmap(memory, &map);
    return done;
}

/* ---- our own writable dma-bufs, allocated from the camera heap the same way
 * the camera does (isolated check 2026-12-14: a heap fd opened O_RDWR maps
 * read/write; opened O_RDONLY it maps read-only). A slot is reused only when
 * the encoder has released it, and its layout is rewritten for every frame. ---- */
static const char *const heaps[] = { "qcom,dji_cam", "qcom,system", "system" };
enum { SLOTS = 8 };
struct proxy_slot { int fd; void *allocator, *memory, *buffer; size_t size; };
static struct proxy_slot slot[SLOTS];
static unsigned slot_next;

/* GstMiniObject.refcount follows the 8-byte GType. */
static int references(const void *mini_object)
{
    return *(const int *)((const char *)mini_object + 8);
}

static struct proxy_slot *take_slot(size_t size)
{
    for (unsigned n = 0; n < SLOTS; n++) {
        struct proxy_slot *s = &slot[slot_next++ % SLOTS];
        if (!s->size) {
            struct heap_allocation request = { .len = size, .fd_flags = O_CLOEXEC | O_RDWR };
            int dmabuf = -1;
            for (unsigned h = 0; h < 3 && dmabuf < 0; h++) {
                char path[64];
                snprintf(path, sizeof path, "/dev/dma_heap/%s", heaps[h]);
                int heap_fd = open(path, O_RDWR | O_CLOEXEC);
                if (heap_fd < 0)
                    continue;
                if (ioctl(heap_fd, HEAP_ALLOC, &request) == 0)
                    dmabuf = (int)request.fd;
                close(heap_fd);
            }
            if (dmabuf < 0)
                return NULL;
            void *allocator = gs.fd_allocator_new();
            void *memory = allocator ? gs.fd_alloc(allocator, dmabuf, size, FD_KEEP_MAPPED | FD_DONT_CLOSE) : NULL;
            void *buffer = memory ? gs.buffer_new() : NULL;
            if (!buffer) {
                if (memory) gs.unref(memory);
                if (allocator) gs.unref(allocator);
                close(dmabuf);
                return NULL;
            }
            gs.append_memory(buffer, memory);
            s->fd = dmabuf;
            s->allocator = allocator;
            s->memory = memory;
            s->buffer = buffer;
            s->size = size;
        }
        if (s->size == size && references(s->buffer) == 1)
            return s;
    }
    return NULL;
}

/* Copy the frame into a writable dma-buf of ours, restore it there and put
 * that buffer into the sample. Returns the buffer, or NULL when impossible. */
static void *restore_into_copy(const struct ml_proxy_lut *lut, void *buffer, const struct video_meta *meta, void *sample)
{
    struct proxy_slot *s = take_slot(gs.buffer_size(buffer));
    void *source = gs.peek_memory(buffer, 0);
    if (!s || !source)
        return NULL;
    for (;;) {
        void *state = NULL, *old = gs.iterate_meta(s->buffer, &state);
        if (!old)
            break;
        gs.remove_meta(s->buffer, old);
    }
    if (!gs.add_video_meta(s->buffer, 0, meta->format, meta->width, meta->height, meta->planes, meta->offset, meta->stride))
        return NULL;
    struct map_info from = {0}, to = {0};
    int done = 0;
    int mapped = gs.memory_map(source, &from, 1);
    if (mapped && !from.data)
        gs.memory_unmap(source, &from);
    if (mapped && from.data && gs.memory_map(s->memory, &to, 3) && to.data && from.size <= to.size) {
        dma_sync(s->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
        memcpy(to.data, from.data, from.size);
        done = restore_image(lut, &to, meta);
        dma_sync(s->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
    }
    if (to.data)
        gs.memory_unmap(s->memory, &to);
    if (from.data)
        gs.memory_unmap(source, &from);
    if (!done)
        return NULL;
    gs.copy_into(s->buffer, buffer, COPY_FLAGS | COPY_TIMESTAMPS, 0, 0);
    gs.set_buffer(sample, s->buffer);   /* the sample holds the only other ref */
    return s->buffer;
}
/* ---- one recording at a time; a gap longer than a second starts a new clip ---- */
enum { OFF_BY_SETTING, STOCK_PROFILE, NO_TABLE, ISP_UNCONFIRMED };
static struct {
    int64_t last_ns, stats_ns;
    int profile, reason;
    unsigned frames, in_place, copied, skipped;
    uint64_t total_ns, max_ns;
} clip;

static int marker_not_zero(const char *path)
{
    char value = '0';
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        if (read(fd, &value, 1) != 1)
            value = '0';
        close(fd);
    }
    return value != '0';
}

static int control_enabled(void)
{
    char value = '1';
    int fd = open(CONTROL, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        if (read(fd, &value, 1) != 1)
            value = '1';
        close(fd);
    }
    return value != '0';
}

int ml_proxy_restore_intended(int profile)
{
    return (profile == ML_COLOR_DLOG || profile == ML_COLOR_CLOG2) && control_enabled() && table(profile) != NULL;
}

/* The decision is latched for the whole clip: the menu profile must be the
 * one the main ISP is really applying, exactly as for the main file tags. */
static int decide(int profile)
{
    if (!control_enabled()) { clip.reason = OFF_BY_SETTING; return 0; }
    if (profile != ML_COLOR_DLOG && profile != ML_COLOR_CLOG2) { clip.reason = STOCK_PROFILE; return 0; }
    if (!table(profile)) { clip.reason = NO_TABLE; return 0; }
    int64_t deadline = clock_ns() + 200000000;
    for (;;) {
        uint64_t proof[2];
        int confirmed = 0;
        int fd = open(ML_LOG_APPLIED, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            confirmed = read(fd, proof, sizeof proof) == sizeof proof;
            close(fd);
        }
        if (confirmed && ml_profile_confirmed(proof, profile, ml_color_clock_ms()))
            return profile;
        if (clock_ns() >= deadline) { clip.reason = ISP_UNCONFIRMED; return 0; }
        usleep(2000);
    }
}

static void publish(void)
{
    char text[160];
    int n = snprintf(text, sizeof text, "lrf %d %u %u %u %u %d %llu %llu\n", clip.profile, clip.frames, clip.in_place, clip.copied,
                     clip.skipped, clip.profile ? 0 : clip.reason,
                     (unsigned long long)(clip.frames ? clip.total_ns / clip.frames / 1000 : 0),
                     (unsigned long long)(clip.max_ns / 1000));
    int fd = open(STATS, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, text, (size_t)n) < 0)
            (void)0;
        close(fd);
    }
}

int ml_proxy_restore_active(void)
{
    int64_t last = clip.last_ns;
    return last && clock_ns() - last < 2000000000 ? clip.profile : 0;
}

/* Returns the buffer the stock code should see for this sample. */
static void *restore_sample(void *sample, void *buffer)
{
    int64_t now = clock_ns();
    if (!clip.last_ns || now - clip.last_ns > 1000000000) {
        clip.profile = decide(ml_active_video_color());
        clip.frames = clip.in_place = clip.copied = clip.skipped = 0;
        clip.total_ns = clip.max_ns = 0;
    }
    clip.last_ns = now;
    int64_t started = now;
    if (ml_lrv_hold_sample()) {
        clip.skipped++;                           /* thinned away: never encoded, nothing to restore */
    } else if (clip.profile) {
        const struct ml_proxy_lut *lut = table(clip.profile);
        const struct video_meta *meta = gs.meta(buffer);
        const char *format = meta ? gs.format_name(meta->format) : NULL;
        void *memory = gs.memories(buffer) == 1 ? gs.peek_memory(buffer, 0) : NULL;
        int fd = memory && gs.is_fd_memory(memory) ? gs.fd_of(memory) : -1;
        if (!lut || !format || strcmp(format, "NV12") || fd < 0) {
            clip.skipped++;
        } else if (restore_mapped(lut, memory, fd, meta)) {
            clip.in_place++;
        } else if (!marker_not_zero(COPY_CONTROL)) {
            clip.skipped++;                                   /* camera fd is read-only; substitution not enabled */
        } else {
            void *replacement = restore_into_copy(lut, buffer, meta, sample);
            if (replacement) {
                buffer = replacement;
                clip.copied++;
            } else {
                clip.skipped++;
            }
        }
    }
    clip.frames++;
    uint64_t spent = (uint64_t)(clock_ns() - started);
    clip.total_ns += spent;
    if (spent > clip.max_ns)
        clip.max_ns = spent;
    if (now - clip.stats_ns > 1000000000) {
        clip.stats_ns = now;
        publish();
    }
    return buffer;
}

EXPORT void *gst_sample_get_buffer(void *sample)
{
    pthread_once(&once, bind_gstreamer);
    void *buffer = gs.get_buffer ? gs.get_buffer(sample) : NULL;
    if (buffer && gs.base && (uintptr_t)CALLER - gs.base == SAMPLE_CALLER)
        buffer = restore_sample(sample, buffer);
    return buffer;
}
