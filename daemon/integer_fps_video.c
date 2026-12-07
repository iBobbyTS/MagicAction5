#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "integer_fps_rates.h"

/* Only the dji_camera3 application uses these generated profiles. */
static const char stock_path[] = "/system/etc/gst_frwk_sp.json";
static const char candidate_path[] = "/run/magiclapse-fps/gst-frwk-candidate.json";
static const char required_caller[] = "libdcam_frwk_gst_eng.so";
static const char stock_usf[] = "/system/etc/dji_default_camera_ov50h40_us.json";
static const char stock_usf_link[] = "/data/camera/dji_default_camera_us_json_link";
static const char current_usf[] = "/data/camera/dji_current_camera_ov50h40_us.json";
static const char candidate_usf[] = "/run/magiclapse-fps/default-usf-candidate.json";
static const char candidate_current[] = "/run/magiclapse-fps/current-usf-candidate.json";
static const char required_usf_caller[] = "libdcam_usm_v2.so";

__attribute__((visibility("default")))
int open(const char *filename, int flags, ...)
{
    int (*stock_open)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    if (!stock_open) {
        errno = ENOSYS;
        return -1;
    }

    if (flags & O_CREAT || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return stock_open(filename, flags, mode);
    }

    const char *replacement = NULL;
    const char *caller = NULL;
    if (flags == O_RDONLY && strcmp(filename, stock_path) == 0) {
        replacement = candidate_path;
        caller = required_caller;
    } else if (flags == O_RDONLY && (strcmp(filename, stock_usf) == 0 || strcmp(filename, stock_usf_link) == 0)) {
        replacement = candidate_usf;
        caller = required_usf_caller;
    } else if (flags == O_RDONLY && strcmp(filename, current_usf) == 0) {
        replacement = candidate_current;
        caller = required_usf_caller;
    }

    if (replacement) {
        Dl_info info = {0};
        if (dladdr(__builtin_extract_return_addr(__builtin_return_address(0)), &info) && info.dli_fname) {
            const char *basename = strrchr(info.dli_fname, '/');
            basename = basename ? basename + 1 : info.dli_fname;
            if (strcmp(basename, caller) == 0) {
                int fd = stock_open(replacement, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (fd >= 0) {
                    struct stat status;
                    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
                        status.st_uid == 0 && status.st_size > 0 && status.st_size <= 1024 * 1024 &&
                        !(status.st_mode & (S_IWGRP | S_IWOTH)))
                        return fd;
                    close(fd);
                }
            }
        }
    }

    return stock_open(filename, flags);
}

/* AC204 libtimecode.so dc99ba99. Both callers enter through its PLT. */
#define PROJECT_FPS_RETURN 0x226b4
#define DEFAULT_VSYNC_RETURN 0x2b388
#define TIMECODE_CONTEXT 0x5f418
#define AUDIO_COUNTER_OFFSET 0x68

static const char project_rate[] = "/run/magiclapse-fps/project-integer-rate";
static const char rate_preference[] = "/data/magiclapse/integer-fps.selected";
static const char camera_server[] = "/usr/lib/libdcam_camera_service_server.so";

