/* A burst uses a bounded tmpfs queue so the ISP never waits for storage or HEVC. */
#define _GNU_SOURCE
#include "heif_burst.h"
#include "heif_direct_layout.h"
#include "heif_raw_blocks.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <time.h>

_Static_assert(sizeof(struct ml_heif_burst_plan) == 32, "HEIC burst plan ABI");

unsigned ml_heif_burst_memory_available(void)
{
    FILE *file = fopen("/proc/meminfo", "re");
    if (!file)
        return 0;
    char line[128];
    unsigned available = 0;
    while (fgets(line, sizeof(line), file))
        if (sscanf(line, "MemAvailable: %u", &available) == 1)
            break;
    fclose(file);
    return available;
}

static bool plan_valid(const struct ml_heif_burst_plan *plan)
{
    return plan->wall_ns && plan->count >= 2 && plan->count <= ML_HEIF_BURST_MAX &&
           plan->interval_ms >= 100 && plan->interval_ms <= 1000 &&
           (plan->storage == 1 || plan->storage == 2) && !plan->reserved &&
           ml_heif_direct_layout(plan->width, plan->height);
}

static bool compact_large_raw(const struct ml_heif_burst_plan *plan)
{
    return plan->width > 4000 && ml_heif_burst_compact_nv21(plan);
}

static unsigned queue_slots(const struct ml_heif_burst_plan *plan)
{
    if (plan->width <= 4000 && plan->count == 30)
        return 20;
    if (compact_large_raw(plan))
        return 2;
    if (plan->width > 4000 && plan->count >= 6)
        return 4;
    return plan->count;
}

static uint64_t frame_bytes(const struct ml_heif_burst_plan *plan)
{
    uint64_t bytes = (uint64_t)plan->width * plan->height * 3 / 2;
    if (compact_large_raw(plan))
        bytes += ((bytes + 1048575) / 1048576) * 8196;
    return (bytes + 4095) & ~UINT64_C(4095);
}

static uint64_t queue_bytes(const struct ml_heif_burst_plan *plan)
{
    return queue_slots(plan) * frame_bytes(plan);
}

static pthread_mutex_t stage_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t queue_space(const struct ml_heif_burst_plan *plan)
{
    // The caller serializes NV21 writers. The spill worker can only reduce
    // this charge by punching out copied pages or unlinking completed files.
    DIR *directory = opendir(ML_HEIF_BURST_DIR);
    if (!directory)
        return 0;
    uint64_t used = 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        const char *name = entry->d_name;
        if (!(name[0] >= '0' && name[0] <= '9' &&
              name[1] >= '0' && name[1] <= '9' && (name[2] == '-' || name[2] == '.')))
            continue;
        struct stat info;
        if (!fstatat(dirfd(directory), name, &info, AT_SYMLINK_NOFOLLOW))
            used += (uint64_t)info.st_blocks * 512;
        else if (errno != ENOENT) {
            closedir(directory);
            return 0;
        }
    }
    closedir(directory);
    uint64_t capacity = queue_bytes(plan);
    return used < capacity ? capacity - used : 0;
}

static unsigned headroom_kib(const struct ml_heif_burst_plan *plan)
{
    if (compact_large_raw(plan)) {
        uint64_t bytes = (uint64_t)plan->width * plan->height * 3 / 2;
        uint64_t aligned_frame = (bytes + 4095) & ~UINT64_C(4095);
        // Keep the verified short-burst admission budget. The spill reduces
        // the capture peak without requiring more free RAM before the shutter.
        if (plan->count == 3)
            return 1015000u + 3 * (aligned_frame / 1024);
        uint64_t previous_queue = 4 * aligned_frame;
        // The shorter queue removes two uncompressed frame slots. Count the
        // largest packed slots and the encoder's bounded working buffers.
        unsigned saved = (previous_queue - queue_bytes(plan)) / 1024;
        unsigned available = (plan->count == 9 ? 1470000u : 1400000u) - saved + 8192;
        if (plan->count == 9 && plan->width == 7296 && available < 1410000u)
            return 1410000u;  // Reserve for the heavier Bayer backlog after per-stream reclaim.
        return available;
    }
    if (ml_heif_burst_compact_nv21(plan))
        return 1250000u;
    return (plan->width > 4000 ? 1015000u : 950000u) + (queue_bytes(plan) + 1023) / 1024;
}

