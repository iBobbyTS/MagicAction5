#ifndef MAGICACTION5_GUI_H
#define MAGICACTION5_GUI_H
#include <stdint.h>
#include <stdatomic.h>

/* 私有 EW 字段只在 plugin.c 校验过的屏幕/程序组合中使用。
   前屏参数、格式和取景状态使用已比对的字段。 */
typedef struct { int32_t x1,y1,x2,y2; } AcRect;
typedef struct { int32_t x,y; } AcPoint;
typedef struct { void *object; void (*method)(void *,void *); } AcSlot;
_Static_assert(sizeof(AcRect)==16,"EW rectangle ABI");
_Static_assert(sizeof(AcPoint)==8,"EW point ABI");
_Static_assert(sizeof(AcSlot)==16,"EW slot ABI");
typedef void (*AcUserEvent)(void *,int32_t *);

typedef struct {
    /* 基础设施（对齐 action-control，供试跑/验证工具读取） */
    _Atomic unsigned long callback_ticks;
    _Atomic uint32_t ew_update_cycle;
    _Atomic long callback_tid;
    _Atomic int root_ready;
    _Atomic int command;          /* 1 panel 2 close 3 settings 4 tap 5 swipe 6 entry 7 dump 8 showparam 9 hideparam */
    _Atomic int command_result;
    _Atomic uint64_t point_from;
    _Atomic uint64_t point_to;
    _Atomic int panel_visible;
    _Atomic int menu_attached;
    _Atomic int clicks;
    _Atomic int entries;
    _Atomic int closes;
    _Atomic int menu_loads;
    _Atomic int native_items;
    _Atomic int root_width;
    _Atomic int root_height;
    _Atomic int control_found;
    _Atomic int touch_hits;
    _Atomic int error;
    /* magicaction5 面板状态（worker 线程从 /run/magicaction5/status.json 刷新） */
    _Atomic int shoot_running;    /* daemon 报告的拍摄状态 */
    _Atomic int shoot_frames;     /* 已拍帧数 */
    _Atomic int shoot_interval;   /* 当前间隔（秒） */
    _Atomic int shoot_busy;       /* 启停请求在途 */
    _Atomic int interval_idx;     /* GUI 侧间隔阶梯下标 */
    _Atomic int start_request;    /* GUI 线程置位，worker 取走并清零 */
    _Atomic int interval_request; /* GUI 线程置位秒值，worker 发到相机控制 socket 后清零 */
    _Atomic int interval_settings_request; /* 秒数左移两位，低位依次为启用、节电；0 表示无请求 */
    _Atomic int interval_power_cfg;
    /* 参数面板（ImageSettingPannel）里的试验选项 */
    _Atomic int param_visible;    /* 项目设置卡片已挂入原厂滚动布局 */
    _Atomic int param_clicks;     /* 卡片点击计数（不含滑动） */
    _Atomic int photo_mode;       /* 诊断：参数面板可见，且原厂 GUI 为普通拍照模式 */
    _Atomic int param_config_ready; /* worker 已收到有效的开关和间隔初值 */
    /* 快门接管（配置语义：enabled 时原生快门启停间隔拍摄） */
    _Atomic int enable_cfg;       /* daemon 上报的配置开关 */
    _Atomic int enable_request;   /* GUI 线程置位 1/0，worker 取走后重置为 -1 */
    _Atomic int video_color_ready, video_color_active, video_color_eligible, video_color_menu, clog2_ready;
    _Atomic int video_color_request;     /* 正数为自定义档，原厂色彩值用 -(值+1)，0=无请求 */
    _Atomic int shutter_hooked;   /* 快门 slot 已置换 */
    /* 倒计时角标：daemon 下一拍 monotonic 时刻（微秒，与 clock_gettime 同基准） */
    _Atomic long shoot_next_us;
    _Atomic int bracket_hooked, bracket_enabled, bracket_running, bracket_frames, bracket_result;
    _Atomic int bracket_enable_request;
    _Atomic int live_ready, live_enabled, live_warm, live_failed, live_enable_request;
    _Atomic int burst_blocked;
    _Atomic int native_heif_ready, native_heif, native_heif_busy, photo_format_request, photo_format_target;
    _Atomic int photo_hdr, photo_hdr_request;
    _Atomic int encoding_ready, heic_quality, raw_lossless;
    _Atomic int proxy_restore;             /* LRV uses the restored picture: 0/1 */
    _Atomic int proxy_record;              /* LRV file is recorded at all: 0/1 */
    _Atomic int heic_quality_request, raw_lossless_request, proxy_restore_request, proxy_record_request; /* index + 1; zero is idle */
    _Atomic int fps_ready, integer_fps, fps_mode_request, fps_profile_request;
    _Atomic int thermal_load, thermal_sensor, thermal_warning;
} MlStatus;

extern MlStatus ml_status;
extern char ml_ui_debug[65536];
extern _Atomic int ml_ui_debug_ready;

void ml_sample_heat(void);
int ml_ui_prepare(int front_display);
int ml_prepare_fps_labels(int front);
void ml_request_enable(int enabled);
void ml_request_video_color(int selection);
void ml_wake_command_worker(void);
void ml_prepare_bracket(void);
void ml_request_bracket_enable(int enabled);
void ml_request_live_enable(int enabled);
void ml_request_photo_format(int format);
void ml_request_fps_mode(int integer);
void ml_request_photo_hdr(int enabled);
int ml_trigger_bracket(uint64_t timestamp);
int ml_single_photo_selected(void);
void ml_prepare_log_preview(int front);
void ml_sync_log_preview(int carrier);
void ml_refresh_log_preview(void);
int ml_log_preview_mode(void);
int ml_log_preview_hdr_available(void);
int ml_log_preview_selection(void);
int ml_log_preview_select_hdr(int enabled);
void ml_ui_tick(void *ew_context,int32_t *changed);

/* 间隔阶梯（秒），与 daemon 共享语义 */
extern const int ml_intervals[];
enum {ML_START_MANUAL=1,ML_STOP,ML_START_SHUTTER};
enum {ML_RESUME_AFTER_DEPLOY=14};
extern const int ml_interval_count;
#endif
