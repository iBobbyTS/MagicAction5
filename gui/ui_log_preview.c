/* Publish the native preview-assist setting for the viewfinder ISP. The same
 * native D-Log M display mode stays active across all three color choices. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include "../daemon/video/color/video_color_state.h"
#include <dlfcn.h>
#include <stdio.h>

static struct {
    int (*get_switch)(void *), (*get_init_switch)(void *);
    void *control_auto, *control_class;
    int output;
    int bound;
} preview;
static _Atomic int view_mode;

void ml_prepare_log_preview(int front)
{
    preview.control_auto = dlsym(RTLD_DEFAULT, "DeviceSystemgDLogMControl");
    preview.control_class = dlsym(RTLD_DEFAULT, "__vmt_DeviceSystemDLogMControl");
    preview.get_switch = dlsym(RTLD_DEFAULT, "DeviceSystemDLogMControl_OnGetSwitch");
    preview.get_init_switch = dlsym(RTLD_DEFAULT, "DeviceSystemDLogMControl_OnGetInitSwitch");
    preview.output = front;
    preview.bound = preview.control_auto && preview.control_class && preview.get_switch &&
        preview.get_init_switch && parameter_ew.ready;
}

void ml_sync_log_preview(int carrier)
{
    if (!preview.bound)
        return;
    int mode = ML_PREVIEW_STOCK;
    if (carrier) {
        void *model = parameter_ew.auto_object(preview.control_auto, preview.control_class);
        if (!model)
            return;
        int value = preview.get_switch(model);
        if (!value)
            value = preview.get_init_switch(model);
        if (value == 1 || value == 2)
            mode = value == 1 ? ML_PREVIEW_SDR : ML_PREVIEW_FLAT;
    }
    int previous = atomic_exchange(&view_mode, mode);
    if (previous != mode)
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
    static int published;
    int mode = ready ? ml_log_preview_mode() : ML_PREVIEW_STOCK;
    if (mode == ML_PREVIEW_STOCK) {
        if (published && (!unlink(path) || access(path, F_OK)))
            published = ML_PREVIEW_STOCK;
    } else if (mode != published || access(path, R_OK)) {
        char temp[96];
        snprintf(temp, sizeof(temp), "%s.%ld", path, (long)getpid());
        int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0)
            return;
        int written = dprintf(fd, "%ld %d\n", (long)getpid(), mode);
        close(fd);
        if (written > 0 && rename(temp, path) == 0)
            published = mode;
        else
            unlink(temp);
    }
}