static const struct {
    unsigned hz, selector;
    const char *exact, *stock, *intent;
} video_rates[] = {
#define ML_FPS_ROW(hz, full, stock, fraction, exact, sensor, selector) \
    {hz, selector, #full, #stock, #hz "\n"},
    ML_FPS_RATES(ML_FPS_ROW)
#undef ML_FPS_ROW
};

static const struct {
    const char *prefix;
    int full_height;
} video_geometries[] = {
#define ML_FPS_GEOMETRY(code, prefix, full_height) {prefix, full_height},
    ML_FPS_GEOMETRIES(ML_FPS_GEOMETRY)
#undef ML_FPS_GEOMETRY
};

static const char *group_rate(const char *name, int *full_height)
{
    for (size_t i = 0; i < sizeof(video_geometries) / sizeof(*video_geometries); ++i) {
        size_t length = strlen(video_geometries[i].prefix);
        if (!strncmp(name, video_geometries[i].prefix, length)) {
            *full_height = video_geometries[i].full_height;
            return name + length;
        }
    }
    return NULL;
}

/* Route a regular on-camera format selection through the chosen rate family.
 * Only the pinned server call and the existing Normal Video formats apply. */
__attribute__((visibility("default"), noinline))
int cam_event_handler_set_video_format(void *camera, const uint8_t *format)
{
    int (*original)(void *, const uint8_t *) = dlsym(RTLD_NEXT, "cam_event_handler_set_video_format");
    if (!original)
        return -1001;
    Dl_info caller = {0};
    const uintptr_t pc = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    struct stat policy;
    if (!camera || !format || !ml_integer_geometry(format[0]) ||
        !dladdr((const void *)pc, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, camera_server) || pc - (uintptr_t)caller.dli_fbase != 0x1522c0 ||
        lstat(rate_preference, &policy) || !S_ISREG(policy.st_mode) || policy.st_uid != 0 ||
        (policy.st_mode & 0777) != 0600 || policy.st_size)
        return original(camera, format);

    unsigned selected = 0;
    switch (format[1]) {
#define ML_FPS_ENUM(hz, full, stock, fraction, exact, sensor, selector) case fraction: selected = exact; break;
        ML_FPS_RATES(ML_FPS_ENUM)
#undef ML_FPS_ENUM
    default:
        return original(camera, format);
    }
    int (*get_mode)(void *, int *) = dlsym(RTLD_NEXT, "cam_event_handler_get_mode_profile");
    int mode = -1;
    if (!get_mode || get_mode(camera, &mode) || mode != 1)
        return original(camera, format);
    uint8_t request[5];
    memcpy(request, format, sizeof(request));
    request[1] = (uint8_t)selected;
    return original(camera, request);
}

__attribute__((visibility("default")))
int tc_in_calc_vsync(float fps, uint32_t *period_ns)
{
    int (*original)(float, uint32_t *) = dlsym(RTLD_NEXT, "tc_in_calc_vsync");
    if (!original)
        return 1001;
    Dl_info caller = {0};
    const void *return_address = __builtin_extract_return_addr(__builtin_return_address(0));
    if (!dladdr(return_address, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, "/usr/lib/libtimecode.so") != 0)
        return original(fps, period_ns);
    uintptr_t base = (uintptr_t)caller.dli_fbase;
    uintptr_t offset = (uintptr_t)return_address - base;
    if (offset != PROJECT_FPS_RETURN && offset != DEFAULT_VSYNC_RETURN)
        return original(fps, period_ns);
    if (offset == PROJECT_FPS_RETURN)
        unlink(project_rate);
    const char *mode = NULL;
    for (size_t i = 0; i < sizeof(video_rates) / sizeof(*video_rates); i++)
        if (fps == (float)video_rates[i].hz)
            mode = video_rates[i].intent;
    if (!mode)
        return original(fps, period_ns);

    void *context = *(void **)(base + TIMECODE_CONTEXT);
    if (!context || !period_ns)
        return 1001;
    void *counter = *(void **)((uintptr_t)context + AUDIO_COUNTER_OFFSET);
    void (*set_audio_fps)(void *, const float *) = dlsym(RTLD_NEXT, "audio_tc_counter_calc_vsync");
    if (!counter || !set_audio_fps)
        return 1001;

    unsigned rate = (unsigned)fps;
    *period_ns = (1000000000u + rate / 2) / rate;
    set_audio_fps(counter, &fps);
    if (offset == PROJECT_FPS_RETURN) {
        int project = open(project_rate, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (project >= 0) {
            size_t length = strlen(mode);
            if (write(project, mode, length) != (ssize_t)length)
                unlink(project_rate);
            close(project);
        }
    }
    return 0;
}

static const char hint[] = "/run/magiclapse-fps/timing-intent";
static const char graph_trace[] = "/run/magiclapse-fps/graph.trace";
static const char trace_enable[] = "/run/magiclapse-fps/trace.enabled";

static void trace_graph(const char *group, uint32_t selector, const char *rate)
{
    if (access(trace_enable, F_OK))
        return;
    int fd = open(graph_trace, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    struct stat info;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == 0 && info.st_size < 16384)
        dprintf(fd, "group=%s selector=0x%x intent=%.*s\n", group, selector,
                rate ? (int)strcspn(rate, "\n") : 0, rate ? rate : "");
    close(fd);
}

/* Normalize only native table lookups. The project format retains its own rational. */
__attribute__((visibility("default")))
void gst_fwrk_stream_profile_change_10bit_group_id_to_normal(const char *name, char *normalized)
{
    void (*original)(const char *, char *) = dlsym(RTLD_NEXT, "gst_fwrk_stream_profile_change_10bit_group_id_to_normal");
    if (!original)
        return;
    original(name, normalized);
    const void *address = __builtin_extract_return_addr(__builtin_return_address(0));
    Dl_info caller = {0};
    if (!normalized || !dladdr(address, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, "/usr/lib/libdcam_frwk_gst_eng.so") != 0 ||
        (uintptr_t)address - (uintptr_t)caller.dli_fbase != 0x287f4)
        return;
    int full_height;
    char *rate = (char *)group_rate(normalized, &full_height);
    if (!rate)
        return;
    for (size_t i = 0; i < sizeof(video_rates) / sizeof(*video_rates); i++) {
        size_t length = strlen(video_rates[i].exact);
        if (!strncmp(rate, video_rates[i].exact, length) &&
            (rate[length] == '\0' || rate[length] == '_')) {
            memcpy(rate, video_rates[i].stock, length);
            return;
        }
    }
}

static int project_matches(const char *expected)
{
    int fd = open("/run/magiclapse-fps/project-integer-rate", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    char rate[8];
    ssize_t size = read(fd, rate, sizeof(rate));
    close(fd);
    size_t length = strlen(expected);
    return size == (ssize_t)length && !memcmp(rate, expected, length);
}

static int read_local(uintptr_t source, void *dest, size_t size)
{
    if (!source)
        return 0;
    struct iovec local = {dest, size};
    struct iovec remote = {(void *)source, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static void publish_hint(const char *mode)
{
    if (!mode) {
        unlink(hint);
        return;
    }
    char staging[] = "/run/magiclapse-fps/property-hint.XXXXXX";
    int fd = mkostemp(staging, O_CLOEXEC);
    if (fd < 0) {
        unlink(hint);
        return;
    }
    size_t length = strlen(mode);
    ssize_t written = write(fd, mode, length);
    if (close(fd) != 0 || written != (ssize_t)length || rename(staging, hint) != 0) {
        unlink(staging);
        unlink(hint);
    }
}

__attribute__((visibility("default")))
int gst_frwk_set_property(void *element, const void *property)
{
    int (*original)(void *, const void *) = dlsym(RTLD_NEXT, "gst_frwk_set_property");
    if (!original)
        return -1001;
    const uintptr_t caller_pc = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    Dl_info caller = {0};
    if (!dladdr((const void *)caller_pc, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, "/usr/lib/libdcam_frwk_gst_eng.so") != 0 ||
        caller_pc - (uintptr_t)caller.dli_fbase != 0xdda8)
        return original(element, property);

    const uintptr_t frame = (uintptr_t)__builtin_frame_address(0);
    uintptr_t setter = 0, update[2] = {0}, name = 0, value = 0;
    uint32_t tag = 0, selector = 0;
    char group[64] = {0};
    const char *mode = NULL;
    /* The pinned wrapper's caller stores its parent FP and signed link register. */
    const uintptr_t low_va = (UINT64_C(1) << 39) - 1;
    const uintptr_t update_pc = ((uintptr_t)caller.dli_fbase + 0xc774) & low_va;
    if (read_local(frame, &setter, sizeof(setter)) && setter > frame && setter - frame <= 1024 &&
        read_local(setter, update, sizeof(update)) && update[0] > setter && update[0] - setter <= 1024 &&
        (update[1] & low_va) == update_pc && read_local(update[0] - 0x10, &name, sizeof(name)) &&
        read_local(name, group, sizeof(group) - 1) &&
        read_local((uintptr_t)property, &tag, sizeof(tag)) && tag == 0x2c &&
        read_local((uintptr_t)property + 8, &value, sizeof(value)) && read_local(value, &selector, sizeof(selector))) {
        int full_height;
        const char *rate = group_rate(group, &full_height);
        if (rate) {
            for (size_t i = 0; i < sizeof(video_rates) / sizeof(*video_rates); i++) {
                unsigned expected = full_height && video_rates[i].hz == 120 ?
                                    ML_FPS_120_4_3_SELECTOR : video_rates[i].selector;
                if (selector != expected)
                    continue;
                size_t stock_length = strlen(video_rates[i].stock);
                bool stock = !strncmp(rate, video_rates[i].stock, stock_length) &&
                             (!rate[stock_length] || !strcmp(rate + stock_length, "_viull"));
                if (!strcmp(rate, video_rates[i].exact) ||
                    (stock && project_matches(video_rates[i].intent)))
                    mode = video_rates[i].intent;
                break;
            }
        }
        trace_graph(group, selector, mode);
    }
    publish_hint(mode);
    return original(element, property);
}
