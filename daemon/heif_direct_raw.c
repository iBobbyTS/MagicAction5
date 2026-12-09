/* The app owns the returned Bayer buffer for the duration of the pad probe. */
#define _GNU_SOURCE
#include "heif_direct_raw.h"
#include "heif_disk_ticket.h"
#include "heif_native_capture.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

enum { ALIGNMENT = 4096, HEADER = 2 * ALIGNMENT, CHUNK = 512 * 1024 };
struct raw_frame {
    uint64_t stamp;
    uint32_t width, height;
    uint64_t device, inode, mount;
};
_Static_assert(sizeof(struct raw_frame) == 40, "RAW frame receipt layout");

static size_t aligned(size_t size)
{
    return (size + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);
}

static bool large_raw_memory_ready(void)
{
    FILE *meminfo = fopen("/proc/meminfo", "r");
    if (!meminfo)
        return false;
    unsigned available = 0;
    char row[128];
    while (fgets(row, sizeof(row), meminfo))
        if (sscanf(row, "MemAvailable: %u kB", &available) == 1)
            break;
    fclose(meminfo);
    return available >= ML_HEIF_LARGE_DIRECT_RAW_MEMORY;
}

int ml_heif_direct_raw_open(const struct ml_heif_direct_layout *layout)
{
    if (layout->width > 4000 && !large_raw_memory_ready())
        return -ENOMEM;
    int nv21 = open(ML_HEIF_NATIVE_DISK_FRAME, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (nv21 < 0)
        return -errno;
    struct statvfs volume;
    uint64_t mount = ml_heif_disk_mount(nv21);
    int status = fstatvfs(nv21, &volume) ? -errno : 0;
    close(nv21);
    if (!mount)
        return -EAGAIN;
    if (status)
        return status;
    size_t needed = HEADER + aligned((size_t)layout->width * layout->height * 2);
    if (!volume.f_frsize || volume.f_bavail < (needed + volume.f_frsize - 1) / volume.f_frsize)
        return -ENOSPC;

    /* exFAT has no fallocate support. Let O_DIRECT grow the file while
     * writing Bayer data so glibc does not zero-fill it before the shutter. */
    int fd = open(ML_HEIF_DIRECT_RAW, O_CREAT | O_EXCL | O_WRONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -errno;
    if (ml_heif_disk_mount(fd) != mount) {
        close(fd);
        unlink(ML_HEIF_DIRECT_RAW);
        return -EAGAIN;
    }
    return fd;
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) ? 0 :
           (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

int ml_heif_direct_raw_write(int fd, const unsigned char *pixels, size_t size,
                            const struct ml_heif_direct_layout *layout, uint64_t stamp)
{
    size_t sensor_width = layout->raw_width, sensor_height = layout->raw_height;
    size_t width = layout->width, height = layout->height;
    size_t extent = width * height * 2;
    size_t stride = sensor_width * 2, row = width * 2;
    size_t left = (sensor_width - width) / 2, top = (sensor_height - height) / 2;
    /* Even offsets preserve the factory BGGR Bayer phase. */
    if (!stamp || !pixels || size != stride * sensor_height || (left & 1) || (top & 1))
        return -EINVAL;
    struct stat disk, current;
    if (fstat(fd, &disk) || !S_ISREG(disk.st_mode) ||
        disk.st_size != 0 || lstat(ML_HEIF_DIRECT_RAW, &current) ||
        disk.st_ino != current.st_ino || disk.st_dev != current.st_dev)
        return -EAGAIN;

    uint64_t start = monotonic_ns();
    unsigned char *slice;
    if (!start || posix_memalign((void **)&slice, ALIGNMENT, CHUNK))
        return -ENOMEM;
    int result = 0;
    for (size_t offset = 0; offset < extent; offset += CHUNK) {
        uint64_t now = monotonic_ns();
        if (!now || now - start > UINT64_C(1600000000) || !ml_heif_direct_shutter_active()) {
            result = -EAGAIN;
            break;
        }
        size_t count = extent - offset;
        if (count > CHUNK)
            count = CHUNK;
        for (size_t copied = 0; copied < count;) {
            size_t pixel = offset + copied;
            size_t column = pixel % row, n = row - column;
            if (n > count - copied)
                n = count - copied;
            memcpy(slice + copied, pixels + (top + pixel / row) * stride + left * 2 + column, n);
            copied += n;
        }
        size_t bytes = aligned(count);
        memset(slice + count, 0, bytes - count);
        if (pwrite(fd, slice, bytes, HEADER + offset) != (ssize_t)bytes) {
            result = -EIO;
            break;
        }
    }
    free(slice);
    if (result || fdatasync(fd))
        return result ? result : -EIO;
    if (fstat(fd, &disk) || disk.st_size != (off_t)(HEADER + aligned(extent)))
        return -EIO;

    struct raw_frame frame = {stamp, width, height, disk.st_dev, disk.st_ino, ml_heif_disk_mount(fd)};
    if (!frame.mount || !ml_heif_direct_shutter_active())
        return -EAGAIN;
    int out = open(ML_HEIF_DIRECT_RAW_FRAME, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (out < 0)
        return -errno;
    bool written = write(out, &frame, sizeof(frame)) == sizeof(frame);
    close(out);
    return written ? 0 : -EIO;
}
