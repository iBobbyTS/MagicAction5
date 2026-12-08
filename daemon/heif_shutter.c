/* Claim a prepared HEIC input before starting the ordinary still capture. */
#define _GNU_SOURCE
#include "heif_native_capture.h"
#include "heif_disk_ticket.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

static int reservation_ready(const char *path)
{
    struct stat info;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return 0;
    int ready = 0;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == geteuid() &&
        (info.st_mode & 0777) == 0600 && info.st_size > 0) {
        if (info.st_size > 64) {
            ready = 1;
        } else if (info.st_size == sizeof(struct ml_heif_disk_ticket)) {
            struct ml_heif_disk_ticket ticket;
            if (pread(fd, &ticket, sizeof(ticket), 0) == sizeof(ticket) &&
                !memcmp(ticket.magic, ML_HEIF_DISK_MAGIC, sizeof(ticket.magic)) &&
                ticket.capacity == ML_HEIF_DISK_CAPACITY) {
                int disk = open(ML_HEIF_NATIVE_DISK_FRAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                if (disk >= 0) {
                    ready = ml_heif_disk_reservation(disk, &ticket);
                    close(disk);
                }
            }
        }
    }
    close(fd);
    return ready;
}

static int same_selection(const struct stat *selected)
{
    struct stat current;
    return !lstat(ML_HEIF_NATIVE_ENABLE, &current) &&
           current.st_dev == selected->st_dev && current.st_ino == selected->st_ino;
}

static int claim_reservation(const struct stat *selected)
{
    int stamp = open(ML_HEIF_NATIVE_STAMP, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (stamp < 0)
        return errno == EEXIST ? -EBUSY : -EAGAIN;
    close(stamp);
    int linked = link(ML_HEIF_NATIVE_SLOT, ML_HEIF_NATIVE_REQUEST) == 0;
    if (linked && same_selection(selected) && reservation_ready(ML_HEIF_NATIVE_REQUEST))
        return 1;
    if (linked)
        unlink(ML_HEIF_NATIVE_REQUEST);
    unlink(ML_HEIF_NATIVE_STAMP);
    return -EAGAIN;
}

int ml_heif_request_shutter(int single)
{
    struct stat selected;
    if (lstat(ML_HEIF_NATIVE_ENABLE, &selected))
        return 0;
    if (!access(ML_HEIF_NATIVE_STAMP, F_OK))
        return -EBUSY;
    if (!single)
        return 0;

    /* The worker renews a detached reservation without holding the shutter.
     * Keep the ready path immediate and wait only while the slot is stale. */
    const struct timespec pause = {.tv_nsec = 25000000};
    uint64_t start = monotonic_ns();
    for (;;) {
        if (!same_selection(&selected))
            return -EAGAIN;
        if (!access(ML_HEIF_NATIVE_STAMP, F_OK)) {
            /* The reservation worker may briefly own the stamp while retiring
             * the stale slot. A linked request belongs to another shutter. */
            if (!access(ML_HEIF_NATIVE_REQUEST, F_OK) || !access(ML_HEIF_NATIVE_READY, F_OK))
                return -EBUSY;
        } else if (reservation_ready(ML_HEIF_NATIVE_SLOT)) {
            int result = claim_reservation(&selected);
            if (result != -EAGAIN)
                return result;
        }
        uint64_t now = monotonic_ns();
        if (!start || !now || now - start >= UINT64_C(750000000))
            return -EAGAIN;
        nanosleep(&pause, NULL);
    }
}
