/* Apply the D-Log input format to the native profile builder output. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*builder)(void *, void *);
_Atomic int dlog_live_profile_selected;
static int profile_available;
uint16_t dlog_hlg_knots[257];

static void __attribute__((constructor)) prepare_dlog(void)
{
    static const char camera[]="/usr/bin/dji_camera3";
    char path[128];
    ssize_t size=readlink("/proc/self/exe",path,sizeof(path));
    if(size!=(ssize_t)(sizeof(camera)-1) || memcmp(path,camera,sizeof(camera)-1))return;
    static const char tuning[]="/usr/lib/camera/com.qti.tuned.ofilm_ov50h40.bin";
    float channels[3][257];
    int source=open(tuning,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(source<0)return;
    ssize_t read_size=pread(source,channels,sizeof(channels),0x32b6b83);
    close(source);
    if(read_size!=(ssize_t)sizeof(channels) || memcmp(channels[0],channels[1],sizeof(channels[0])) ||
       memcmp(channels[0],channels[2],sizeof(channels[0])))return;
    for(size_t i=0;i<257;i++) {
        float v=channels[0][i];
        if(!(v>=0 && v<=1023) || v!=(float)(uint16_t)v || (i && v<channels[0][i-1]))return;
        dlog_hlg_knots[i]=(uint16_t)v;
    }
    if(dlog_hlg_knots[0]!=0 || dlog_hlg_knots[1]!=92 || dlog_hlg_knots[60]!=765 || dlog_hlg_knots[256]!=1023)return;
    int fd=open("/run/magiclapse-dlog/ready",O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return;
    profile_available=dprintf(fd,"%ld\n",(long)getpid())>0;
    close(fd);
}

int dlog_arm_enabled(void) {
    return profile_available && (access("/run/magiclapse-dlog/armed",R_OK)==0 ||
                                 access("/run/magiclapse-dlog/pending",R_OK)==0);
}
static const char *library = "libdcam_frwk_gst_eng.so";

void gst_fwrk_stream_profile_new_stream_profile(void *result, void *record)
{
    void *object = dlopen(library, RTLD_LAZY | RTLD_NOLOAD | RTLD_LOCAL);
    builder stock = object ? (builder)dlsym(object, "gst_fwrk_stream_profile_new_stream_profile") : NULL;
    if (!stock || stock == gst_fwrk_stream_profile_new_stream_profile)
        return;
    stock(result, record);
    dlclose(object);
    static const char viull[]="video_1920x1080_2997_viull";
    static const char ordinary[]="video_1920x1080_2997";
    if(!record || !result || !dlog_arm_enabled() ||
       (memcmp(record,viull,sizeof(viull)) && memcmp(record,ordinary,sizeof(ordinary))))return;
    uint32_t flags[3];
    memcpy(flags, (uint8_t *)record + 0x84, sizeof(flags));
    if (flags[0] != 1 || flags[1] != 1 || flags[2] != 0)
        return;
    void *main_stream;
    memcpy(&main_stream, (uint8_t *)result + 4 * sizeof(void *), sizeof(main_stream));
    if (!main_stream)
        return;
    void *gst=dlopen("/usr/lib/libgstreamer-1.0.so.0",RTLD_LAZY|RTLD_NOLOAD|RTLD_LOCAL);
    if(!gst)return;
    const char *(*get_string)(const void *, const char *) = dlsym(gst,"gst_structure_get_string");
    void (*set)(void *,const char *, ...) = dlsym(gst,"gst_structure_set");
    dlclose(gst);
    if (!get_string || !set)
        return;
    const char *format=get_string(main_stream,"format");
    const char *compression=get_string(main_stream,"compression");
    const char *color=get_string(main_stream,"colorimetry");
    if (format && compression && color && !strcmp(format,"NV12_10LE32") && !strcmp(compression,"ubwc") && !strcmp(color,"bt2020-hlg")) {
        /* GLib G_TYPE_STRING is the fundamental GType 16 shifted by two. */
        set(main_stream,"format",(unsigned long)64,"P010_10LE","compression",(unsigned long)64,"none",NULL);
        atomic_store(&dlog_live_profile_selected,1);
        fputs("magiclapse-dlog: main HLG profile negotiated as P010\n",stderr);
    }
}
