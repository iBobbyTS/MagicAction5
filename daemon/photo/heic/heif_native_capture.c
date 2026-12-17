/* AC204: spool the owned ISP still frame after its DMA fence is ready. */
#define _GNU_SOURCE
#include "heif_direct_layout.h"
#include "heif_native_capture.h"
#include "heif_disk_ticket.h"
#include "heif_disk_spool.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

static const char camx[] = "/usr/lib/hw/camera.qcom.so";
static const char native_enable[] = "/data/magicaction5/native-heif.enabled";
enum { JPEG_SLOT = 0x1e27f00, JPEG_THUNK_SLOT = 0x1e28098,
       JPEG_ENTRY = 0x107c180, JPEG_THUNK_ENTRY = 0x107fcd0 };
typedef int (*job_fn)(void *, void *);
static job_fn primary, secondary;
enum { PACK_BYTES = 8 * 1024 * 1024, PACK_BLOCK = 256 * 1024, PACK_LEVEL = 1 };
static _Atomic(void *) pack_context;
static size_t (*compress_block)(void *, void *, size_t, const void *, size_t, int);
static unsigned (*pack_error)(size_t);

static int enabled_file(const char *path)
{
    struct stat st;
    return !lstat(path, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
           (st.st_mode & 0777) == 0600 && !st.st_size;
}

static int prepare_packer(void)
{
    void *library = dlopen("/usr/lib/libzstd.so.1", RTLD_LOCAL | RTLD_NOW);
    if (!library)
        return 0;
    size_t (*estimate)(int) = dlsym(library, "ZSTD_estimateCCtxSize");
    void *(*init)(void *, size_t) = dlsym(library, "ZSTD_initStaticCCtx");
    compress_block = dlsym(library, "ZSTD_compressCCtx");
    pack_error = dlsym(library, "ZSTD_isError");
    if (estimate && init && compress_block && pack_error) {
        size_t bytes = estimate(PACK_LEVEL);
        if (!bytes || bytes > 1024 * 1024)
            goto fail;
        void *workspace = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (workspace == MAP_FAILED)
            goto fail;
        unsigned char *warm = mmap(NULL, 3 * PACK_BLOCK, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (warm != MAP_FAILED) {
            void *context = mlock(workspace, bytes) ? NULL : init(workspace, bytes);
            if (context && !pack_error(compress_block(context, warm + PACK_BLOCK,
                                      2 * PACK_BLOCK, warm, PACK_BLOCK, PACK_LEVEL)))
                atomic_store(&pack_context, context);
            munmap(warm, 3 * PACK_BLOCK);
        }
        if (atomic_load(&pack_context))
            return 1;
        munmap(workspace, bytes);
    }
fail:
    dlclose(library);
    return 0;
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return 0;
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static const char *pack_plane(void *context, unsigned char *out, size_t *used, const unsigned char *pixels,
                              size_t length, uint64_t deadline)
{
    while (length) {
        size_t count = length > PACK_BLOCK ? PACK_BLOCK : length;
        uint64_t now = monotonic_ns();
        if (!now || now >= deadline)
            return "pack timeout";
        if (PACK_BYTES - *used <= 8)
            return "pack capacity";
        size_t written = compress_block(context, out + *used + 8, PACK_BYTES - *used - 8,
                                        pixels, count, PACK_LEVEL);
        if (pack_error(written))
            return "pack capacity";
        uint32_t header[] = {(uint32_t)count, (uint32_t)written};
        memcpy(out + *used, header, sizeof(header));
        *used += sizeof(header) + written;
        pixels += count;
        length -= count;
    }
    return NULL;
}

static const char *pack_image(void *context, unsigned char *packed, const unsigned char *pixels,
                              size_t luma, size_t uv)
{
    uint64_t started = monotonic_ns();
    if (!started)
        return "pack clock";
    size_t used = 4;
    memset(packed, 0, used);
    const char *reason = pack_plane(context, packed, &used, pixels, luma, started + 90000000);
    if (!reason)
        reason = pack_plane(context, packed, &used, pixels + uv, luma / 2, started + 90000000);
    if (!reason && monotonic_ns() >= started + 90000000)
        reason = "pack timeout";
    if (!reason)
        memcpy(packed, "MLZ1", 4);
    int report = open(ML_HEIF_NATIVE_PACK_REPORT,
                      O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (report >= 0) {
        dprintf(report, "bytes=%zu ns=%llu result=%s\n", used,
                (unsigned long long)(monotonic_ns() - started), reason ? reason : "complete");
        close(report);
    }
    return reason;
}

static int read_self(void *destination, uintptr_t source, size_t bytes)
{
    if (!source || (source & 3))
        return 0;
    struct iovec to = {destination, bytes}, from = {(void *)source, bytes};
    return process_vm_readv(getpid(), &to, 1, &from, 1, 0) == (ssize_t)bytes;
}

static unsigned available_memory(void)
{
    FILE *file = fopen("/proc/meminfo", "r");
    if (!file)
        return 0;
    char line[128];
    unsigned available = 0;
    while (fgets(line, sizeof(line), file))
        if (sscanf(line, "MemAvailable: %u kB", &available) == 1)
            break;
    fclose(file);
    return available;
}

static int disk_memory_ready(void)
{
    /* The spool worker and its fixed write buffer were reserved before
       the shutter. This check is for each write, independent of frame size. */
    return available_memory() >= 590000;
}

static int lock_resident_frame(void *output, size_t length)
{
    unsigned char resident[4096];
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size < 4096)
        return 0;
    size_t pages = (length + (size_t)page_size - 1) / (size_t)page_size;
    if (pages > sizeof(resident) || mincore(output, length, resident))
        return 0;
    for (size_t i = 0; i < pages; ++i)
        if (!(resident[i] & 1))
            return 0;
    return mlock(output, length) == 0;
}

static void copy_plane(unsigned char *output, const unsigned char *plane, size_t width,
                       size_t stride, size_t rows)
{
    if (width == stride) {
        memcpy(output, plane, width * rows);
    } else {
        for (size_t row = 0; row < rows; ++row)
            memcpy(output + row * width, plane + row * stride, width);
    }
}

static int open_disk_frame(int reservation, size_t payload)
{
    if (!payload || payload > ML_HEIF_DISK_CAPACITY)
        return -EINVAL;
    int media = ml_heif_open_spool(reservation);
    if (media < 0)
        return media;
    struct statvfs space;
    size_t aligned = (payload + 4095) & ~(size_t)4095;
    int result = fstatvfs(media, &space) ? -errno : 0;
    if (!result && (!space.f_frsize || space.f_bavail < (aligned + space.f_frsize - 1) / space.f_frsize))
        result = -ENOSPC;
    if (result) {
        close(media);
        return result;
    }

    int fd = openat(media, ML_HEIF_DISK_FRAME_NAME,
                    O_WRONLY | O_CREAT | O_EXCL | O_DIRECT | O_NOFOLLOW | O_CLOEXEC, 0600);
    result = fd < 0 ? -errno : fd;
    if (fd >= 0) {
        struct stat info;
        uint64_t mount = ml_heif_disk_mount(fd);
        if (!mount || fstat(fd, &info)) {
            result = -EIO;
        } else {
            /* Record the file even if the write later times out. The service
             * can clean up only this inode, including a partial frame. */
            struct ml_heif_disk_ticket ticket = {
                .magic = ML_HEIF_DISK_MAGIC, .device = info.st_dev, .inode = info.st_ino,
                .capacity = payload, .mount = mount,
            };
            if (pwrite(reservation, &ticket, sizeof(ticket), 0) != sizeof(ticket))
                result = -EIO;
        }
        if (result < 0) {
            close(fd);
            unlinkat(media, ML_HEIF_DISK_FRAME_NAME, 0);
        }
    }
    close(media);
    return result;
}

static const char *copy_image(int out, uintptr_t buffer, const uint32_t fields[10], size_t output_size)
{
    size_t width = fields[0], height = fields[1], stride = fields[8], rows = fields[9];
    int packed = output_size == PACK_BYTES;
    int disk = output_size == sizeof(struct ml_heif_disk_ticket);
    void *context = packed ? atomic_load(&pack_context) : NULL;
    if (!((width == 3648 && height == 2736) || (width == 4000 && height == 2256) ||
          (width == 7296 && (height == 4104 || height == 5472)) ||
          (width == 8000 && height == 4512)) ||
        (packed && (!context || width != 3648 || height != 2736 || stride != width)) ||
        (!packed && !disk && width * height * 3 / 2 != output_size) ||
        fields[2] != 0 || fields[3] != 3 || fields[6] != width || fields[7] != height ||
        stride < width || stride > width + 128 || rows < height || rows > height + 64)
        return "layout";
    size_t uv = stride * rows, length = uv + stride * (height / 2 - 1) + width;
    uint64_t offsets[2], size;
    int source;
    if (!read_self(offsets, buffer + 0x68, sizeof(offsets)) || offsets[0] || offsets[1] != uv ||
        !read_self(&source, buffer + 0x2c, sizeof(source)) || source < 3 ||
        !read_self(&size, buffer + 0x38, sizeof(size)) || size < length ||
        size > 80U * 1024U * 1024U)
        return "descriptor";
    unsigned available = available_memory();
    /* Credit the already resident M reservation only once it is pinned.
       Keep the measured M snapshot floor and the hardware encoder floor. */
    int credit_reservation = width <= 4000 && available >= 735000 &&
                             available + output_size / 1024 >= 760000;
    /* Disk spooling uses the same pinned slice regardless of image size. */
    unsigned floor = disk ? 650000 : 760000;
    if (available < floor && !credit_reservation)
        return "memory";

    struct stat st;
    struct pollfd fence = {.fd = source, .events = POLLIN};
    if (poll(&fence, 1, 0) != 1 || !(fence.revents & POLLIN) ||
        fstat(source, &st) || st.st_size < (off_t)length)
        return "fence";
    int output_fd = -1;
    unsigned char *output = MAP_FAILED;
    uint64_t payload = width * height * 3 / 2;
    if (disk) {
        output_fd = open_disk_frame(out, payload);
        if (output_fd < 0)
            return "disk reservation";
    } else {
        output = mmap(NULL, output_size, PROT_READ | PROT_WRITE, MAP_SHARED, out, 0);
        if (output == MAP_FAILED)
            return "reserve mapping";
    }
    if (!disk && available < 760000) {
        if (!lock_resident_frame(output, output_size)) {
            munmap(output, output_size);
            return "reserve residency";
        }
        if (available_memory() < 735000) {
            munmap(output, output_size);
            return "memory";
        }
    }
    const unsigned char *pixels = mmap(NULL, length, PROT_READ, MAP_SHARED, source, 0);
    if (pixels == MAP_FAILED) {
        if (disk)
            close(output_fd);
        else
            munmap(output, output_size);
        return "mapping";
    }
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    const char *reason = "dma sync";
    if (ioctl(source, DMA_BUF_IOCTL_SYNC, &sync) == 0) {
        if (disk)
            reason = ml_heif_disk_spool_write(output_fd, pixels, width, height, stride, uv,
                                              disk_memory_ready);
        else if (packed)
            reason = pack_image(context, output, pixels, width * height, uv);
        else {
            copy_plane(output, pixels, width, stride, height);
            copy_plane(output + width * height, pixels + uv, width, stride, height / 2);
            reason = NULL;
        }
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        if (ioctl(source, DMA_BUF_IOCTL_SYNC, &sync))
            reason = "dma sync";
    }
    munmap((void *)pixels, length);
    if (disk)
        close(output_fd);
    else
        munmap(output, output_size);
    return reason;
}

static void record_rejection(const char *reason)
{
    int fd = open(ML_HEIF_NATIVE_REJECT, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        dprintf(fd, "%s (%u KiB)\n", reason, available_memory());
        close(fd);
    }
}

void ml_heif_reject_direct_frame(const char *reason)
{
    if (ml_heif_direct_shutter_active())
        record_rejection(reason);
}

static int lock_frame_ticket(struct stat *info)
{
    int fd = open(ML_HEIF_NATIVE_REQUEST, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return -errno;
    struct stat current;
    struct statfs fs;
    if (flock(fd, LOCK_EX | LOCK_NB) || fstat(fd, info) || !S_ISREG(info->st_mode) ||
        info->st_uid != 0 || (info->st_mode & 0777) != 0600 || info->st_size <= 0 ||
        (uint64_t)info->st_blocks * 512 < (uint64_t)info->st_size || fstatfs(fd, &fs) ||
        (unsigned long)fs.f_type != 0x01021994UL || lstat(ML_HEIF_NATIVE_REQUEST, &current) ||
        info->st_dev != current.st_dev || info->st_ino != current.st_ino ||
        !access(ML_HEIF_NATIVE_READY, F_OK)) {
        close(fd);
        return -EAGAIN;
    }
    return fd;
}


static unsigned char sample_preview(const unsigned char *source, size_t stride,
                                    size_t x, size_t y, size_t step)
{
    const unsigned char *p = source + y * stride + x * step;
    return (p[0] + p[step] + p[stride] + p[stride + step] + 2) / 4;
}

/* Stage only the reduced still while the ISP buffer is borrowed. Encoding
 * runs in the photo service after the buffer has been returned. */
static void stage_dng_preview(int source, const struct ml_heif_direct_frame *frame,
                              size_t stride, size_t offset, size_t length,
                              uint32_t preview_width, const char *temporary, const char *ready_path)
{
    const uint32_t preview_height = 720;
    const size_t luma = preview_width * preview_height;
    const size_t size = sizeof(*frame) + luma * 3 / 2;
    int dest = open(temporary,
                    O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dest < 0)
        return;
    unsigned char *output = MAP_FAILED;
    const unsigned char *pixels = MAP_FAILED;
    bool ready = false;
    if (ftruncate(dest, size))
        goto done;
    output = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dest, 0);
    pixels = mmap(NULL, length, PROT_READ, MAP_SHARED, source, 0);
    if (output == MAP_FAILED || pixels == MAP_FAILED)
        goto done;
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    if (ioctl(source, DMA_BUF_IOCTL_SYNC, &sync))
        goto done;
    const struct ml_heif_direct_frame header = {frame->timestamp_ns, preview_width, preview_height};
    memcpy(output, &header, sizeof(header));
    unsigned char *yuv = output + sizeof(header);
    for (size_t y = 0; y < preview_height; ++y)
        for (size_t x = 0; x < preview_width; ++x)
            yuv[y * preview_width + x] = sample_preview(pixels, stride,
                x * frame->width / preview_width, y * frame->height / preview_height, 1);
    for (size_t y = 0; y < preview_height / 2; ++y)
        for (size_t x = 0; x < preview_width / 2; ++x) {
            size_t sx = x * frame->width / preview_width, sy = y * frame->height / preview_height;
            size_t at = luma + y * preview_width + 2 * x;
            yuv[at] = sample_preview(pixels + offset, stride, sx, sy, 2);
            yuv[at + 1] = sample_preview(pixels + offset + 1, stride, sx, sy, 2);
        }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ready = ioctl(source, DMA_BUF_IOCTL_SYNC, &sync) == 0;

done:
    if (pixels != MAP_FAILED)
        munmap((void *)pixels, length);
    if (output != MAP_FAILED)
        munmap(output, size);
    close(dest);
    if (ready)
        (void)link(temporary, ready_path);
    unlink(temporary);
}

void ml_heif_stage_burst_preview(int source, const struct ml_heif_direct_frame *frame,
                                uint32_t stride, uint32_t chroma_offset)
{
    const struct ml_heif_direct_layout *layout = ml_heif_direct_layout(frame->width, frame->height);
    if (!layout || !frame->timestamp_ns || stride != layout->stride ||
        chroma_offset != stride * layout->y_rows || !disk_memory_ready())
        return;
    size_t backing = chroma_offset + (size_t)stride * layout->uv_rows;
    struct stat info;
    struct pollfd fence = {.fd = source, .events = POLLIN};
    if (source < 3 || fstat(source, &info) || info.st_size < (off_t)backing ||
        info.st_size > 80U * 1024U * 1024U || poll(&fence, 1, 0) != 1 || !(fence.revents & POLLIN))
        return;
    char temporary[96], ready[96];
    snprintf(temporary, sizeof(temporary), ML_HEIF_NATIVE_DIR "burst/preview-%llu.tmp",
             (unsigned long long)frame->timestamp_ns);
    snprintf(ready, sizeof(ready), ML_HEIF_NATIVE_DIR "burst/preview-%llu.nv21",
             (unsigned long long)frame->timestamp_ns);
    size_t length = chroma_offset + (size_t)stride * (frame->height / 2 - 1) + frame->width;
    stage_dng_preview(source, frame, stride, chroma_offset, length, layout->proxy_width, temporary, ready);
}

__attribute__((visibility("default")))
int ml_heif_stage_direct_frame(int source, const struct ml_heif_direct_frame *frame,
                              uint32_t stride, uint32_t chroma_offset)
{
    if (!frame || !frame->timestamp_ns || !ml_heif_direct_shutter_active())
        return -EINVAL;
    size_t width = frame->width, height = frame->height;
    const struct ml_heif_direct_layout *layout = ml_heif_direct_layout(width, height);
    if (!layout || stride != layout->stride || chroma_offset != stride * layout->y_rows)
        return -EINVAL;
    size_t backing = chroma_offset + stride * layout->uv_rows;
    size_t payload = width * height * 3 / 2;
    size_t length = chroma_offset + stride * (height / 2 - 1) + width;
    struct stat source_info, info;
    struct pollfd fence = {.fd = source, .events = POLLIN};
    if (source < 3 || fstat(source, &source_info) || source_info.st_size < (off_t)backing ||
        source_info.st_size > 80U * 1024U * 1024U ||
        poll(&fence, 1, 0) != 1 || !(fence.revents & POLLIN) || !disk_memory_ready())
        return -EAGAIN;

    int ticket = lock_frame_ticket(&info);
    if (ticket < 0)
        return ticket;
    /* The app reserves the Bayer spool before requesting the matching YUV.
     * Paired DNGs also need the reduced frame, but unlike RAW-only their
     * full NV21 must still go to the HEIC encoder. */
    bool raw_only = !access(ML_HEIF_RAW_OUTPUT, F_OK);
    if (raw_only || !access(ML_HEIF_DIRECT_RAW, F_OK))
        stage_dng_preview(source, frame, stride, chroma_offset, length, layout->proxy_width,
                          ML_HEIF_DNG_PREVIEW_TEMP, ML_HEIF_DNG_PREVIEW);
    if (raw_only)
        return ticket;
    int out = info.st_size == sizeof(struct ml_heif_disk_ticket) ?
              open_disk_frame(ticket, payload) : -EINVAL;
    if (out < 0) {
        close(ticket);
        return out;
    }
    unsigned char *pixels = mmap(NULL, length, PROT_READ, MAP_SHARED, source, 0);
    const char *failure = "mapping";
    if (pixels != MAP_FAILED) {
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        failure = "dma sync";
        if (!ioctl(source, DMA_BUF_IOCTL_SYNC, &sync)) {
            failure = ml_heif_disk_spool_write(out, pixels, width, height, stride, chroma_offset,
                                               disk_memory_ready);
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            if (ioctl(source, DMA_BUF_IOCTL_SYNC, &sync))
                failure = "dma sync";
        }
        munmap(pixels, length);
    }
    close(out);
    if (!failure)
        return ticket;
    record_rejection(failure);
    close(ticket);
    return -EIO;
}

__attribute__((visibility("default")))
int ml_heif_publish_direct_frame(int ticket, const struct ml_heif_direct_frame *frame)
{
    int result = -EIO;
    struct stat current, reserved;
    if (!ml_heif_direct_shutter_active() || fstat(ticket, &reserved) ||
        lstat(ML_HEIF_NATIVE_REQUEST, &current) || reserved.st_dev != current.st_dev ||
        reserved.st_ino != current.st_ino) {
        close(ticket);
        return -EAGAIN;
    }
    int receipt = open(ML_HEIF_DIRECT_FRAME, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (receipt >= 0) {
        ssize_t written = write(receipt, frame, sizeof(*frame));
        close(receipt);
        if (written == sizeof(*frame) && !link(ML_HEIF_NATIVE_REQUEST, ML_HEIF_NATIVE_READY))
            result = 0;
        else
            unlink(ML_HEIF_DIRECT_FRAME);
    }
    close(ticket);
    return result;
}

static void export_frame(const void *request)
{
    if (access(ML_HEIF_NATIVE_REQUEST, F_OK) || !enabled_file(native_enable) ||
        access(ML_HEIF_NATIVE_READY, F_OK) == 0 || ml_heif_direct_shutter_active())
        return;
    uintptr_t context[2], input;
    uint32_t sequence, ports;
    if (!read_self(context, (uintptr_t)request, sizeof(context)) ||
        !read_self(&sequence, context[0] + 0x10120, sizeof(sequence)) || sequence != 1 ||
        !read_self(&ports, context[1] + 4, sizeof(ports)) || ports < 1 || ports > 4 ||
        !read_self(&input, context[1] + 0x10, sizeof(input)) || !input)
        return;

    struct stat st;
    int out = lock_frame_ticket(&st);
    if (out < 0)
        return;
    for (unsigned i = 0; i < ports; i++) {
        uintptr_t record = input + i * 0x48, buffer;
        uint32_t port, status, fields[10];
        if (!read_self(&port, record, sizeof(port)) || port != 0 ||
            !read_self(&buffer, record + 8, sizeof(buffer)) || !buffer ||
            !read_self(&status, buffer + 0x228, sizeof(status)) || status != 1 ||
            !read_self(fields, buffer + 0xa8, sizeof(fields)))
            continue;
        const char *reason = copy_image(out, buffer, fields, (size_t)st.st_size);
        if (!reason)
            (void)link(ML_HEIF_NATIVE_REQUEST, ML_HEIF_NATIVE_READY);
        else
            record_rejection(reason);
        break;
    }
    close(out);
}

static int run_primary(void *node, void *request)
{
    export_frame(request);
    return primary(node, request);
}

static int run_secondary(void *node, void *request)
{
    export_frame(request);
    return secondary(node, request);
}

static int find_module(struct dl_phdr_info *info, size_t size, void *result)
{
    (void)size;
    if (!info->dlpi_name || strcmp(info->dlpi_name, camx))
        return 0;
    for (unsigned i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type == PT_GNU_RELRO && p->p_vaddr <= JPEG_SLOT &&
            JPEG_THUNK_SLOT + sizeof(job_fn) <= p->p_vaddr + p->p_memsz) {
            *(uintptr_t *)result = info->dlpi_addr;
            return 1;
        }
    }
    return 0;
}

static void write_pid(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        dprintf(fd, "%ld\n", (long)getpid());
        close(fd);
    }
}

static int wait_for_native_enable(void)
{
    if (enabled_file(native_enable))
        return 1;
    int fd = inotify_init1(IN_CLOEXEC);
    if (fd < 0)
        return 0;
    int watch = inotify_add_watch(fd, "/data/magicaction5", IN_CREATE | IN_ATTRIB | IN_MOVED_TO);
    if (watch < 0) {
        close(fd);
        return 0;
    }
    while (!enabled_file(native_enable)) {
        char events[4096];
        ssize_t count = read(fd, events, sizeof(events));
        if (count <= 0 && !(count < 0 && errno == EINTR))
            break;
    }
    close(fd);
    return enabled_file(native_enable);
}

static int install_jpeg_probe(void)
{
    uintptr_t base = 0;
    dl_iterate_phdr(find_module, &base);
    if (!base)
        return 0;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || (page_size & (page_size - 1)))
        return 0;
    _Atomic(job_fn) *a = (_Atomic(job_fn) *)(base + JPEG_SLOT);
    _Atomic(job_fn) *b = (_Atomic(job_fn) *)(base + JPEG_THUNK_SLOT);
    job_fn stock_primary = (job_fn)(base + JPEG_ENTRY);
    job_fn stock_secondary = (job_fn)(base + JPEG_THUNK_ENTRY);
    if (atomic_load(a) != stock_primary || atomic_load(b) != stock_secondary)
        return 0;
    void *first_page = (void *)((uintptr_t)a & ~((uintptr_t)page_size - 1));
    void *last_page = (void *)((uintptr_t)b & ~((uintptr_t)page_size - 1));
    size_t span = (uintptr_t)last_page - (uintptr_t)first_page + (size_t)page_size;
    if (mprotect(first_page, span, PROT_READ | PROT_WRITE))
        return 0;
    primary = stock_primary;
    secondary = stock_secondary;
    atomic_store(a, run_primary);
    atomic_store(b, run_secondary);
    return !mprotect(first_page, span, PROT_READ);
}

static void *install(void *unused)
{
    (void)unused;
    if (!wait_for_native_enable())
        return NULL;
    /* A previous boot or app restart cannot claim readiness for this process. */
    if (mkdir(ML_HEIF_NATIVE_DIR, 0700)) {
        struct stat st;
        if (lstat(ML_HEIF_NATIVE_DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid ||
            (st.st_mode & 0777) != 0700)
            return NULL;
    }
    const struct timespec pause = {.tv_nsec = 100000000};
    void *loaded = NULL;
    for (unsigned i = 0; i < 90 && !loaded; i++) {
        /* Seeing a program header does not establish that the loader has
         * finished relocating its RELRO pages. Wait for a loaded, resolved
         * handle before restoring those pages to read-only. */
        loaded = dlopen(camx, RTLD_NOLOAD | RTLD_NOW);
        if (!loaded)
            nanosleep(&pause, NULL);
    }
    if (!loaded)
        return NULL;
    int installed = install_jpeg_probe();
    dlclose(loaded);
    if (!installed)
        return NULL;
    for (unsigned attempt = 0; available_memory() < 906000 && attempt < 60; ++attempt)
        nanosleep(&pause, NULL);
    if (available_memory() >= 900000 && prepare_packer())
        write_pid(ML_HEIF_NATIVE_PACK_PID);
    if (available_memory() >= 900000 && ml_heif_disk_spool_init())
        write_pid(ML_HEIF_NATIVE_DISK_PID);
    write_pid(ML_HEIF_NATIVE_PID);
    return NULL;
}

__attribute__((constructor))
static void initialize(void)
{
    char executable[64] = {0};
    if (readlink("/proc/self/exe", executable, sizeof(executable) - 1) < 0 ||
        strcmp(executable, "/usr/bin/qmmf-server"))
        return;
    pthread_t task;
    if (!pthread_create(&task, NULL, install, NULL))
        pthread_detach(task);
}
