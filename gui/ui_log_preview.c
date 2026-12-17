/* Native preview assist is authoritative. For a custom LUT the ISP must
 * produce flat Log; only the two hardware video planes do the restoration. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include "../daemon/video/color/video_color_state.h"
#include <dlfcn.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

static struct {
    int (*get_switch)(void *), (*get_init_switch)(void *);
    void *control_auto, *control_class;
    int (*display_assist)(int,int);
    int (*enter_assist)(int);
    uint8_t (*playing)(void *);
    int output;
    int bound;
} preview;
static _Atomic int view_mode, lut_available, lut_request, retry_assist;
static _Atomic int hdr_available, dlog_hdr_available, hdr_offer, hdr_marker_seen;
static _Atomic int live_carrier;

/* Keep the stock switch, persistence and notifications. Suppress only the
 * redundant Wayland enter request (including late confirmations) while
 * a live custom preview owns restoration. Never filter exit requests. */
static int enter_display_assist(int output)
{
    if (output == preview.output && atomic_load(&live_carrier) &&
        atomic_load(&lut_available) && ml_active_video_color() != ML_COLOR_STOCK)
        return 0;
    return preview.enter_assist(output);
}

static void prepare_display_assist(int front)
{
    /* attach_extension has verified this GUI executable. Its only caller
     * of the enter slot is gui_service_set_dlogm_control(output, true). */
    Dl_info image;
    long size = sysconf(_SC_PAGESIZE);
    if (size <= 0 || !dladdr((void *)preview.display_assist, &image) ||
        (uintptr_t)preview.display_assist - (uintptr_t)image.dli_fbase !=
            (front ? 0x47d810 : 0x49db20))
        return;
    int (**slot)(int) = (void *)((uintptr_t)image.dli_fbase + (front ? 0x33c8e18 : 0x39369b8));
    preview.enter_assist = dlsym(RTLD_DEFAULT, "display_controller_enter_dlogm_control");
    if (!preview.enter_assist || *slot != preview.enter_assist)
        return;
    void *page = (void *)((uintptr_t)slot & ~((uintptr_t)size - 1));
    if (mprotect(page, size, PROT_READ | PROT_WRITE))
        return;
    __atomic_store_n(slot, enter_display_assist, __ATOMIC_RELEASE);
    if (mprotect(page, size, PROT_READ)) {
        __atomic_store_n(slot, preview.enter_assist, __ATOMIC_RELEASE);
        (void)mprotect(page, size, PROT_READ);
    }
}

/* HDR is a live preview choice shared by both screens.  It lives in the
 * video runtime tmpfs, never in saved settings, and is removed as soon as
 * the choice ceases to be valid (including entry to playback). */
