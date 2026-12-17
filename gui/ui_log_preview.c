/* Native preview assist is authoritative. For a custom LUT the ISP must
 * produce flat Log; only the two hardware video planes do the restoration. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include "../daemon/video/color/video_color_state.h"
#include <dlfcn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>

static struct {
    int (*get_switch)(void *), (*get_init_switch)(void *);
    void *control_auto, *control_class;
    int (*display_assist)(int,int);
    uint8_t (*playing)(void *);
    int output;
    int bound;
} preview;
static _Atomic int view_mode, lut_available, lut_request, retry_assist;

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
}

void ml_sync_log_preview(int carrier)
{
    if (!preview.bound)
        return;
    int mode = ML_PREVIEW_STOCK;
    if (carrier && (!preview.playing || !preview.playing(NULL))) {
        void *model = parameter_ew.auto_object(preview.control_auto, preview.control_class);
        if (!model)
            return;
        int value = preview.get_switch(model);
        if (!value)
            value = preview.get_init_switch(model);
        if (value == 1 || value == 2)
            mode = value == 1 ? ML_PREVIEW_SDR : ML_PREVIEW_FLAT;
    }
    int profile = atomic_load(&ml_status.video_color_active);
    int lut = mode == ML_PREVIEW_SDR && preview.display_assist && preview.playing &&
              atomic_load(&lut_available) ? profile : ML_COLOR_STOCK;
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

void ml_refresh_log_preview(void)
{
    if (!preview.bound)
        return;
    const char *path = preview.output ? ML_PREVIEW_FRONT : ML_PREVIEW_REAR;
    int ready = access(ML_PREVIEW_READY, R_OK) == 0;
    struct stat st;
    time_t now = time(NULL);
    atomic_store(&lut_available, ready && !lstat(ML_LOG_RUNTIME "lut-ready", &st) &&
                 S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_mtime <= now && now - st.st_mtime < 4);
    static long long last_retry;
    if (atomic_load(&lut_available) && st.st_size > 0 && st.st_size < 24) {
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
