/* magicaction5 GUI 插件 — 包装原厂图像加载插件获得 GUI 进程内执行权，
   在原生设置列表插入「间隔拍摄」入口并渲染控制面板。
   后屏完整路径继承自 action-control。 */
#define _GNU_SOURCE
#include "magicaction5.h"
#include "dng_preview.h"
#include "sha256.h"
#include "../daemon/photo/live_photo/live_photo_capture.h"
#include "../daemon/video/color/video_color_state.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef ML_REAL_IMAGE_PLUGIN
#define ML_REAL_IMAGE_PLUGIN "/usr/lib/libgui_image_loader.so"
#endif
#define ML_DAEMON_DIR "/run/magicaction5"
#define ML_REAR_STATE "/run/magicaction5-gui"
#define ML_FRONT_STATE "/run/magicaction5-gui-front"

MlStatus ml_status;
char ml_ui_debug[65536];
_Atomic int ml_ui_debug_ready;
const int ml_intervals[]={5,10,20,30,60,120,240};
const int ml_interval_count=(int)(sizeof(ml_intervals)/sizeof(ml_intervals[0]));

static pthread_once_t real_once=PTHREAD_ONCE_INIT, attach_once=PTHREAD_ONCE_INIT;
static int (*real_create)(const char *,void **);
static void *real_library,*ew_context;
static const uint32_t *ew_update_cycle;
static int menu_mode,front_display,dng_playback;
static char state_dir[256];
static _Atomic int attached;
static int command_wake_fd=-1;

static void load_original(void) {
    real_library=dlopen(ML_REAL_IMAGE_PLUGIN,RTLD_NOW|RTLD_LOCAL|RTLD_NODELETE);
    if(real_library)real_create=(int (*)(const char *,void **))dlsym(real_library,"gui_image_loader_create");
    if(!real_create)fprintf(stderr,"magicaction5-gui: original image plugin unavailable: %s\n",dlerror());
}

static void user_event(void *unused,int32_t *changed) {
    (void)unused;
    atomic_fetch_add_explicit(&ml_status.callback_ticks,1,memory_order_relaxed);
    if(ew_update_cycle)atomic_store(&ml_status.ew_update_cycle,*ew_update_cycle);
    long tid=syscall(SYS_gettid);
    long expected=0;
    atomic_compare_exchange_strong(&ml_status.callback_tid,&expected,tid);
    if(expected && expected!=tid){atomic_store(&ml_status.error,4);return;}
    if(!front_display) {
        void *root=NULL;
        memcpy(&root,ew_context,sizeof(root));
        atomic_store(&ml_status.root_ready,root!=NULL);
    }
    if(menu_mode) {
        ml_ui_tick(ew_context,changed);
        if(!front_display)ml_prepare_bracket();
    }
}