static int hdr_marker(void)
{
    struct stat st;
    if (lstat(ML_LOG_RUNTIME "preview-hdr", &st) || !S_ISREG(st.st_mode) || st.st_uid)
        return 0;
    int fd = open(ML_LOG_RUNTIME "preview-hdr", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return 0;
    char value[3] = {0};
    ssize_t count = read(fd, value, sizeof(value));
    close(fd);
    return count > 0 && value[0] == '1';
}

static int write_hdr_marker(void)
{
    const char *path = ML_LOG_RUNTIME "preview-hdr";
    char temp[96];
    snprintf(temp, sizeof(temp), "%s.%ld", path, (long)getpid());
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return 0;
    ssize_t count = write(fd, "1\n", 2);
    close(fd);
    if (count == 2 && rename(temp, path) == 0)
        return 1;
    unlink(temp);
    return 0;
}

void ml_prepare_log_preview(int front)
{
    preview.control_auto = dlsym(RTLD_DEFAULT, "DeviceSystemgDLogMControl");
    preview.control_class = dlsym(RTLD_DEFAULT, "__vmt_DeviceSystemDLogMControl");
    preview.get_switch = dlsym(RTLD_DEFAULT, "DeviceSystemDLogMControl_OnGetSwitch");
    preview.get_init_switch = dlsym(RTLD_DEFAULT, "DeviceSystemDLogMControl_OnGetInitSwitch");
    preview.display_assist = dlsym(RTLD_DEFAULT, "gui_service_set_dlogm_control");
    preview.playing = dlsym(RTLD_DEFAULT, "ArchwayCamera_IsPlayBack");
    preview.output = front;
    preview.bound = preview.control_auto && preview.control_class && preview.get_switch &&
        preview.get_init_switch && parameter_ew.ready;
    if (preview.bound && preview.display_assist && preview.playing)
        prepare_display_assist(front);
}

void ml_sync_log_preview(int carrier)
{
    if (!preview.bound) {
        atomic_store(&hdr_offer, 0);
        return;
    }
    int mode = ML_PREVIEW_STOCK;
    int playing = preview.playing && preview.playing(NULL);
    atomic_store(&live_carrier, carrier && !playing);
    int profile = atomic_load(&ml_status.video_color_active);
    int hdr = 0;
    int supported = (profile == ML_COLOR_CLOG2 && atomic_load(&hdr_available)) ||
                    (profile == ML_COLOR_DLOG && atomic_load(&dlog_hdr_available));
    int offered = carrier && !playing && supported &&
                  preview.playing && preview.display_assist && atomic_load(&lut_available);
    atomic_store(&hdr_offer, offered);
    if (atomic_load(&hdr_marker_seen)) {
        if (offered)
            hdr = 1;
        else if (atomic_exchange(&hdr_marker_seen, 0))
            (void)unlink(ML_LOG_RUNTIME "preview-hdr");
    }
    if (carrier && !playing) {
        void *model = parameter_ew.auto_object(preview.control_auto, preview.control_class);
        if (!model && !hdr)
            return;
        if (model) {
            int value = preview.get_switch(model);
            if (!value)
                value = preview.get_init_switch(model);
            if (value == 1 || value == 2)
                mode = value == 1 ? ML_PREVIEW_SDR : ML_PREVIEW_FLAT;
        }
    }
    if (hdr)
        mode = 3;
    int lut = mode == ML_PREVIEW_SDR && preview.display_assist && preview.playing &&
              atomic_load(&lut_available) ? profile : ML_COLOR_STOCK;
    if (hdr)
        lut = 3;
    int previous = atomic_exchange(&view_mode, mode);
    int prior_lut = atomic_exchange(&lut_request, lut);
    int retry = atomic_exchange(&retry_assist, 0);
    if (lut && (!prior_lut || retry))
        preview.display_assist(preview.output + 1, 0);
    else if (!lut && prior_lut && mode == ML_PREVIEW_SDR)
        preview.display_assist(preview.output + 1, 1);
    if (previous != mode || prior_lut != lut)
        ml_wake_command_worker();
}

int ml_log_preview_mode(void)
{
    return atomic_load(&view_mode);
}

int ml_log_preview_hdr_available(void)
{
    return atomic_load(&hdr_offer);
}

int ml_log_preview_selection(void)
{
    int mode = atomic_load(&view_mode);
    return mode == 3 ? 2 : mode == ML_PREVIEW_SDR ? 1 : 0;
}

int ml_log_preview_select_hdr(int enabled)
{
    if (!enabled) {
        (void)unlink(ML_LOG_RUNTIME "preview-hdr");
        atomic_store(&hdr_marker_seen, 0);
        return 1;
    }
    if (!atomic_load(&hdr_offer))
        return 0;
    int written = write_hdr_marker();
    if (written)
        atomic_store(&hdr_marker_seen, 1);
    return written;
}

static int fresh_marker(const char *path, time_t now, struct stat *st)
{
    return !lstat(path, st) && S_ISREG(st->st_mode) && st->st_uid == 0 &&
           st->st_mtime <= now && now - st->st_mtime < 4;
}

void ml_refresh_log_preview(void)
{
    if (!preview.bound)
        return;
    const char *path = preview.output ? ML_PREVIEW_FRONT : ML_PREVIEW_REAR;
    int ready = access(ML_PREVIEW_READY, R_OK) == 0;
    struct stat st;
    time_t now = time(NULL);
    int available = ready && fresh_marker(ML_LOG_RUNTIME "lut-ready", now, &st);
    atomic_store(&lut_available, available);
    struct stat hdr_st;
    atomic_store(&hdr_available, available && fresh_marker(ML_LOG_RUNTIME "hdr-ready", now, &hdr_st));
    atomic_store(&dlog_hdr_available, available && fresh_marker(ML_LOG_RUNTIME "dlog-hdr-ready", now, &hdr_st));
    atomic_store(&hdr_marker_seen, hdr_marker());
    static long long last_retry;
    if (available && st.st_size > 0 && st.st_size < 24) {
        int marker = open(ML_LOG_RUNTIME "lut-ready", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (marker >= 0) {
            char value[24] = {0};
            long long token;
            if (read(marker, value, sizeof(value) - 1) == st.st_size &&
                sscanf(value, "%lld", &token) == 1 && token != last_retry) {
                last_retry = token;
                atomic_store(&retry_assist, 1);
            }
            close(marker);
        }
    }
    static int published, published_lut;
    int lut = atomic_load(&lut_request);
    int mode = ready ? (lut ? ML_PREVIEW_FLAT : ml_log_preview_mode()) : ML_PREVIEW_STOCK;
    if (mode == ML_PREVIEW_STOCK) {
        if (published && (!unlink(path) || access(path, F_OK)))
            published = ML_PREVIEW_STOCK;
    } else if (mode != published || lut != published_lut || access(path, R_OK)) {
        char temp[96];
        snprintf(temp, sizeof(temp), "%s.%ld", path, (long)getpid());
        int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0)
            return;
        int written = dprintf(fd, "%ld %d %d\n", (long)getpid(), mode, lut);
        close(fd);
        if (written > 0 && rename(temp, path) == 0) {
            published = mode;
            published_lut = lut;
        } else
            unlink(temp);
    }
}
