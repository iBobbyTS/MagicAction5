#define _GNU_SOURCE
#include "heif_native_capture.h"
#include "heif_disk_ticket.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const uint64_t capacity = ML_HEIF_DISK_CAPACITY;

static void write_marker(const char *name)
{
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(!close(fd));
}

static void publish_ticket(uint64_t mount_offset)
{
    struct stat file;
    int disk = open(ML_HEIF_NATIVE_DISK_FRAME, O_RDONLY);
    assert(disk >= 0 && !fstat(disk, &file));
    struct ml_heif_disk_ticket ticket = {
        .device = file.st_dev, .inode = file.st_ino,
        .capacity = capacity, .mount = ml_heif_disk_mount(disk) + mount_offset,
    };
    memcpy(ticket.magic, ML_HEIF_DISK_MAGIC, sizeof(ticket.magic));
    assert(ticket.mount && !close(disk));
    const char *stage = ML_HEIF_NATIVE_DIR "ticket.tmp";
    int fd = open(stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, &ticket, sizeof(ticket)) == sizeof(ticket));
    assert(!close(fd) && !rename(stage, ML_HEIF_NATIVE_SLOT));
}

static int reserve_frame(void)
{
    int fd = open(ML_HEIF_NATIVE_DISK_FRAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(!ftruncate(fd, (capacity + 4095) & ~UINT64_C(4095)));
    return fd;
}

static void pause_ms(long ms)
{
    const struct timespec delay = {.tv_nsec = ms * 1000000};
    assert(!nanosleep(&delay, NULL));
}

static void *renew(void *unused)
{
    (void)unused;
    pause_ms(100);
    write_marker(ML_HEIF_NATIVE_STAMP);
    pause_ms(100);
    publish_ticket(0);
    assert(!unlink(ML_HEIF_NATIVE_STAMP));
    return NULL;
}

int main(void)
{
    assert(ml_heif_request_shutter(1) == 0);
    assert(ml_heif_shutter_ready() == 0);
    int rebuild = open(ML_HEIF_NATIVE_REBUILD, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(rebuild >= 0 && !flock(rebuild, LOCK_EX | LOCK_NB));
    assert(ml_heif_shutter_ready() == -EBUSY);
    assert(!close(rebuild));
    assert(ml_heif_shutter_ready() == 0);
    assert(!unlink(ML_HEIF_NATIVE_REBUILD));
    write_marker(ML_HEIF_NATIVE_ENABLE);
    assert(ml_heif_request_shutter(0) == 0);
    int detached = reserve_frame();
    publish_ticket(0);
    assert(!unlink(ML_HEIF_NATIVE_DISK_FRAME));
    assert(!close(reserve_frame()));

    pthread_t worker;
    assert(!pthread_create(&worker, NULL, renew, NULL));
    assert(ml_heif_shutter_ready() == 1);
    assert(access(ML_HEIF_NATIVE_STAMP, F_OK) == -1 && errno == ENOENT);
    assert(access(ML_HEIF_NATIVE_REQUEST, F_OK) == -1 && errno == ENOENT);
    assert(ml_heif_request_shutter(1) == 1);
    assert(!pthread_join(worker, NULL));
    struct stat before, now, request;
    assert(!fstat(detached, &before) && !stat(ML_HEIF_NATIVE_DISK_FRAME, &now));
    assert(before.st_ino != now.st_ino);
    assert(!stat(ML_HEIF_NATIVE_REQUEST, &request) && request.st_size == sizeof(struct ml_heif_disk_ticket));
    assert(ml_heif_request_shutter(1) == -EBUSY);
    assert(ml_heif_shutter_ready() == -EBUSY);
    assert(!unlink(ML_HEIF_NATIVE_REQUEST) && !unlink(ML_HEIF_NATIVE_STAMP));
    assert(!close(detached));

    write_marker(ML_HEIF_DIRECT_SHUTTER);
    assert(ml_heif_request_direct_shutter() == 1);
    struct stat shutter, direct;
    assert(!stat(ML_HEIF_NATIVE_STAMP, &shutter) && !stat(ML_HEIF_DIRECT_SHUTTER, &direct));
    assert(shutter.st_dev == direct.st_dev && shutter.st_ino == direct.st_ino && direct.st_nlink == 2);
    assert(ml_heif_request_direct_shutter() == -EBUSY);
    assert(!unlink(ML_HEIF_NATIVE_REQUEST) && !unlink(ML_HEIF_DIRECT_SHUTTER) && !unlink(ML_HEIF_NATIVE_STAMP));

    assert(!unlink(ML_HEIF_NATIVE_SLOT));
    publish_ticket(1);
    assert(ml_heif_shutter_ready() == -EAGAIN);
    assert(access(ML_HEIF_NATIVE_STAMP, F_OK) == -1 && errno == ENOENT);
    assert(access(ML_HEIF_NATIVE_REQUEST, F_OK) == -1 && errno == ENOENT);

    assert(!unlink(ML_HEIF_NATIVE_DISK_FRAME));
    assert(ml_heif_request_shutter(1) == -EAGAIN);
    assert(access(ML_HEIF_NATIVE_ENABLE, F_OK) == 0);
    assert(access(ML_HEIF_NATIVE_STAMP, F_OK) == -1 && errno == ENOENT);
    assert(access(ML_HEIF_NATIVE_REQUEST, F_OK) == -1 && errno == ENOENT);
    assert(!unlink(ML_HEIF_NATIVE_SLOT) && !unlink(ML_HEIF_NATIVE_ENABLE));
    assert(ml_heif_request_shutter(1) == 0);
    return 0;
}