bool ml_heif_burst_fits(const struct ml_heif_burst_plan *plan)
{
    if (!plan_valid(plan))
        return false;
    /* The encoder drains this queue during capture. Keep enough system RAM
     * for the full queue before starting, plus the runtime write ceiling. */
    struct statvfs space;
    uint64_t storage_bytes = 64 * 1024 * 1024;
    if (plan->storage == 2)
        storage_bytes += (uint64_t)plan->width * plan->height * 4 * plan->count;
    if ((plan->width > 4000 && plan->count == 9) || ml_heif_burst_compact_nv21(plan))
        storage_bytes += frame_bytes(plan) * plan->count;
    if ((plan->storage == 2 || (plan->width > 4000 && plan->count == 9)) &&
        (statvfs(ML_HEIF_PHOTO_SPOOL, &space) ||
         (uint64_t)space.f_bavail * space.f_frsize < storage_bytes))
        return false;
    return ml_heif_burst_memory_available() >= headroom_kib(plan) &&
           !statvfs(ML_HEIF_NATIVE_DIR, &space) &&
           (uint64_t)space.f_bavail * space.f_frsize >= queue_bytes(plan) + 8 * 1024 * 1024;
}

bool ml_heif_burst_wait_for_memory(const struct ml_heif_burst_plan *plan)
{
    if (ml_heif_burst_fits(plan))
        return true;
    if (!plan_valid(plan) || headroom_kib(plan) > (ml_heif_burst_compact_nv21(plan) ? 1470000u : 1250000u) || !access(ML_HEIF_NATIVE_STAMP, F_OK))
        return false;
    uint32_t request[4] = {plan->width, plan->height, headroom_kib(plan), plan->count};
    /* An idle daemon can reuse the ordinary photo reclaim. No shutter
     * reservation is claimed until it has made the full group fit. */
    const char temporary[] = ML_HEIF_BURST_HEADROOM ".tmp";
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        bool written = write(fd, request, sizeof(request)) == sizeof(request);
        if (!close(fd) && written)
            (void)link(temporary, ML_HEIF_BURST_HEADROOM);
        unlink(temporary);
    }
    const struct timespec pause = {.tv_nsec = 40000000};
    const unsigned attempts = plan->count == 9 &&
                              (plan->width == 7296 || (compact_large_raw(plan) && plan->width == 8000)) ? 200 :
                              compact_large_raw(plan) ? 150 :
                              ml_heif_burst_compact_nv21(plan) ? 100 :
                              queue_slots(plan) < plan->count ? 60 : 32;
    for (unsigned i = 0; i < attempts; ++i) {
        if (!access(ML_HEIF_NATIVE_STAMP, F_OK) || access(ML_HEIF_NATIVE_ENABLE, F_OK))
            return false;
        if (access(ML_HEIF_BURST_HEADROOM, F_OK) && ml_heif_burst_fits(plan))
            return true;
        nanosleep(&pause, NULL);
    }
    return false;
}

bool ml_heif_burst_plan_read(struct ml_heif_burst_plan *plan)
{
    struct stat info;
    int fd = open(ML_HEIF_BURST_PLAN, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    bool valid = !fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == geteuid() &&
                 (info.st_mode & 0777) == 0600 && info.st_size == sizeof(*plan) &&
                 read(fd, plan, sizeof(*plan)) == sizeof(*plan) && plan_valid(plan);
    close(fd);
    return valid;
}

void ml_heif_burst_mark(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0)
        close(fd);
}

void ml_heif_burst_receipt(const char *path, uint64_t wall, uint32_t count)
{
    struct { uint64_t wall; uint32_t count, reserved; } receipt = {wall, count, 0};
    char temporary[96];
    int len = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    if (len < 0 || (size_t)len >= sizeof(temporary))
        return;
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    bool written = write(fd, &receipt, sizeof(receipt)) == sizeof(receipt);
    if (!close(fd) && written && !rename(temporary, path))
        return;
    unlink(temporary);
}

