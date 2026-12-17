/* LRV recording switch, see lrv_switch.h. The stock proxy callback pushes each
 * YUV sample with the "push-sample" action signal; the last argument receives
 * the answer. A held sample is not pushed, the callback gets the answer of a
 * successful push and carries on (thumbnail, release). Only that call site is
 * intercepted; every other emission is forwarded with its arguments. */
#define _GNU_SOURCE
#include "lrv_switch.h"
#include "video_color_state.h"
#include "../../../gui/sha256.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
/* macOS has no dl_iterate_phdr; its build only serves the host tests. */
struct dl_phdr_info { uintptr_t dlpi_addr; const char *dlpi_name; };
static int dl_iterate_phdr(int (*visit)(struct dl_phdr_info *, size_t, void *), void *data)
{
    (void)visit;
    (void)data;
    return 0;
}
#else
#include <link.h>
#endif

#define FRWK "/usr/lib/libgst_frwk_base.so"
#define FRWK_SHA "3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6"
#define CONTROL ML_LOG_RUNTIME "proxy-record"
#define STATE ML_LOG_RUNTIME "lrv-switch"
#define PUSH_SIGNAL "push-sample"
#define EXPORT __attribute__((visibility("default"),noinline))

int ml_lrv_switch_off(const char *marker_value)
{
    return marker_value && marker_value[0] == '0';
}

int ml_lrv_clip_off(struct ml_lrv_clip *clip, const char *marker_value, int64_t now_ns)
{
    if (!clip->last_ns || now_ns - clip->last_ns > 1000000000 || now_ns < clip->last_ns)
        clip->off = ml_lrv_switch_off(marker_value);
    clip->last_ns = now_ns;
    return clip->off;
}

int ml_lrv_keep_sample(struct ml_lrv_thin *thin, int off, int64_t now_ns)
{
    if (!thin->last_ns || now_ns - thin->last_ns > 1000000000 || now_ns < thin->last_ns) {
        thin->kept = 0;
        thin->last_keep_ns = 0;
    }
    thin->last_ns = now_ns;
    int keep = 1;
    if (off)
        keep = thin->kept < ML_LRV_LEAD_FRAMES || now_ns - thin->last_keep_ns >= ML_LRV_INTERVAL_NS;
    if (keep) {
        thin->kept++;
        thin->last_keep_ns = now_ns;
    }
    return keep;
}

int ml_lrv_decide(struct ml_lrv_state *state, const char *marker_value, int64_t now_ns)
{
    int off = ml_lrv_clip_off(&state->clip, marker_value, now_ns);
    int keep = ml_lrv_keep_sample(&state->thin, off, now_ns);
    if (off && state->thin.kept == 1)
        state->clips++;
    if (keep)
        state->kept++;
    else
        state->held++;
    return off && !keep;
}

static int64_t clock_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static char marker_value(void)
{
    char value = '1';
    int fd = open(CONTROL, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        if (read(fd, &value, 1) != 1)
            value = '1';
        close(fd);
    }
    return value;
}

static _Atomic int checked;
static uintptr_t frwk_base;

static int find_frwk(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libgst_frwk_base.so"))
        return 0;
    frwk_base = info->dlpi_addr;
    return 1;
}

/* Load base of the stock framework once its file hash is confirmed; 0 otherwise,
 * which keeps the interposer a plain forwarder. */
static uintptr_t verified_frwk_base(void)
{
    if (!atomic_load(&checked)) {
        char actual[65];
        frwk_base = 0;
        dl_iterate_phdr(find_frwk, NULL);
        atomic_store(&checked, frwk_base && !access(FRWK, R_OK) &&
                                     !ac_sha256_file(FRWK, actual) && !strcmp(actual, FRWK_SHA) ? 1 : -1);
    }
    return atomic_load(&checked) > 0 ? frwk_base : 0;
}

static struct ml_lrv_state state;
/* What was decided for the sample the callback handles on this thread. */
static _Thread_local struct { int64_t at_ns; int hold; } current;

static void publish(const char *mode)
{
    char text[96];
    int n = snprintf(text, sizeof text, "%s clips=%lu kept=%lu held=%lu\n", mode, state.clips, state.kept, state.held);
    int fd = open(STATE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, text, (size_t)n) < 0)
            (void)0;
        close(fd);
    }
}

static int decide(void)
{
    int64_t now = clock_ns();
    char value = marker_value();
    int hold = ml_lrv_decide(&state, &value, now);
    current.at_ns = now;
    current.hold = hold;
    if (state.clip.off) {
        if (!hold)
            publish("sparse");
    } else if (state.thin.kept == 1) {
        publish("full");
    }
    return hold;
}

int ml_lrv_hold_sample(void)
{
    return decide();
}

typedef void (*emit_fn)(void *, const char *, ...);

/* The register part of a variadic call: the signals emitted here carry at most
 * two arguments (a sample and the answer's address). */
EXPORT void g_signal_emit_by_name(void *instance, const char *signal, void *a2, void *a3, void *a4, void *a5,
                                  void *a6, void *a7, double f0, double f1, double f2, double f3, double f4,
                                  double f5, double f6, double f7)
{
    static emit_fn real;
    if (!real) {
        /* RTLD_NEXT is the loader order on the camera (glib is loaded after this
         * preload). RTLD_DEFAULT is only accepted when it is not this own
         * definition, which would recurse; macOS dyld needs that fallback. */
        real = (emit_fn)dlsym(RTLD_NEXT, "g_signal_emit_by_name");
        if (!real)
            real = (emit_fn)dlsym(RTLD_DEFAULT, "g_signal_emit_by_name");
        if ((void *)real == (void *)g_signal_emit_by_name)
            real = NULL;
    }
    uintptr_t caller = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    if (real && caller && caller == verified_frwk_base() + ML_LRV_PUSH_RETURN && signal && !strcmp(signal, PUSH_SIGNAL)) {
        int64_t now = clock_ns();
        int hold;
        if (current.at_ns && now >= current.at_ns && now - current.at_ns < 500000000)
            hold = current.hold;                /* decided while the callback read this sample */
        else
            hold = decide();
        if (hold) {
            if (a3)
                *(int *)a3 = 1;                  /* the answer of a successful push */
            return;
        }
    }
    if (real)
        real(instance, signal, a2, a3, a4, a5, a6, a7, f0, f1, f2, f3, f4, f5, f6, f7);
}
