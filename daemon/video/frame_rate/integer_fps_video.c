#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "integer_fps_rates.h"

/* Only the dji_camera3 application uses these generated profiles. */
static const char stock_path[] = "/system/etc/gst_frwk_sp.json";
static const char candidate_path[] = "/run/magicaction5-fps/gst-frwk-candidate.json";
static const char required_caller[] = "libdcam_frwk_gst_eng.so";
static const char stock_usf[] = "/system/etc/dji_default_camera_ov50h40_us.json";
static const char stock_usf_link[] = "/data/camera/dji_default_camera_us_json_link";
static const char current_usf[] = "/data/camera/dji_current_camera_ov50h40_us.json";
static const char candidate_usf[] = "/run/magicaction5-fps/default-usf-candidate.json";
static const char candidate_current[] = "/run/magicaction5-fps/current-usf-candidate.json";
static const char required_usf_caller[] = "libdcam_usm_v2.so";

__attribute__((visibility("default"), noinline))
int plugins_init(const char *filename)
{
    int (*original)(const char *) = dlsym(RTLD_NEXT, "plugins_init");
    if (!original)
        return -ENOSYS;
    Dl_info caller = {0};
    const void *address = __builtin_extract_return_addr(__builtin_return_address(0));
    static const char candidate[] = "/run/magicaction5-fps/plugins-candidate.conf";
    struct stat info;
    if (filename && !strcmp(filename, "/system/etc/plugins.conf") &&
        dladdr(address, &caller) && caller.dli_fname &&
        !strcmp(caller.dli_fname, "/usr/bin/dji_camera3") &&
        (uintptr_t)address - (uintptr_t)caller.dli_fbase == 0xd29c &&
        !lstat(candidate, &info) && S_ISREG(info.st_mode) && info.st_uid == 0 &&
        (info.st_mode & 0777) == 0600 && info.st_size > 0 && info.st_size < 128 * 1024)
        return original(candidate);
    return original(filename);
}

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

static const char project_rate[] = "/run/magicaction5-fps/project-integer-rate";
static const char rate_preference[] = "/data/magicaction5/integer-fps.selected";
static const char camera_server[] = "/usr/lib/libdcam_camera_service_server.so";

static bool prefer_integer_rate(void)
{
    struct stat policy;
    return !lstat(rate_preference, &policy) && S_ISREG(policy.st_mode) &&
           policy.st_uid == 0 && (policy.st_mode & 0777) == 0600 && !policy.st_size;
}

static pthread_mutex_t exact_240_lock = PTHREAD_MUTEX_INITIALIZER;
static bool exact_240_available;

/* The frozen AC204 has no exact 240 enum. Its unused P180 row is shared by
 * the format setter, getter and status notifications. Keep the stock P240
 * row for 240000/1001 and use the spare row only in 1080p Normal Video. */
static bool install_exact_240(void)
{
    void *symbol = dlsym(RTLD_NEXT, "cam_event_handler_set_video_format");
    Dl_info image;
    if (!symbol || !dladdr(symbol, &image) || strcmp(image.dli_fname, camera_server) ||
        (uintptr_t)symbol - (uintptr_t)image.dli_fbase != 0xa1270)
        return false;
    static const uint32_t stock[] = {ML_FPS_240_EXACT_ENUM, 180000, 1001};
    uint32_t *row = (void *)((uintptr_t)image.dli_fbase + 0x219338 + ML_FPS_240_EXACT_ENUM * sizeof(stock));
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || memcmp(row, stock, sizeof(stock)))
        return false;
    uintptr_t page = (uintptr_t)row & ~((uintptr_t)page_size - 1);
    if ((uintptr_t)row - page + sizeof(stock) > (uintptr_t)page_size ||
        mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_WRITE))
        return false;
    row[1] = 240000;
    row[2] = 1000;
    if (mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC) == 0)
        return true;
    memcpy(row, stock, sizeof(stock));
    (void)mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC);
    return false;
}