static int copy_plane(int fd, const unsigned char *plane, unsigned width,
                      unsigned stride, unsigned rows)
{
    struct iovec slices[256];
    while (rows) {
        unsigned count = rows > 256 ? 256 : rows;
        size_t bytes = (size_t)width * count;
        // The encoder returns complete pages as it reads. Preserve the
        // native floor at every write without reserving the whole frame again.
        if (ml_heif_burst_memory_available() < 800000 + (bytes + 4095) / 4096 * 4)
            return -ENOMEM;
        ssize_t copied;
        if (stride == width) {
            copied = write(fd, plane, bytes);
        } else {
            for (unsigned i = 0; i < count; ++i)
                slices[i] = (struct iovec){(void *)(plane + (size_t)i * stride), width};
            copied = writev(fd, slices, count);
        }
        if (copied != (ssize_t)bytes)
            return -EIO;
        rows -= count;
        plane += (size_t)stride * count;
    }
    return 0;
}

int ml_heif_burst_stage(int source, const struct ml_heif_direct_frame *frame,
                        const struct ml_heif_burst_plan *plan, unsigned index,
                        uint32_t stride, uint32_t chroma_offset)
{
    const struct ml_heif_direct_layout *layout = ml_heif_direct_layout(frame->width, frame->height);
    if (!layout || !frame->timestamp_ns || !index || index > plan->count ||
        frame->width != plan->width || frame->height != plan->height ||
        stride != layout->stride || chroma_offset != stride * layout->y_rows ||
        !ml_heif_direct_shutter_active() || !access(ML_HEIF_BURST_ABORT, F_OK))
        return -EINVAL;

    size_t backing = chroma_offset + stride * layout->uv_rows;
    struct stat info;
    struct pollfd fence = {.fd = source, .events = POLLIN};
    if (source < 3 || fstat(source, &info) || info.st_size < (off_t)backing ||
        poll(&fence, 1, 0) != 1 || !(fence.revents & POLLIN))
        return -EAGAIN;

    pthread_mutex_lock(&stage_lock);
    bool compact = compact_large_raw(plan);
    uint64_t space = queue_space(plan);
    if (space < (compact ? 4096 : frame_bytes(plan))) {
        pthread_mutex_unlock(&stage_lock);
        return -ENOSPC;
    }
    char temporary[96], ready[96];
    if (compact)
        snprintf(temporary, sizeof(temporary), ML_HEIF_BURST_DIR "/%02u-%llu.tmp", index,
                 (unsigned long long)frame->timestamp_ns);
    else
        snprintf(temporary, sizeof(temporary), ML_HEIF_BURST_DIR "/%02u.tmp", index);
    snprintf(ready, sizeof(ready), ML_HEIF_BURST_DIR "/%02u-%llu.nv21", index,
             (unsigned long long)frame->timestamp_ns);
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        int error = -errno;
        pthread_mutex_unlock(&stage_lock);
        return error;
    }
    const unsigned char *pixels = mmap(NULL, backing, PROT_READ, MAP_SHARED, source, 0);
    int status = -EIO;
    if (pixels != MAP_FAILED) {
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        if (!ioctl(source, DMA_BUF_IOCTL_SYNC, &sync)) {
            if (compact) {
                status = ml_heif_stage_compact_nv21(fd, pixels, layout, plan, space, queue_space,
                                                    ml_heif_burst_memory_available);
            } else {
                status = copy_plane(fd, pixels, layout->width, stride, layout->height);
                if (!status)
                    status = copy_plane(fd, pixels + chroma_offset, layout->width, stride, layout->height / 2);
            }
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            if (ioctl(source, DMA_BUF_IOCTL_SYNC, &sync))
                status = -EIO;
        }
        munmap((void *)pixels, backing);
    }
    if (close(fd))
        status = -EIO;
    if (!status && link(temporary, ready))
        status = -errno;
    unlink(temporary);
    pthread_mutex_unlock(&stage_lock);
    return status;
}
