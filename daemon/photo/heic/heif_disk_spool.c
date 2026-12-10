#define _GNU_SOURCE
#include "heif_disk_spool.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { ALIGNMENT = 4096, SLICE_BYTES = 4 * 1024 * 1024 };
enum { IDLE, QUEUED, WRITING };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static unsigned char *slice;
static int file = -1, state, failed, finishing;
static size_t count;
static off_t position;

static void *spool_writer(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock);
    for (;;) {
        while (state != QUEUED && !finishing)
            pthread_cond_wait(&changed, &lock);
        if (state == QUEUED) {
            state = WRITING;
            int fd = file;
            size_t length = count;
            off_t offset = position;
            pthread_mutex_unlock(&lock);
            ssize_t written = pwrite(fd, slice, length, offset);
            pthread_mutex_lock(&lock);
            failed = written != (ssize_t)length;
            state = IDLE;
        }
        if (finishing) {
            int fd = file;
            pthread_mutex_unlock(&lock);
            close(fd);
            pthread_mutex_lock(&lock);
            file = -1;
            finishing = 0;
        }
        pthread_cond_broadcast(&changed);
    }
    return NULL;
}

int ml_heif_disk_spool_init(void)
{
    void *memory = mmap(NULL, SLICE_BYTES, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return 0;
    pthread_condattr_t attributes;
    if (mlock(memory, SLICE_BYTES) || pthread_condattr_init(&attributes)) {
        munmap(memory, SLICE_BYTES);
        return 0;
    }
    int error = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (!error)
        error = pthread_cond_init(&changed, &attributes);
    pthread_condattr_destroy(&attributes);
    if (error) {
        munmap(memory, SLICE_BYTES);
        return 0;
    }
    slice = memory;
    pthread_t writer;
    if (pthread_create(&writer, NULL, spool_writer, NULL)) {
        pthread_cond_destroy(&changed);
        munmap(memory, SLICE_BYTES);
        slice = NULL;
        return 0;
    }
    pthread_detach(writer);
    return 1;
}

static int wait_for_slice(const struct timespec *deadline)
{
    while (state != IDLE && !failed)
        if (pthread_cond_timedwait(&changed, &lock, deadline))
            return 0;
    struct timespec now;
    return !failed && !clock_gettime(CLOCK_MONOTONIC, &now) &&
           (now.tv_sec < deadline->tv_sec ||
            (now.tv_sec == deadline->tv_sec && now.tv_nsec < deadline->tv_nsec));
}

const char *ml_heif_disk_spool_write(int fd, const unsigned char *pixels,
    size_t width, size_t height, size_t stride, size_t chroma_offset,
    int (*memory_ready)(void))
{
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline))
        return "disk clock";
    deadline.tv_nsec += 850000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    if (pthread_mutex_trylock(&lock))
        return "disk busy";
    if (!slice || file >= 0) {
        pthread_mutex_unlock(&lock);
        return "disk busy";
    }
    file = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (file < 0) {
        pthread_mutex_unlock(&lock);
        return "disk descriptor";
    }
    failed = 0;
    size_t luma = width * height, total = luma * 3 / 2;
    const char *result = NULL;
    for (size_t offset = 0; offset < total;) {
        if (!wait_for_slice(&deadline)) {
            result = failed ? "disk write" : "disk timeout";
            break;
        }
        if (memory_ready && !memory_ready()) {
            result = "disk memory";
            break;
        }
        size_t chunk = total - offset;
        if (chunk > SLICE_BYTES)
            chunk = SLICE_BYTES;
        for (size_t i = 0; i < chunk;) {
            size_t logical = offset + i;
            size_t local = logical < luma ? logical : logical - luma;
            size_t column = local % width;
            size_t used = width - column;
            if (used > chunk - i)
                used = chunk - i;
            size_t plane = logical < luma ? 0 : chroma_offset;
            memcpy(slice + i, pixels + plane + local / width * stride + column, used);
            i += used;
        }
        count = (chunk + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);
        if (count != chunk)
            memset(slice + chunk, 0, count - chunk);
        position = (off_t)offset;
        offset += chunk;
        state = QUEUED;
        pthread_cond_signal(&changed);
    }
    if (!result && !wait_for_slice(&deadline))
        result = failed ? "disk write" : "disk timeout";
    if (state == QUEUED)
        state = IDLE;
    finishing = 1;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    return result;
}
