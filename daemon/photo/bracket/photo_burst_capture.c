/* AC204: independent metadata at each synchronous factory timed-burst dispatch. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "photo_burst_capture.h"
#include "../live_photo/live_photo_codec.h"
#include "photo_burst_metadata.inc"

static const char source[] = "/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so";
static const char arm[] = ML_PHOTO_BURST_BOOT;
static const char start[] = ML_PHOTO_BURST_SHOT;
static const char log_path[] = ML_PHOTO_BURST_RECEIPT;
enum { NATIVE_SLOT=0x44700, NATIVE_FUNCTION=0x1c064 };

typedef int (*capture_fn)(void *, void *, void *, void *, void *, unsigned, unsigned,
                          const struct metadata_array *);
static capture_fn original;
static struct metadata_ops ops;
static _Thread_local int scoped;
static _Thread_local unsigned next_frame;
static _Thread_local int lower_bracket;

void ml_photo_burst_note_preview(void *sample)
{
    int saved_errno = errno;
    int fd = open(ML_PHOTO_BURST_PREVIEW, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        errno = saved_errno;
        return;
    }
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t challenge, previous_pts, previous_time;
    static unsigned consecutive;
    uint64_t nonce, pts, source;
    struct timespec clock;
    struct stat info;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_uid ||
        (info.st_mode & 0777) != 0600 || info.st_size != (off_t)sizeof(nonce) ||
        pread(fd, &nonce, sizeof(nonce), 0) != (ssize_t)sizeof(nonce) ||
        ml_live_codec_sample_timing(sample, &pts, &source) ||
        clock_gettime(CLOCK_MONOTONIC, &clock) ||
        pthread_mutex_trylock(&lock))
        goto done;

    uint64_t now = (uint64_t)clock.tv_sec * UINT64_C(1000000000) + clock.tv_nsec;
    if (challenge != nonce || pts <= previous_pts || now <= previous_time ||
        now - previous_time > UINT64_C(130000000)) {
        challenge = nonce;
        consecutive = 0;
    }
    previous_pts = pts;
    previous_time = now;
    ml_photo_burst_watch_meter(nonce);
    if (++consecutive >= 3) {
        /* The writer and reader share this one request inode. Both values in
         * the reply are scoped to that request and the current camera PID. */
        uint64_t answer[] = {nonce, (uint64_t)getpid(), now};
        (void)pwrite(fd, answer, sizeof(answer), 0);
        consecutive = 0;
    }
    pthread_mutex_unlock(&lock);
done:
    close(fd);
    errno = saved_errno;
}