/* —— 文件小工具：原子写（临时+改名）、读小文件 —— */
static int write_file_atomic(const char *path,const char *data,int len) {
    char tmp[320];
    snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    int fd=open(tmp,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return -1;
    ssize_t w=write(fd,data,(size_t)len);
    close(fd);
    if(w!=len){unlink(tmp);return -1;}
    return rename(tmp,path);
}

/* 解析 daemon status.json 中的整数键（最小化解析，键序由 daemon 固定） */
static int parse_status(const char *body,const char *key,int *out) {
    char pat[48];
    snprintf(pat,sizeof(pat),"\"%s\":",key);
    const char *p=strstr(body,pat);
    if(!p)return -1;
    p+=strlen(pat);
    *out=(int)strtol(p,(char **)NULL,10);
    return 0;
}

/* float 版（next_at，monotonic 秒）→ 微秒 */
static int parse_status_float_us(const char *body,const char *key,long *out) {
    char pat[48];
    snprintf(pat,sizeof(pat),"\"%s\":",key);
    const char *p=strstr(body,pat);
    if(!p)return -1;
    *out=(long)(strtod(p+strlen(pat),NULL)*1000000.0);
    return 0;
}

static int read_small(const char *path,char *buf,int cap) {
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return -1;
    ssize_t n=read(fd,buf,(size_t)(cap-1));
    close(fd);
    if(n<=0)return -1;
    buf[n]=0;
    return (int)n;
}

int ml_single_photo_selected(void) {
    char selection[3];
    return read_small(ML_LIVE_BURST,selection,sizeof(selection))==1 && selection[0]=='0';
}

void ml_wake_command_worker(void) {
    if(command_wake_fd>=0) {
        const uint64_t one=1;
        (void)write(command_wake_fd,&one,sizeof(one)); /* 非阻塞；已有唤醒时不必排第二次 */
    }
}

void ml_request_enable(int enabled) {
    atomic_store(&ml_status.enable_request,enabled);
    ml_wake_command_worker();
}

void ml_request_bracket_enable(int enabled) {
    atomic_store(&ml_status.bracket_enable_request,enabled);
    ml_wake_command_worker();
}

void ml_request_live_enable(int enabled) {
    atomic_store(&ml_status.live_enable_request,enabled);
    ml_wake_command_worker();
}

void ml_request_photo_format(int format) {
    atomic_store(&ml_status.photo_format_request,format);
    ml_wake_command_worker();
}

void ml_request_fps_mode(int integer) {
    atomic_store(&ml_status.fps_mode_request,integer);
    ml_wake_command_worker();
}

void ml_request_photo_hdr(int enabled) {
    atomic_store(&ml_status.photo_hdr_request,enabled);
    ml_wake_command_worker();
}

void ml_request_video_color(int selection) {
    atomic_store(&ml_status.video_color_request,selection);
    ml_wake_command_worker();
}

/* Enable and video color use a completion ACK to refresh their live state. */
static int send_daemon(const char *command,int wait_for_ack) {
    int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if(fd<0)return 0;
    struct sockaddr_un server={.sun_family=AF_UNIX,.sun_path=ML_DAEMON_DIR "/command.sock"};
    int sent=0;
    struct sockaddr_un local={.sun_family=AF_UNIX};
    if((!wait_for_ack || !bind(fd,(struct sockaddr *)&local,sizeof(local.sun_family))) &&
       !connect(fd,(const struct sockaddr *)&server,sizeof(server))) {
        size_t len=strlen(command);
        sent=send(fd,command,len,0)==(ssize_t)len;
        if(sent && wait_for_ack) {
            struct pollfd reply={fd,POLLIN,0};
            (void)poll(&reply,1,200);
        }
    }
    close(fd);
    return sent;
}

int ml_trigger_bracket(uint64_t timestamp) {
    char command[40];
    snprintf(command,sizeof(command),"bracket %llu",(unsigned long long)timestamp);
    int sent=send_daemon(command,0);
    if(sent)ml_wake_command_worker();
    return sent;
}

static void *report_worker(void *unused) {
    (void)unused;
    char target[320],control[320];
    snprintf(target,sizeof(target),"%s/status.json",state_dir);
    snprintf(control,sizeof(control),"%s/command",state_dir);
    static char last_status[1024];int last_len=-1;
    int status_fail=0;
    if(!front_display)mkdir(ML_DAEMON_DIR,0777);
    /* 自启兜底：/etc 是 automount overlay，开机 systemd 扫描 unit 时只看到
       只读底层（无 magicaction5），wants 自启永不生效；GUI 起来时 overlay 已挂载，
       此处幂等 start 一次保证 daemon 常驻（已 active 则为空操作） */
    if(!front_display && system("systemctl start magicaction5.service >/dev/null 2>&1")){}
    if(!front_display && access("/data/magicaction5/preview-compaction.enabled",F_OK)==0)
        (void)system("systemctl --no-block start magicaction5-preview.service >/dev/null 2>&1");
    int video_color_restore_requested=0;
    /* Both screens consume the same atomic armed/preview-hdr changes.
       Wake the other worker as well; retain periodic recovery on old state. */
    int color_fd=inotify_init1(IN_CLOEXEC|IN_NONBLOCK);
    int color_watch=-1;
    for(;;) {
        /* QMMF owns this directory. A service reload removes the watch
           even though the GUI and its inotify descriptor both survive. */
        if(color_fd>=0 && color_watch<0)
            color_watch=inotify_add_watch(color_fd,ML_LOG_RUNTIME,IN_MOVED_TO|IN_DELETE);
        if(front_display) {
            char rear[1024];
            int bracket_hook=0;
            if(read_small(ML_REAR_STATE "/status.json",rear,sizeof(rear))>0)
                parse_status(rear,"bracket_hook",&bracket_hook);
            atomic_store(&ml_status.bracket_hooked,bracket_hook);
        }
        /* 1) GUI 侧状态报告（试跑/验证工具读） */
        ml_sample_heat();
        char buffer[sizeof(last_status)];
        int n=snprintf(buffer,sizeof(buffer),
            "{\"pid\":%ld,\"attached\":%d,\"ticks\":%lu,\"cycle\":%u,\"tid\":%ld,\"root_ready\":%d,"
            "\"panel\":%d,\"menu\":%d,\"clicks\":%d,\"entries\":%d,\"closes\":%d,\"menu_loads\":%d,"
            "\"native_items\":%d,\"w\":%d,\"h\":%d,\"control\":%d,\"touch_hits\":%d,\"cmd_result\":%d,"
            "\"error\":%d,\"running\":%d,\"frames\":%d,\"interval\":%d,\"interval_idx\":%d,"
            "\"param\":%d,\"pclicks\":%d,\"shutter\":%d,\"enabled\":%d,\"nextus\":%ld,\"photo\":%d,"
            "\"video_log_ready\":%d,\"video_color_active\":%d,\"video_color_menu\":%d,\"clog2_ready\":%d,\"log_preview\":%d,"
            "\"bracket_hook\":%d,\"bracket\":%d,\"bracket_running\":%d,\"bracket_frames\":%d,\"bracket_result\":%d,\"burst_blocked\":%d,"
            "\"live_ready\":%d,\"live_photo\":%d,\"live_blocked\":%d,\"native_heif_ready\":%d,\"native_heif\":%d,\"photo_hdr\":%d,"
            "\"thermal_load\":%d,\"thermal_sensor\":%d,\"thermal_warning\":%d,\"proxy_restore\":%d,\"proxy_record\":%d}\n",
            (long)getpid(),atomic_load(&attached),atomic_load(&ml_status.callback_ticks),
            atomic_load(&ml_status.ew_update_cycle),atomic_load(&ml_status.callback_tid),
            atomic_load(&ml_status.root_ready),atomic_load(&ml_status.panel_visible),
            atomic_load(&ml_status.menu_attached),atomic_load(&ml_status.clicks),
            atomic_load(&ml_status.entries),atomic_load(&ml_status.closes),
            atomic_load(&ml_status.menu_loads),atomic_load(&ml_status.native_items),
            atomic_load(&ml_status.root_width),atomic_load(&ml_status.root_height),
            atomic_load(&ml_status.control_found),atomic_load(&ml_status.touch_hits),
            atomic_load(&ml_status.command_result),atomic_load(&ml_status.error),
            atomic_load(&ml_status.shoot_running),atomic_load(&ml_status.shoot_frames),
            atomic_load(&ml_status.shoot_interval),atomic_load(&ml_status.interval_idx),
            atomic_load(&ml_status.param_visible),atomic_load(&ml_status.param_clicks),
            atomic_load(&ml_status.shutter_hooked),atomic_load(&ml_status.enable_cfg),
            atomic_load(&ml_status.shoot_next_us),atomic_load(&ml_status.photo_mode),
            atomic_load(&ml_status.video_color_ready),atomic_load(&ml_status.video_color_active),atomic_load(&ml_status.video_color_menu),
            atomic_load(&ml_status.clog2_ready),ml_log_preview_mode(),
            atomic_load(&ml_status.bracket_hooked),atomic_load(&ml_status.bracket_enabled),
            atomic_load(&ml_status.bracket_running),atomic_load(&ml_status.bracket_frames),
            atomic_load(&ml_status.bracket_result),atomic_load(&ml_status.burst_blocked),
            atomic_load(&ml_status.live_ready),atomic_load(&ml_status.live_enabled),
            atomic_load(&ml_status.burst_blocked),
            atomic_load(&ml_status.native_heif_ready),
            atomic_load(&ml_status.native_heif),
            atomic_load(&ml_status.photo_hdr),atomic_load(&ml_status.thermal_load),
            atomic_load(&ml_status.thermal_sensor),atomic_load(&ml_status.thermal_warning),
            atomic_load(&ml_status.proxy_restore),atomic_load(&ml_status.proxy_record));
        if(n>0 && (size_t)n<sizeof(buffer) && (n!=last_len || memcmp(buffer,last_status,(size_t)n))) {
            if(write_file_atomic(target,buffer,n)==0){memcpy(last_status,buffer,(size_t)n);last_len=n;}
        }
        /* 2) 树转储请求 */
        if(atomic_load(&ml_ui_debug_ready)) {
            char path[320];
            snprintf(path,sizeof(path),"%s/tree.txt",state_dir);
            int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
            if(fd>=0){(void)write(fd,ml_ui_debug,strlen(ml_ui_debug));close(fd);}
            atomic_store(&ml_ui_debug_ready,0);
        }
        /* 3) 验证 harness 命令（panel/close/settings/entry/dump/tap/swipe） */
        int fd=front_display || atomic_load(&ml_status.command)?-1:open(control,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
        if(fd>=0) {
            char command[96]={0};
            ssize_t count=read(fd,command,sizeof(command)-1);close(fd);
            if(count>0) {
                int x1,y1,x2,y2,end=0;
                long target_pid;
                if(!strcmp(command,"panel\n"))atomic_store(&ml_status.command,1);
                else if(!strcmp(command,"close\n"))atomic_store(&ml_status.command,2);
                else if(!strcmp(command,"settings\n"))atomic_store(&ml_status.command,3);
                else if(!strcmp(command,"entry\n"))atomic_store(&ml_status.command,6);
                else if(!strcmp(command,"dump\n"))atomic_store(&ml_status.command,7);
                else if(!strcmp(command,"showparam\n"))atomic_store(&ml_status.command,8);
                else if(!strcmp(command,"hideparam\n"))atomic_store(&ml_status.command,9);
                else if(!strcmp(command,"noaod\n"))atomic_store(&ml_status.command,11);
                else if(!strcmp(command,"resumeaod\n"))atomic_store(&ml_status.command,12);
                else if(sscanf(command,"resume-after-deploy %ld%n",&target_pid,&end)==1
                        && !strcmp(command+end,"\n") && target_pid==(long)getpid())
                    atomic_store(&ml_status.command,ML_RESUME_AFTER_DEPLOY);
                else if(sscanf(command,"tap %d %d%n",&x1,&y1,&end)==2 && !strcmp(command+end,"\n")
                        && x1>=0 && y1>=0 && x1<2048 && y1<2048) {
                    atomic_store(&ml_status.point_from,(uint64_t)(uint32_t)x1|((uint64_t)(uint32_t)y1<<32));
                    atomic_store(&ml_status.point_to,atomic_load(&ml_status.point_from));
                    atomic_store(&ml_status.command,4);
                }
                else if(sscanf(command,"swipe %d %d %d %d%n",&x1,&y1,&x2,&y2,&end)==4 && !strcmp(command+end,"\n")
                        && x1>=0 && y1>=0 && x2>=0 && y2>=0 && x1<2048 && y1<2048 && x2<2048 && y2<2048) {
                    atomic_store(&ml_status.point_from,(uint64_t)(uint32_t)x1|((uint64_t)(uint32_t)y1<<32));
                    atomic_store(&ml_status.point_to,(uint64_t)(uint32_t)x2|((uint64_t)(uint32_t)y2<<32));
                    atomic_store(&ml_status.command,5);
                }
                unlink(control);
            }
        }
        int ready=access(ML_LOG_RUNTIME "ready",R_OK)==0;
        int active=ready?ml_active_video_color():ML_COLOR_STOCK;
        atomic_store(&ml_status.video_color_ready,ready);
        atomic_store(&ml_status.clog2_ready,ready && access(ML_CLOG2_READY,R_OK)==0);
        atomic_store(&ml_status.video_color_active,active);
        ml_refresh_log_preview();
        int settings=atomic_load(&ml_status.interval_settings_request);
        if(settings && atomic_load(&ml_status.param_config_ready)) {
            char command[32];
            snprintf(command,sizeof(command),"interval-settings %d %d %d",settings&1,settings>>2,(settings>>1)&1);
            (void)send_daemon(command,1);
        }
        /* Leave failed nonblocking sends for the diagnostic controls pending. */
        int ival=atomic_load(&ml_status.interval_request);
        if(ival>0 && (!front_display || atomic_load(&ml_status.param_config_ready))) {
            char command[24];
            snprintf(command,sizeof(command),"interval %d",ival);
            if(send_daemon(command,0))
                atomic_compare_exchange_strong(&ml_status.interval_request,&ival,0);
        }
        int en=atomic_load(&ml_status.enable_request);
        if(en>=0 && (!front_display || atomic_load(&ml_status.param_config_ready))) {
            if(send_daemon(en?"enable 1":"enable 0",1))
                atomic_compare_exchange_strong(&ml_status.enable_request,&en,-1);
        }
        int bracket=atomic_load(&ml_status.bracket_enable_request);
        if(bracket>=0 && atomic_load(&ml_status.param_config_ready)) {
            if(send_daemon(bracket?"bracket-enable 1":"bracket-enable 0",1))
                atomic_compare_exchange_strong(&ml_status.bracket_enable_request,&bracket,-1);
        }
        int live=atomic_load(&ml_status.live_enable_request);
        if(live>=0 && atomic_load(&ml_status.param_config_ready)) {
            if(send_daemon(live?"live-enable 1":"live-enable 0",1))
                atomic_compare_exchange_strong(&ml_status.live_enable_request,&live,-1);
        }
        int quality=atomic_load(&ml_status.heic_quality_request);
        int lossless=atomic_load(&ml_status.raw_lossless_request);
        if(quality>0 && quality<=5) {
            char command[24];
            snprintf(command,sizeof(command),"heic-quality %d",quality-1);
            (void)send_daemon(command,1);
        }
        if(lossless>0 && lossless<=2)
            (void)send_daemon(lossless==2?"raw-lossless 1":"raw-lossless 0",1);
        int proxy=atomic_load(&ml_status.proxy_restore_request);
        if(proxy>0 && proxy<=2)
            (void)send_daemon(proxy==2?"proxy-restore 1":"proxy-restore 0",1);
        int record=atomic_load(&ml_status.proxy_record_request);
        if(record>0 && record<=2)
            (void)send_daemon(record==2?"proxy-record 1":"proxy-record 0",1);
        int photo_format=atomic_load(&ml_status.photo_format_request);
        int photo_format_sent=0;
        if(photo_format>=0 && atomic_load(&ml_status.param_config_ready)) {
            char command[24];
            snprintf(command,sizeof(command),"photo-format %d",photo_format);
            photo_format_sent=send_daemon(command,1);
        }
        int hdr=atomic_load(&ml_status.photo_hdr_request);
        if(hdr>=0 && atomic_load(&ml_status.param_config_ready)) {
            if(send_daemon(hdr?"photo-hdr 1":"photo-hdr 0",1))
                atomic_compare_exchange_strong(&ml_status.photo_hdr_request,&hdr,-1);
        }
        int fps=atomic_load(&ml_status.fps_mode_request);
        if(fps>=0 && atomic_load(&ml_status.param_config_ready)) {
            if(send_daemon(fps?"fps-mode 1":"fps-mode 0",1))
                atomic_compare_exchange_strong(&ml_status.fps_mode_request,&fps,-1);
        }
        int fps_profile=atomic_load(&ml_status.fps_profile_request);
        if(fps_profile>=0 && atomic_load(&ml_status.fps_ready)) {
            char command[24];
            snprintf(command,sizeof(command),"fps-sync %d",fps_profile);
            if(send_daemon(command,0))
                atomic_compare_exchange_strong(&ml_status.fps_profile_request,&fps_profile,-1);
        }
        int req=front_display?0:atomic_load(&ml_status.start_request);
        if(req) {
            atomic_store(&ml_status.shoot_busy,1);
            const char *command=req==ML_START_MANUAL?"start":req==ML_START_SHUTTER?"startphoto":"stop";
            if(send_daemon(command,0))
                atomic_compare_exchange_strong(&ml_status.start_request,&req,0);
        }
        int selection=atomic_load(&ml_status.video_color_request);
        if(selection && ready) {
            char command[24];
            if(selection==ML_COLOR_DLOG)snprintf(command,sizeof(command),"video-color dlog");
            else if(selection==ML_COLOR_CLOG2)snprintf(command,sizeof(command),"video-color clog2");
            else snprintf(command,sizeof(command),"video-color %d",-selection-1);
            if(send_daemon(command,1)) {
                /* The ACK follows the marker update. A missing reply still
                   falls back to reading the current marker and periodic polling. */
                atomic_store(&ml_status.video_color_active,ml_active_video_color());
                atomic_compare_exchange_strong(&ml_status.video_color_request,&selection,0);
            }
        } else if(!front_display) {
            int saved=access("/data/magicaction5/video-color-selection.json",R_OK)==0;
            if(!ready || !atomic_load(&ml_status.video_color_eligible) || (active!=ML_COLOR_STOCK)==saved) {
                video_color_restore_requested=0;
            } else if(!video_color_restore_requested) {
                char brightness[24];
                if(read_small("/sys/class/backlight/panel0-backlight/brightness",brightness,sizeof(brightness))>0 &&
                   atoi(brightness)>0 && send_daemon("video-color restore",0))
                    video_color_restore_requested=1;
            }
        }
        /* 5) 轮询 daemon 状态（running/frames/interval/enabled）；
              连续读失败 >3s（daemon 死亡）→ 状态归零，角标不残留 */
        char dbuf[1024];
        int nread=read_small(ML_DAEMON_DIR "/status.json",dbuf,sizeof(dbuf));
        if(nread>0) {
            status_fail=0;
            int running=0,frames=0,interval=0,enabled=0;
            if(!parse_status(dbuf,"running",&running) && !parse_status(dbuf,"frames",&frames)
               && !parse_status(dbuf,"interval",&interval)) {
                atomic_store(&ml_status.shoot_frames,frames);
                atomic_store(&ml_status.shoot_interval,interval);
                int have_enabled=parse_status(dbuf,"enabled",&enabled)==0;
                if(have_enabled)atomic_store(&ml_status.enable_cfg,enabled?1:0);
                int interval_power=0;
                parse_status(dbuf,"interval_power",&interval_power);
                atomic_store(&ml_status.interval_power_cfg,!!interval_power);
                int b_enabled=0,b_running=0,b_frames=0,b_result=0;
                parse_status(dbuf,"bracket_enabled",&b_enabled);
                parse_status(dbuf,"bracket_running",&b_running);
                parse_status(dbuf,"bracket_frames",&b_frames);
                parse_status(dbuf,"bracket_result",&b_result);
                atomic_store(&ml_status.bracket_enabled,b_enabled);
                atomic_store(&ml_status.bracket_running,b_running);
                atomic_store(&ml_status.bracket_frames,b_frames);
                atomic_store(&ml_status.bracket_result,b_result);
                int live_ready=0,live_enabled=0,live_warm=0,live_failed=0,burst_blocked=1;
                parse_status(dbuf,"live_ready",&live_ready);
                parse_status(dbuf,"live_photo",&live_enabled);
                parse_status(dbuf,"live_warm",&live_warm);
                parse_status(dbuf,"live_failed",&live_failed);
                if(parse_status(dbuf,"burst_blocked",&burst_blocked))
                    parse_status(dbuf,"live_blocked",&burst_blocked);
                atomic_store(&ml_status.live_ready,live_ready);
                atomic_store(&ml_status.live_enabled,live_enabled);
                atomic_store(&ml_status.live_warm,live_warm);
                atomic_store(&ml_status.live_failed,live_failed);
                atomic_store(&ml_status.burst_blocked,burst_blocked);
                int native_heif_ready=0,native_heif=0,native_heif_busy=0,photo_format_target=-1,photo_hdr=0;
                parse_status(dbuf,"native_heif_ready",&native_heif_ready);
                parse_status(dbuf,"native_heif",&native_heif);
                parse_status(dbuf,"native_heif_busy",&native_heif_busy);
                parse_status(dbuf,"photo_hdr",&photo_hdr);
                parse_status(dbuf,"photo_format_target",&photo_format_target);
                atomic_store(&ml_status.native_heif_ready,native_heif_ready);
                atomic_store(&ml_status.native_heif,native_heif);
                atomic_store(&ml_status.native_heif_busy,native_heif_busy);
                atomic_store(&ml_status.photo_hdr,photo_hdr);
                atomic_store(&ml_status.photo_format_target,photo_format_target);
                int q=0,raw=0,proxy=0,record=0;
                if(!parse_status(dbuf,"heic_quality",&q) && q>=0 && q<5 &&
                   !parse_status(dbuf,"raw_lossless",&raw) && (raw==0 || raw==1) &&
                   !parse_status(dbuf,"proxy_restore",&proxy) && (proxy==0 || proxy==1) &&
                   !parse_status(dbuf,"proxy_record",&record) && (record==0 || record==1)) {
                    atomic_store(&ml_status.heic_quality,q);
                    atomic_store(&ml_status.raw_lossless,raw);
                    atomic_store(&ml_status.proxy_restore,proxy);
                    atomic_store(&ml_status.proxy_record,record);
                    atomic_store(&ml_status.encoding_ready,1);
                } else atomic_store(&ml_status.encoding_ready,0);
                int fps_ready=0,integer_fps=0;
                parse_status(dbuf,"fps_ready",&fps_ready);
                parse_status(dbuf,"integer_fps",&integer_fps);
                atomic_store(&ml_status.fps_ready,fps_ready);
                atomic_store(&ml_status.integer_fps,integer_fps);
                /* 使用共同的 CLOCK_MONOTONIC 基准；重读同一份 status 不推迟倒计时。 */
                long next_us=0;
                if(running)parse_status_float_us(dbuf,"next_at",&next_us);
                atomic_store(&ml_status.shoot_next_us,next_us);
                atomic_store(&ml_status.shoot_running,running?1:0);
                if(have_enabled && interval>0)atomic_store(&ml_status.param_config_ready,1);
                else if(front_display)atomic_store(&ml_status.param_config_ready,0);
                if(!req)atomic_store(&ml_status.shoot_busy,0);
            } else if(front_display)atomic_store(&ml_status.param_config_ready,0);
        } else {
            if(++status_fail>6) {   /* 6×500ms 无 status → daemon 不在了，状态归零 */
                atomic_store(&ml_status.shoot_running,0);
                atomic_store(&ml_status.shoot_next_us,0);
                atomic_store(&ml_status.bracket_enabled,0);
                atomic_store(&ml_status.bracket_running,0);
                atomic_store(&ml_status.live_ready,0);
                atomic_store(&ml_status.live_enabled,0);
                atomic_store(&ml_status.live_warm,0);
                atomic_store(&ml_status.live_failed,0);
                atomic_store(&ml_status.burst_blocked,1);
                atomic_store(&ml_status.native_heif_ready,0);
                atomic_store(&ml_status.native_heif,0);
                atomic_store(&ml_status.native_heif_busy,0);
                atomic_store(&ml_status.photo_hdr,0);
                atomic_store(&ml_status.photo_format_target,-1);
                atomic_store(&ml_status.fps_ready,0);
                atomic_store(&ml_status.encoding_ready,0);
                if(front_display)atomic_store(&ml_status.param_config_ready,0);
            }
            if(!req)atomic_store(&ml_status.shoot_busy,0);
        }
        /* Keep the interval card's local selection until this worker has
           read back the authoritative state, including on a rejected request. */
        if(settings)
            atomic_compare_exchange_strong(&ml_status.interval_settings_request,&settings,0);
        if(quality)atomic_compare_exchange_strong(&ml_status.heic_quality_request,&quality,0);
        if(lossless)atomic_compare_exchange_strong(&ml_status.raw_lossless_request,&lossless,0);
        if(proxy)atomic_compare_exchange_strong(&ml_status.proxy_restore_request,&proxy,0);
        if(record)atomic_compare_exchange_strong(&ml_status.proxy_record_request,&record,0);
        if(photo_format_sent)
            atomic_compare_exchange_strong(&ml_status.photo_format_request,&photo_format,-1);
        struct pollfd wake[]={{command_wake_fd,POLLIN,0},{color_fd,POLLIN,0}};
        if(poll(wake,2,500)<=0)continue;
        if(wake[1].revents&POLLIN) {
            _Alignas(struct inotify_event) char events[1024];
            ssize_t bytes=read(color_fd,events,sizeof(events));
            for(ssize_t pos=0;pos<bytes;) {
                const struct inotify_event *ev=(const void *)(events+pos);
                if(ev->mask&(IN_IGNORED|IN_Q_OVERFLOW))color_watch=-1;
                pos+=sizeof(*ev)+ev->len;
            }
        }
        if(wake[0].revents&POLLIN) {
            uint64_t count;
            (void)read(command_wake_fd,&count,sizeof(count));
        }
    }
    return NULL;
}

static const char *param_mode,*param_state;
static void parse_params(const char *p) {
    static char mbuf[16],sbuf[256];
    if(!p)return;
    const char *m=strstr(p,"ac_mode=");
    if(m){m+=8;size_t i=0;while(m[i]&&m[i]!=';'&&i<sizeof(mbuf)-1){mbuf[i]=m[i];i++;}mbuf[i]=0;param_mode=mbuf;}
    const char *s=strstr(p,"ac_state=");
    if(s){s+=9;size_t i=0;while(s[i]&&s[i]!=';'&&i<sizeof(sbuf)-1){sbuf[i]=s[i];i++;}sbuf[i]=0;param_state=sbuf;}
}

static void attach_extension(void) {
    const char *mode=param_mode?param_mode:getenv("MAGICACTION5_GUI_MODE");
    const char *directory=param_state?param_state:getenv("MAGICACTION5_GUI_STATE");
    if(!mode || !directory)return;
    if(!strcmp(mode,"front-param") && !strcmp(directory,ML_FRONT_STATE))front_display=1;
    else if(strcmp(mode,"menu") || !strcmp(directory,ML_FRONT_STATE)
            || strncmp(directory,ML_REAR_STATE,sizeof(ML_REAR_STATE)-1)
            || strlen(directory)>=sizeof(state_dir))return;
    const char *expected=front_display
        ?"e965fbc8588445f5fa922fd1df38ed7051198fe28a50c33e51c94246c00fdb27"
        :"30eb933b1c2315984e150885124d277c13c1cef3194ba6c08cb3d4d1f6656db1";
    char digest[65];
    if(ac_sha256_file("/proc/self/exe",digest) || strcmp(digest,expected)) {
        fprintf(stderr,"magicaction5-gui: unsupported GUI fingerprint for %s; using original plugin\n",mode);
        return;
    }
    if (!front_display) {
        Dl_info stock;
        dng_playback = dladdr((void *)real_create, &stock) && stock.dli_fname &&
            !ac_sha256_file(stock.dli_fname, digest) &&
            !strcmp(digest, "4774cc379c3cdbcc11242b7bde1b7490f3061c11c09ed79f05e2f0afd7c53c82") &&
            !ac_sha256_file("/usr/lib/libimgdecoder.so", digest) &&
            !strcmp(digest, "53912fbe17b55fd5197e1be59c850efcdfa939f085d7f4c19295c94cfd6d7c79");
    }
    mkdir(directory,0700);
    chmod(directory,0700);
    struct stat st;
    if(lstat(directory,&st) || !S_ISDIR(st.st_mode) || st.st_uid!=0 || (st.st_mode&0022))return;
    memcpy(state_dir,directory,strlen(directory)+1);
    void *(*get_service)(void)=(void *(*)(void))dlsym(RTLD_DEFAULT,"get_gui_service_handle");
    void (*register_event)(void *,AcUserEvent,void *,int32_t *)=(void (*)(void *,AcUserEvent,void *,int32_t *))dlsym(RTLD_DEFAULT,"EwGuiRegisterUserEvent");
    if(!get_service || !register_event)return;
    ew_update_cycle=(const uint32_t *)dlsym(RTLD_DEFAULT,"EwUpdateCycle");
    if(!ew_update_cycle)return;
    void *service=get_service();
    if(!service)return;
    memcpy(&ew_context,service,sizeof(ew_context));
    if(!ew_context)return;
    void *slots[3];memcpy(slots,(char *)ew_context+0x70,sizeof(slots));
    if(slots[0]||slots[1]||slots[2]) {
        fprintf(stderr,"magicaction5-gui: user event slot occupied; using original plugin\n");return;
    }
    menu_mode=1;
    /* 哨兵初始化：enable_request=0 是合法值（关），不置 -1 的话每次 gui 重启
       worker 都会向 daemon 发一条 "enable 0"，静默关掉持久化配置 */
    atomic_store(&ml_status.enable_request,-1);
    atomic_store(&ml_status.bracket_enable_request,-1);
    atomic_store(&ml_status.live_enable_request,-1);
    atomic_store(&ml_status.photo_format_request,-1);
    atomic_store(&ml_status.photo_format_target,-1);
    atomic_store(&ml_status.fps_mode_request,-1);
    atomic_store(&ml_status.fps_profile_request,-1);
    atomic_store(&ml_status.photo_hdr_request,-1);
    if(ml_ui_prepare(front_display)) {atomic_store(&ml_status.error,2);menu_mode=0;return;}
    if(!ml_prepare_fps_labels(front_display))
        fprintf(stderr,"magicaction5-gui: video rate label map unavailable\n");
    ml_prepare_log_preview(front_display);
    command_wake_fd=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    pthread_t worker;
    if(pthread_create(&worker,NULL,report_worker,NULL)) {
        if(command_wake_fd>=0)close(command_wake_fd);
        command_wake_fd=-1;
        return;
    }
    pthread_detach(worker);
    atomic_thread_fence(memory_order_release);
    register_event(ew_context,user_event,NULL,NULL);
    atomic_store(&attached,1);
    fprintf(stderr,"magicaction5-gui: registered %s callback\n",mode);
}

__attribute__((visibility("default")))
int gui_image_loader_create(const char *parameters,void **out_interface) {
    pthread_once(&real_once,load_original);
    if(!real_create){if(out_interface)*out_interface=NULL;return -1001;}
    int result=real_create(parameters,out_interface);
    if(!result && out_interface && *out_interface) {
        parse_params(parameters);
        pthread_once(&attach_once,attach_extension);
        if(dng_playback)ml_dng_wrap_loader(out_interface);
    }
    return result;
}
