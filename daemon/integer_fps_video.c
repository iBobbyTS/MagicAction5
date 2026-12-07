#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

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
    if (fps != 30.0f && fps != 60.0f)
        return original(fps, period_ns);

    void *context = *(void **)(base + TIMECODE_CONTEXT);
    if (!context || !period_ns)
        return 1001;
    void *counter = *(void **)((uintptr_t)context + AUDIO_COUNTER_OFFSET);
    void (*set_audio_fps)(void *, const float *) = dlsym(RTLD_NEXT, "audio_tc_counter_calc_vsync");
    if (!counter || !set_audio_fps)
        return 1001;

    *period_ns = fps == 30.0f ? 33333333u : 16666667u;
    set_audio_fps(counter, &fps);
    const char *mode = fps == 30.0f ? "30\n" : "60\n";
    if (offset == PROJECT_FPS_RETURN) {
        int project = open(project_rate, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (project >= 0) {
            if (write(project, mode, 3) != 3)
                unlink(project_rate);
            close(project);
        }
    }
    return 0;
}

static const char hint[] = "/run/magiclapse-fps/timing-intent";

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
    static const char prefix[] = "video_3840x2160_";
    if (strncmp(normalized, prefix, sizeof(prefix) - 1) != 0)
        return;
    char *rate = normalized + sizeof(prefix) - 1;
    if (!strncmp(rate, "3000", 4) && (rate[4] == '\0' || rate[4] == '_'))
        memcpy(rate, "2997", 4);
    else if (!strncmp(rate, "6000", 4) && (rate[4] == '\0' || rate[4] == '_'))
        memcpy(rate, "5994", 4);
}

static int project_matches(const char *expected)
{
    int fd = open("/run/magiclapse-fps/project-integer-rate", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    char rate[4];
    ssize_t size = read(fd, rate, sizeof(rate));
    close(fd);
    return size == 3 && !memcmp(rate, expected, 3);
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
    ssize_t written = write(fd, mode, 3);
    if (close(fd) != 0 || written != 3 || rename(staging, hint) != 0) {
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
        if (selector == 0x130f && (strcmp(group, "video_3840x2160_3000") == 0 ||
            ((strcmp(group, "video_3840x2160_2997") == 0 || strcmp(group, "video_3840x2160_2997_viull") == 0) && project_matches("30\n"))))
            mode = "30\n";
        if (selector == 0x130c && (strcmp(group, "video_3840x2160_6000") == 0 ||
            (strcmp(group, "video_3840x2160_5994") == 0 && project_matches("60\n"))))
            mode = "60\n";
    }
    publish_hint(mode);
    return original(element, property);
}
