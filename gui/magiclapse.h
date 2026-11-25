#ifndef MAGICLAPSE_GUI_H
#define MAGICLAPSE_GUI_H
#include <stdint.h>
#include <stdatomic.h>

/* 私有 EW 字段偏移仅对本机后屏 GUI 指纹（30eb933b…，plugin.c 校验）有效。
   结构与偏移继承自 action-control 已验证的原型。 */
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
    /* magiclapse 面板状态（worker 线程从 /run/magiclapse/status.json 刷新） */
    _Atomic int shoot_running;    /* daemon 报告的拍摄状态 */
    _Atomic int shoot_frames;     /* 已拍帧数 */
    _Atomic int shoot_interval;   /* 当前间隔（秒） */
    _Atomic int shoot_busy;       /* 启停请求在途 */
    _Atomic int interval_idx;     /* GUI 侧间隔阶梯下标 */
    _Atomic int start_request;    /* GUI 线程置位：1=start 2=stop，worker 清零 */
    _Atomic int interval_request; /* GUI 线程置位秒值，worker 写入 cmd 后清零 */
    /* 参数面板（ImageSettingPannel）里的试验选项 */
    _Atomic int param_visible;    /* 假按钮当前显示（照片档且面板按钮≤4） */
    _Atomic int param_clicks;     /* 假按钮点击计数 */
    _Atomic int photo_mode;       /* UI 采纳的档位结论（==5 才显示选项）；面板关闭即清零，
                                     只在 daemon 实读数据新于请求时刻时更新（防陈旧闪现） */
    /* 档位按需查询握手（空闲零 dcam：关机回归修复 2026-11-14） */
    _Atomic int daemon_profile;   /* daemon 最近实读档位（-1 未知） */
    _Atomic long profile_at_us;   /* 该实读的 monotonic 微秒（0=尚无数据） */
    _Atomic int profile_request;  /* UI 线程置位，worker 发 "profile" 指令后清零 */
    /* 快门接管（配置语义：enabled 时原生快门启停间隔拍摄） */
    _Atomic int enable_cfg;       /* daemon 上报的配置开关 */
    _Atomic int enable_request;   /* GUI 线程置位 1/0，worker 取走后重置为 -1 */
    _Atomic int shutter_hooked;   /* 快门 slot 已置换 */
    /* 倒计时角标：daemon 下一拍 monotonic 时刻（微秒，与 clock_gettime 同基准） */
    _Atomic long shoot_next_us;
} MlStatus;

extern MlStatus ml_status;
extern char ml_ui_debug[65536];
extern _Atomic int ml_ui_debug_ready;

int ml_ui_prepare(void);
void ml_request_enable(int enabled);
void ml_ui_tick(void *ew_context,int32_t *changed);

/* 间隔阶梯（秒），与 daemon 共享语义 */
extern const int ml_intervals[];
extern const int ml_interval_count;
#endif
