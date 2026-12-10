/* Keep the first preview frame when the stock perf session has no thread. */
#define _GNU_SOURCE
#include "live_photo/live_photo_capture.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum {
    FIRST_PREVIEW_RETURN = 0xe1614,
    MEASURE_FUNCTION = 0x96440,
    THREAD_LOOKUP = 0x94a2c,
    MANAGER_DESCRIPTOR = 0x1bdf88,
};

uintptr_t ml_preview_perf_thread(const void *descriptor);

/* The trampoline passes the caller before forwarding the untouched varargs. */
void *ml_preview_perf_target(uintptr_t caller)
{
    static _Atomic(void *) original;
    static atomic_flag reported = ATOMIC_FLAG_INIT;
    void *stock = atomic_load_explicit(&original, memory_order_relaxed);
    if (!stock) {
        stock = dlsym(RTLD_NEXT, "cam_uml_perf_single_measure_v2");
        if (stock)
            atomic_store_explicit(&original, stock, memory_order_relaxed);
    }
    Dl_info site = {0};
    if (!stock || !dladdr((void *)caller, &site) || !site.dli_fname ||
        (strcmp(site.dli_fname, "/usr/lib/libdcam_camdev.so") &&
         strcmp(site.dli_fname, "usr/lib/libdcam_camdev.so")) ||
        caller - (uintptr_t)site.dli_fbase != FIRST_PREVIEW_RETURN)
        return stock;

    static const uint32_t call_words[] = {0x97fcd610, 0x3915237f};
    static const uint32_t lookup_words[] = {
        0xb0000940, 0xf947c401, 0x913e2000, 0xd63f0020,
        0xd53bd05c, 0xf8606b88, 0xb4003ec8,
    };
    Dl_info base = {0};
    if (memcmp((void *)(caller - sizeof(uint32_t)), call_words, sizeof(call_words)) ||
        !dladdr(stock, &base) || !base.dli_fname ||
        strcmp(base.dli_fname, "/usr/lib/libdcam_base.so") ||
        (uintptr_t)stock - (uintptr_t)base.dli_fbase != MEASURE_FUNCTION)
        return stock;
    const char *image = base.dli_fbase;
    if (memcmp(image + THREAD_LOOKUP, lookup_words, sizeof(lookup_words)) ||
        ml_preview_perf_thread(image + MANAGER_DESCRIPTOR))
        return stock;

    /* The verified caller does not consume a result. Only its timing sample
     * is skipped; the first-frame notification and stream remain unchanged. */
    if (!atomic_flag_test_and_set_explicit(&reported, memory_order_relaxed)) {
        int fd = open(ML_LIVE_RECORD_DIR "/preview-perf-skipped",
                      O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            dprintf(fd, "%ld\n", (long)getpid());
            close(fd);
        }
    }
    return NULL;
}
