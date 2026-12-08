#ifndef ML_HEIF_DISK_TICKET_H
#define ML_HEIF_DISK_TICKET_H

#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>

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

static inline int ml_heif_disk_reservation(int fd, const struct ml_heif_disk_ticket *ticket)
{
    struct stat info;
    return !fstat(fd, &info) && S_ISREG(info.st_mode) &&
           (uint64_t)info.st_dev == ticket->device && (uint64_t)info.st_ino == ticket->inode &&
           info.st_size == (off_t)((ticket->capacity + 4095) & ~UINT64_C(4095)) &&
           ticket->mount && ml_heif_disk_mount(fd) == ticket->mount;
}

#endif