static bool prepare_exact_240(void)
{
    pthread_mutex_lock(&exact_240_lock);
    if (!exact_240_available)
        exact_240_available = install_exact_240();
    bool available = exact_240_available;
    pthread_mutex_unlock(&exact_240_lock);
    return available;
}

/* On service startup USM restores the rational before the first Binder
 * set_video_format. Initialize before publishing that format to the displays. */
__attribute__((visibility("default")))
int cam_event_handler_camdev_notify_handler(void *device, void *camera, uint32_t event,
                                           const uint8_t *payload, uint32_t length)
{
    int (*original)(void *, void *, uint32_t, const uint8_t *, uint32_t) =
        dlsym(RTLD_NEXT, "cam_event_handler_camdev_notify_handler");
    if (!original)
        return -ENOSYS;
    static const uint8_t exact[] = {ML_FPS_1080P, 0x80, 0xa9, 0x03, 0, 0xe8, 0x03, 0, 0};
    if (length == 26 && payload && !memcmp(payload, exact, sizeof(exact)) && !prepare_exact_240())
        return -EINVAL;
    return original(device, camera, event, payload, length);
}

/* The DUSS status protocol only has the nominal P240 label. Keep the actual
 * rational in the camera, sensor and muxer, and translate the status label. */
__attribute__((visibility("default")))
uint8_t camduss_proxy_get_fps_enum_from_rational(void *proxy, const void *rational)
{
    uint8_t (*original)(void *, const void *) =
        dlsym(RTLD_NEXT, "camduss_proxy_get_fps_enum_from_rational");
    if (!original)
        return UINT8_MAX;
    static const uint32_t exact[] = {240000, 1000};
    static const uint32_t stock[] = {240000, 1001};
    if (rational && !memcmp(rational, exact, sizeof(exact)))
        rational = stock;
    return original(proxy, rational);
}

/* Native recording storage translates the graph's hundredths back to a rational. */
__attribute__((visibility("default")))
void camdev_get_rational_fps_from_dcam_fps(unsigned rate, uint32_t *numerator, uint32_t *denominator)
{
    if (rate == 24000 && numerator && denominator && prepare_exact_240()) {
        *numerator = 240000;
        *denominator = 1000;
        return;
    }
    void (*original)(unsigned, uint32_t *, uint32_t *) =
        dlsym(RTLD_NEXT, "camdev_get_rational_fps_from_dcam_fps");
    if (original)
        original(rate, numerator, denominator);
}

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
    {"video_1080x1920_", 0}, {"video_1512x2688_", 0},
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