static int armed(void)
{
    struct stat st;
    return lstat(arm, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_uid == 0 && (st.st_mode & 0777) == 0600 && st.st_size == 0;
}

void ml_photo_burst_begin(const void *params)
{
    if (!params || !armed() || unlink(start))
        return;
    const uint8_t *command = params;
    uint32_t flags, interval;
    memcpy(&flags, command + 0x10, sizeof(flags));
    memcpy(&interval, command + 0x18, sizeof(interval));
    if ((flags & 3) == 3 && command[0x14] == 3) {
        scoped = 1;
        next_frame = 0;
        lower_bracket = 0;
        ml_photo_burst_latch_meter();
        int fd = open(log_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            dprintf(fd, "stock_count=3 interval_ms=%u\n", interval);
            close(fd);
        }
    }
}

void ml_photo_burst_end(void)
{
    scoped = 0;
}

static __attribute__((noinline)) int capture_with_metadata(void *context, void *jpeg, void *bayer,
                               void *main, void *proxy, unsigned mode, unsigned count,
                               const struct metadata_array *metadata)
{
    if (!scoped || mode != 1 || !jpeg || !bayer || main || proxy || !count ||
        count > 3 - next_frame || !metadata || !metadata->len || !metadata->pdata || !metadata->pdata[0])
        return original(context, jpeg, bayer, main, proxy, mode, count, metadata);

    Dl_info site = {0};
    uintptr_t pc = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    if (!dladdr((const void *)pc, &site) || !site.dli_fname || strcmp(site.dli_fname, source))
        return original(context, jpeg, bayer, main, proxy, mode, count, metadata);
    uintptr_t offset = pc - (uintptr_t)site.dli_fbase;
    if (offset != 0xc530 && offset != 0xc778)
        return original(context, jpeg, bayer, main, proxy, mode, count, metadata);

    if (!next_frame)
        lower_bracket = ml_photo_burst_lacks_highlight_exposure(metadata->pdata[0]);
    struct aeb_request cloned;
    struct exposure_plan plan = lower_bracket
        ? (struct exposure_plan){.compensation = -6, .ev_min = -12, .ev_max = 0}
        : (struct exposure_plan){.ev_min = -6, .ev_max = 6};
    if (build_aeb(&ops, metadata->pdata[0], plan, &cloned))
        return original(context, jpeg, bayer, main, proxy, mode, count, metadata);

    /* Start at the metered exposure when the bracket can only go darker. */
    void *darker_order[] = {cloned.items[2], cloned.items[1], cloned.items[0]};
    void **ordered = lower_bracket ? darker_order : cloned.items;
    struct metadata_array batch = {.pdata = ordered + next_frame, .len = count};
    int result = original(context, jpeg, bayer, main, proxy, mode, count, &batch);
    int fd = open(log_path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        dprintf(fd, "call=%#lx first=%u count=%u result=%d lower_bracket=%d\n",
                (unsigned long)offset, next_frame, count, result, lower_bracket);
        close(fd);
    }
    next_frame += count;
    free_aeb(&ops, &cloned);
    return result;
}

static int locate_stock(struct dl_phdr_info *info, size_t size, void *target)
{
    (void)size;
    if (!info->dlpi_name || strcmp(info->dlpi_name, source))
        return 0;
    for (unsigned i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type == PT_GNU_RELRO && p->p_vaddr <= NATIVE_SLOT &&
            NATIVE_SLOT + sizeof(capture_fn) <= p->p_vaddr + p->p_memsz) {
            *(uintptr_t *)target = info->dlpi_addr;
            return 1;
        }
    }
    return 0;
}

static void *install(void *unused)
{
    (void)unused;
    const struct timespec pause = {.tv_nsec=100000000};
    for (unsigned i = 0; i < 90 && armed(); ++i) {
        uintptr_t base = 0;
        dl_iterate_phdr(locate_stock, &base);
        if (base) {
            _Atomic(capture_fn) *slot = (_Atomic(capture_fn) *)(base + NATIVE_SLOT);
            capture_fn expected = (capture_fn)(base + NATIVE_FUNCTION);
            long ps = sysconf(_SC_PAGESIZE);
            if (ps > 0 && !(ps & (ps - 1)) && atomic_load(slot) == expected) {
                void *library = dlopen(source, RTLD_NOLOAD | RTLD_LAZY);
                if (!library)
                    return NULL;
                ops = (struct metadata_ops){
                    .copy = dlsym(library, "_ZN7android8hardware6camera6common4V1_06helper14CameraMetadataC1ERKS5_"),
                    .destroy = dlsym(library, "_ZN7android8hardware6camera6common4V1_06helper14CameraMetadataD1Ev"),
                    .update_i32 = dlsym(library, "_ZN7android8hardware6camera6common4V1_06helper14CameraMetadata6updateEjPKim"),
                };
                dlclose(library);
                if (!ops.copy || !ops.destroy || !ops.update_i32)
                    return NULL;
                void *page = (void *)((uintptr_t)slot & ~((uintptr_t)ps - 1));
                if (mprotect(page, (size_t)ps, PROT_READ | PROT_WRITE))
                    return NULL;
                original = expected;
                atomic_store(slot, capture_with_metadata);
                if (mprotect(page, (size_t)ps, PROT_READ))
                    return NULL;
                int fd = open(ML_PHOTO_BURST_READY, O_WRONLY | O_CREAT | O_TRUNC |
                              O_CLOEXEC | O_NOFOLLOW, 0600);
                if (fd >= 0) {
                    dprintf(fd, "%ld\n", (long)getpid());
                    close(fd);
                }
                return NULL;
            }
        }
        nanosleep(&pause, NULL);
    }
    return NULL;
}

__attribute__((constructor))
static void initialize(void)
{
    char exe[64] = {0};
    if (!armed() || readlink("/proc/self/exe", exe, sizeof(exe) - 1) < 0 ||
        strcmp(exe, "/usr/bin/dji_camera3"))
        return;
    pthread_t thread;
    if (!pthread_create(&thread, NULL, install, NULL))
        pthread_detach(thread);
}
