#ifndef ML_HEIF_DISK_TICKET_H
#define ML_HEIF_DISK_TICKET_H

#include "heif_native_capture.h"

#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ML_HEIF_VOLUME_MAGIC "MLVOL001"
#define ML_HEIF_DISK_MAGIC "MLDISK02"
#define ML_HEIF_DISK_CAPACITY (UINT64_C(7296) * 5472 * 3 / 2)

struct ml_heif_disk_ticket {
    char magic[8];
    uint64_t device, inode, capacity, mount;
};
_Static_assert(sizeof(struct ml_heif_disk_ticket) == 40, "HEIC disk ticket layout");

static inline uint64_t ml_heif_disk_mount(int fd)
{
#ifdef __linux__
    struct statx info;
    if (!statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &info) && (info.stx_mask & STATX_MNT_ID))
        return info.stx_mnt_id;
    return 0;
#else
    /* The host-only fixture has no Linux mount namespace. */
    struct stat info;
    return !fstat(fd, &info) ? (uint64_t)info.st_dev : 0;
#endif
}

static inline int ml_heif_open_spool(int reservation)
{
    struct ml_heif_disk_ticket ticket;
    if (pread(reservation, &ticket, sizeof(ticket), 0) != sizeof(ticket) ||
        memcmp(ticket.magic, ML_HEIF_VOLUME_MAGIC, sizeof(ticket.magic)) ||
        ticket.capacity || !ticket.mount)
        return -EINVAL;
    int fd = open(ML_HEIF_PHOTO_SPOOL, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat info;
    if (fstat(fd, &info) || (uint64_t)info.st_dev != ticket.device ||
        (uint64_t)info.st_ino != ticket.inode || ml_heif_disk_mount(fd) != ticket.mount) {
        close(fd);
        return -ESTALE;
    }
    return fd;
}

#endif