/* Route on-camera format selections within the supported stock profiles. */
__attribute__((visibility("default"), noinline))
int cam_event_handler_set_video_format(void *camera, const uint8_t *format)
{
    int (*original)(void *, const uint8_t *) = dlsym(RTLD_NEXT, "cam_event_handler_set_video_format");
    if (!original)
        return -1001;
    Dl_info caller = {0};
    const uintptr_t pc = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    if (!camera || !format ||
        !dladdr((const void *)pc, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, camera_server) || pc - (uintptr_t)caller.dli_fbase != 0x1522c0)
        return original(camera, format);

    bool exact_240 = format[1] == ML_FPS_240_EXACT_ENUM;
    unsigned selected = 0, hz = 0;
    switch (format[1]) {
    case ML_FPS_240_EXACT_ENUM: hz = 240; break;
#define ML_FPS_ENUM(rate, full, stock, fraction, exact, sensor, selector) \
    case fraction: selected = exact; hz = rate; break;
        ML_FPS_RATES(ML_FPS_ENUM)
#undef ML_FPS_ENUM
    default:
        return original(camera, format);
    }
    if (!exact_240 && !prefer_integer_rate())
        return original(camera, format);
    int (*get_mode)(void *, int *) = dlsym(RTLD_NEXT, "cam_event_handler_get_mode_profile");
    int mode = -1;
    if (!get_mode || get_mode(camera, &mode) || !ml_fps_mode_format(mode, format[0], hz) ||
        (hz == 240 && !prepare_exact_240()))
        return exact_240 ? -EINVAL : original(camera, format);
    if (exact_240)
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

static const char hint[] = "/run/magicaction5-fps/timing-intent";
static const char graph_trace[] = "/run/magicaction5-fps/graph.trace";
static const char trace_enable[] = "/run/magicaction5-fps/trace.enabled";

static void trace_graph(const char *group, const char *requested, uint32_t selector, const char *rate)
{
    if (access(trace_enable, F_OK))
        return;
    int fd = open(graph_trace, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    struct stat info;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == 0 && info.st_size < 16384)
        dprintf(fd, "group=%s requested=%s selector=0x%x intent=%.*s\n", group, requested, selector,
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
    int fd = open("/run/magicaction5-fps/project-integer-rate", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    char rate[8];
    ssize_t size = read(fd, rate, sizeof(rate));
    close(fd);
    size_t length = strlen(expected);
    return size == (ssize_t)length && !memcmp(rate, expected, length);
}

static bool known_record_suffix(const char *suffix)
{
    return !*suffix || !strcmp(suffix, "_viull") || !strcmp(suffix, "_smart-track") ||
           !strcmp(suffix, "_lowlight") || !strcmp(suffix, "_slowmotion") ||
           !strcmp(suffix, "_hyperlapse");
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
    char staging[] = "/run/magicaction5-fps/property-hint.XXXXXX";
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
    char requested[64] = {0};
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
        /* At 0xc620 the first argument is the live stream group and the
         * second a stock table row. The group keeps its unaliased request. */
        uintptr_t live_group = 0, requested_name = 0;
        if (read_local(update[0] - 8, &live_group, sizeof(live_group)) && live_group &&
            read_local(live_group + 0x1a8, &requested_name, sizeof(requested_name))) {
            (void)read_local(requested_name, requested, sizeof(requested) - 1);
        }
        int full_height;
        const char *rate = group_rate(group, &full_height);
        int requested_full_height;
        const char *requested_rate = group_rate(requested, &requested_full_height);
        if (rate) {
            size_t digits = strcspn(rate, "_");
            const char *suffix = rate + digits;
            bool night = !strcmp(suffix, "_lowlight");
            bool slow = !strcmp(suffix, "_slowmotion");
            for (size_t i = 0; i < sizeof(video_rates) / sizeof(*video_rates); i++) {
                if (!known_record_suffix(suffix))
                    break;
                unsigned expected = video_rates[i].selector;
                if (video_rates[i].hz == 120 && (full_height || slow))
                    expected = ML_FPS_120_4_3_SELECTOR;
                if (night)
                    expected = ml_night_sensor_selector(video_rates[i].hz);
                if (selector != expected)
                    continue;
                bool stock = digits == strlen(video_rates[i].stock) &&
                             !memcmp(rate, video_rates[i].stock, digits);
                bool exact = digits == strlen(video_rates[i].exact) &&
                             !memcmp(rate, video_rates[i].exact, digits);
                size_t requested_digits = requested_rate ? strcspn(requested_rate, "_") : 0;
                bool exact_request = requested_digits == strlen(video_rates[i].exact) &&
                                     requested_rate - requested == rate - group &&
                                     !memcmp(requested, group, (size_t)(rate - group)) &&
                                     !memcmp(requested_rate, video_rates[i].exact, requested_digits);
                if (exact || (stock && (exact_request ||
                              (prefer_integer_rate() && project_matches(video_rates[i].intent)))))
                    mode = video_rates[i].intent;
                break;
            }
        }
        trace_graph(group, requested, selector, mode);
    }
    publish_hint(mode);
    return original(element, property);
}
