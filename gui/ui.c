/* magiclapse GUI 插件 UI：参数面板选项（间隔拍摄开关 + 间隔循环条）、快门接管、
   倒计时角标；调试面板（panel 命令）保留间隔行/启停开关。
   EW 私有字段/偏移与注入机制继承自 action-control 原型（同指纹后屏 GUI）。 */
#define _GNU_SOURCE
#include "magiclapse.h"
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum {
    VIEW_PARENT=0x30, VIEW_BOUNDS=0x50,
    SETTINGS_LIST=0x13f8, SETTINGS_ITEM=0x1568, SETTINGS_LOAD_SLOT=0x1770,
    SETTINGS_INDEX=0x1ab4, SETTINGS_NATIVE_COUNT=0x2860,
    LIST_COUNT=0x6b8, ITEM_REFRESH_SLOT=0x1a0
};

static struct {
    void *group_class,*rectangle_class,*text_class,*item_class,*touch_class;
    void *settings_class,*control_class,*font_class,*font_resource,*font_zh_resource,*wrapper_class,*app_class,*liveview_class;
    void *(*new_object)(void *,void *);
    void *(*cast)(void *,void *);
    void *(*new_string)(const char *,int32_t);
    void *(*load_resource)(void *,void *);
    void (*lock)(void *);
    void (*unlock)(void *);
    uint32_t (*ticks)(void);
    void (*bounds)(void *,AcRect);
    void (*add)(void *,void *,int32_t);
    void (*remove)(void *,void *);
    void *(*next_view)(void *,void *,uint32_t);
    void (*embedded)(void *,int32_t);
    void (*text_string)(void *,void *);
    void (*text_font)(void *,void *);
    void (*text_color)(void *,uint32_t);
    void (*text_alignment)(void *,uint32_t);
    void (*rectangle_color)(void *,uint32_t);
    void (*item_string)(void *,void *);
    void (*item_heading)(void *,void *);
    void (*item_foot)(void *,void *);
    void (*item_icon)(void *,void *);
    void (*item_font)(void *,void *);
    void (*item_prior_font)(void *,void *);
    void (*item_options)(void *,uint32_t);
    void (*item_state)(void *,uint32_t);
    void (*item_disable)(void *,int32_t);
    void (*item_count)(void *,int32_t);
    void (*item_number)(void *,int32_t);
    void (*item_press)(void *,AcSlot);
    void (*item_disabled_press)(void *,AcSlot);
    void (*list_count)(void *,int32_t);
    void (*list_refresh)(void *,void *);
    void (*list_scroll)(void *,int32_t);
    void *(*list_item)(void *,int32_t);
    void (*native_load)(void *,void *);
    void (*open_settings)(void *,void *);
    void (*native_snapshot)(void *,void *);
    uint8_t (*is_normal_photo)(void *);
    void *pannel_class,*dtbtn_class,*aod_class,*adv_text_class;
    void (*group_visible)(void *,int32_t);
    void (*pannel_show)(void *);
    void (*pannel_hide)(void *);
    int32_t (*touch_hit)(void *,int32_t,int32_t,AcPoint);
    int32_t (*touch_move)(void *,int32_t,AcPoint);
    void (*touch_point[4])(void *,AcPoint);
} ew;

static void *panel,*root_object;
static void *interval_text,*status_text,*switch_track,*switch_knob;
static AcRect switch_knob_off,switch_knob_on;
static int open_pending,close_pending,dump_pending;
static int shown_running=-1,shown_frames=-1,shown_idx=-1;
static uint32_t last_scan;
static struct {int active;uint32_t start,duration;AcPoint from,to;} gesture;
static size_t debug_used;
char ml_tap_target[96];

/* 原生快门接管：拍摄中始终可停；空闲时由 enabled 决定是否启动间隔拍摄。 */
static void *shutter_page;         /* hook 所在的 CameraCtrlPage（兼作 slot.object 校验） */
static size_t shutter_slot_off;    /* snapshot slot 在页面对象内的偏移 */
static AcSlot original_snapshot;

/* —— 主页面间隔拍摄角标：空闲显示间隔，拍摄中显示倒计时 —— */
static AcRect bounds_of(void *object);
static void *pointer_at(void *object,size_t offset);
static void *make_text(void *parent,AcRect rect,const char *text,uint32_t color);
static void *find(void *type);
static void *string(const char *text);
static void interval_label(char *buf,size_t cap,int seconds);
static void *capture_badge,*capture_badge_bg,*capture_badge_text,*capture_badge_layer;
static int badge_running=-1,badge_remaining=-1,badge_interval=-1;

static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return ts.tv_sec*1000000L+ts.tv_nsec/1000;
}
static void mount_capture_badge(void *parent) {
    if(!capture_badge) {
        /* 只创建一次，未挂载时也保留这一组对象。 */
        capture_badge=ew.new_object(ew.group_class,NULL);
        ew.lock(capture_badge);
        capture_badge_bg=ew.new_object(ew.rectangle_class,NULL);
        ew.rectangle_color(capture_badge_bg,0x80101010);
        ew.add(capture_badge,capture_badge_bg,0);
        capture_badge_text=make_text(capture_badge,(AcRect){0},"…",0xff43d17a);
    }
    AcRect r=bounds_of(parent);
    int width=r.x2-r.x1,height=r.y2-r.y1;
    const int badge_y=124;   /* 保持在原厂曝光 EV 读数下方 */
    ew.bounds(capture_badge,(AcRect){0,0,width,height});
    ew.bounds(capture_badge_bg,(AcRect){width-208,badge_y,width-8,badge_y+56});
    ew.bounds(capture_badge_text,(AcRect){width-200,badge_y+8,width-16,badge_y+48});
    /* 直到拆下角标前保持宿主有效，即使它已离开当前取景树。 */
    ew.lock(parent);
    ew.add(parent,capture_badge,0);
    capture_badge_layer=parent;
}
static void update_capture_badge(void *liveview,int32_t *changed) {
    int running=atomic_load(&ml_status.shoot_running);
    int interval=atomic_load(&ml_status.shoot_interval);
    /* 原厂普通拍照谓词只读 GUI 已订阅的 CapMode；不向 daemon 请求档位。
       在已校验的固件上它不使用 self；符号不可用时只隐藏角标。 */
    int visible=liveview && (running || (atomic_load(&ml_status.enable_cfg) && interval>0))
        && ew.is_normal_photo && ew.is_normal_photo(NULL);
    if(capture_badge_layer && (!visible || liveview!=capture_badge_layer
       || pointer_at(capture_badge,VIEW_PARENT)!=capture_badge_layer)) {
        if(pointer_at(capture_badge,VIEW_PARENT)==capture_badge_layer)
            ew.remove(capture_badge_layer,capture_badge);
        ew.unlock(capture_badge_layer);
        capture_badge_layer=NULL;
        if(changed)*changed=1;
    }
    if(!visible)return;
    if(!capture_badge_layer) {
        mount_capture_badge(liveview);
        if(changed)*changed=1;
    }
    int remaining=0;
    if(running) {
        long delta=atomic_load(&ml_status.shoot_next_us)-now_us();
        remaining=delta>0?(int)((delta+999999)/1000000):0;
    }
    if(running==badge_running && remaining==badge_remaining && interval==badge_interval)return;
    char buf[48],value[24];
    interval_label(value,sizeof(value),interval);
    if(!running)snprintf(buf,sizeof(buf),"间隔：%s",value);
    else if(remaining>0)snprintf(buf,sizeof(buf),"%ds/%s",remaining,value);
    else snprintf(buf,sizeof(buf),"拍摄中/%s",value);
    ew.text_string(capture_badge_text,string(buf));
    badge_running=running;
    badge_remaining=remaining;
    badge_interval=interval;
    if(changed)*changed=1;
}

static void snapshot_hook(void *self,void *sender) {
    if(self==shutter_page && !atomic_load(&ml_status.shoot_busy)) {
        int running=atomic_load(&ml_status.shoot_running);
        if(running || atomic_load(&ml_status.enable_cfg)) {
            atomic_store(&ml_status.start_request,running?2:1);
            atomic_store(&ml_status.shoot_busy,1);
            return;
        }
    }
    original_snapshot.method(original_snapshot.object,sender);
    (void)self;
}

/* 页面对象内找 {page,&OnPressSnapshot} 形态的 slot 并置换。
   页面重建（地址变）→ 重 hook 新页；旧对象随树销毁或被 EW Init 重置，
   snapshot_hook 的 self==shutter_page 校验挡掉一切残留调用 */
static void hook_shutter(void *page) {
    if(!page || shutter_page==page)return;
    shutter_page=NULL;shutter_slot_off=0;original_snapshot=(AcSlot){0};
    atomic_store(&ml_status.shutter_hooked,0);
    char *p=(char *)page;
    for(size_t off=0x40;off<0x4000;off+=8) {
        AcSlot slot;memcpy(&slot,p+off,sizeof(slot));
        if(slot.object==page && slot.method==ew.native_snapshot) {
            shutter_page=page;shutter_slot_off=off;original_snapshot=slot;
            slot.method=snapshot_hook;
            memcpy(p+off,&slot,sizeof(slot));
            atomic_store(&ml_status.shutter_hooked,1);
            return;
        }
    }
}

static void *pointer_at(void *object,size_t offset) {
    void *value;memcpy(&value,(char *)object+offset,sizeof(value));return value;
}
static int32_t int_at(void *object,size_t offset) {
    int32_t value;memcpy(&value,(char *)object+offset,sizeof(value));return value;
}
static AcRect bounds_of(void *object) {
    AcRect value;memcpy(&value,(char *)object+VIEW_BOUNDS,sizeof(value));return value;
}
static void *string(const char *text) {return ew.new_string(text,(int32_t)strlen(text));}
static const char *class_name(void *object) {
    return object?(const char *)pointer_at(pointer_at(object,0),8):"null";
}

static void dump_group(void *group,int depth,int *budget) {
    if(depth>18 || --*budget<0 || debug_used>sizeof(ml_ui_debug)-512)return;
    AcRect r=bounds_of(group);
    int n=snprintf(ml_ui_debug+debug_used,sizeof(ml_ui_debug)-debug_used,
        "%*s%p %s flags=%x bounds=%d,%d,%d,%d\n",depth*2,"",group,class_name(group),
        (unsigned)int_at(group,0x40),r.x1,r.y1,r.x2,r.y2);
    debug_used+=(size_t)n;
    void *child=NULL;
    while((child=ew.next_view(group,child,0)) && *budget>0) {
        if(ew.cast(child,ew.group_class))dump_group(child,depth+1,budget);
        else {
            if(debug_used>sizeof(ml_ui_debug)-128){--*budget;continue;}
            AcRect r=bounds_of(child);
            debug_used+=(size_t)snprintf(ml_ui_debug+debug_used,
                sizeof(ml_ui_debug)-debug_used,"%*s%p %s bounds=%d,%d,%d,%d\n",
                depth*2+2,"",child,class_name(child),r.x1,r.y1,r.x2,r.y2);
            --*budget;
        }
    }
}
static void dump_tree(void) {
    if(atomic_load(&ml_ui_debug_ready))return;
    void *hit=pointer_at(root_object,0xb8);
    debug_used=(size_t)snprintf(ml_ui_debug,sizeof(ml_ui_debug),
        "touch target: %p %s; panel: %p; %s\n",hit,class_name(hit),panel,ml_tap_target);
    int budget=2048;dump_group(root_object,0,&budget);
    atomic_store(&ml_ui_debug_ready,1);
    dump_pending=0;
}

int ml_ui_prepare(void) {
#define RESOLVE(field,name) do {void *symbol=dlsym(RTLD_DEFAULT,name); if(!symbol)return -1; memcpy(&ew.field,&symbol,sizeof(symbol));} while(0)
    RESOLVE(group_class,"__vmt_CoreGroup");
    RESOLVE(rectangle_class,"__vmt_ViewsRectangle");
    RESOLVE(text_class,"__vmt_ViewsText");
    RESOLVE(item_class,"__vmt_WidgetsListItem");
    RESOLVE(touch_class,"__vmt_CoreSimpleTouchHandler");
    RESOLVE(settings_class,"__vmt_CameraCtrlCameraSettingPage");
    RESOLVE(control_class,"__vmt_CameraCtrlCameraCtrlPage");
    RESOLVE(wrapper_class,"__vmt_TestTestApp");
    RESOLVE(app_class,"__vmt_OsmoGuiOsmoApp");
    RESOLVE(liveview_class,"__vmt_OsmoGuiLiveviewLayer");
    RESOLVE(font_class,"__vmt_ResourcesFont");
    RESOLVE(font_resource,"FontsSize32Default");
    RESOLVE(font_zh_resource,"FontsSize32ZH");
    RESOLVE(new_object,"EwNewObjectIndirect");
    RESOLVE(cast,"EwCastObject");
    RESOLVE(new_string,"EwNewStringUtf8");
    RESOLVE(load_resource,"EwLoadResource");
    RESOLVE(lock,"EwLockObject");
    RESOLVE(unlock,"EwUnlockObject");
    RESOLVE(ticks,"EwGetTicks");
    RESOLVE(bounds,"CoreRectView__OnSetBounds");
    RESOLVE(add,"CoreGroup__Add");
    RESOLVE(remove,"CoreGroup__Remove");
    RESOLVE(next_view,"CoreGroup_FindNextView");
    RESOLVE(embedded,"CoreGroup_OnSetEmbedded");
    RESOLVE(text_string,"ViewsText_OnSetString");
    RESOLVE(text_font,"ViewsText_OnSetFont");
    RESOLVE(text_color,"ViewsText_OnSetColor");
    RESOLVE(text_alignment,"ViewsText_OnSetAlignment");
    RESOLVE(rectangle_color,"ViewsRectangle_OnSetColor");
    RESOLVE(item_string,"WidgetsListItem_OnSetMainString");
    RESOLVE(item_heading,"WidgetsListItem_OnSetHeadingString");
    RESOLVE(item_foot,"WidgetsListItem_OnSetFootFontString");
    RESOLVE(item_icon,"WidgetsListItem_OnSetIconBitmap");
    RESOLVE(item_font,"WidgetsListItem_OnSetAddtionalFont");
    RESOLVE(item_prior_font,"WidgetsListItem_OnSetPriorFont");
    RESOLVE(item_options,"WidgetsListItem_OnSetP2_Option");
    RESOLVE(item_state,"WidgetsListItem_OnSetP3_State");
    RESOLVE(item_disable,"WidgetsListItem_OnSetDisable");
    RESOLVE(item_count,"WidgetsListItem_OnSetItemCount");
    RESOLVE(item_number,"WidgetsListItem_OnSetItemNumber");
    RESOLVE(item_press,"WidgetsListItem_OnSetOnPressSlot");
    RESOLVE(item_disabled_press,"WidgetsListItem_OnSetOnPressDisableSlot");
    RESOLVE(list_count,"WidgetsVerticalList_OnSetNoOfItems");
    RESOLVE(list_refresh,"WidgetsVerticalList_RefreshLayout");
    RESOLVE(list_scroll,"WidgetsVerticalList_OnSetScrollOffset");
    RESOLVE(list_item,"WidgetsVerticalList_GetViewForItem");
    RESOLVE(native_load,"CameraCtrlCameraSettingPage_OnLoadItem");
    RESOLVE(open_settings,"CameraCtrlCameraCtrlPage_OnPressSetting");
    RESOLVE(native_snapshot,"CameraCtrlCameraCtrlPage_OnPressSnapshot");
    RESOLVE(pannel_class,"__vmt_ImageSettingImageSettingPannel");
    RESOLVE(dtbtn_class,"__vmt_ImageSettingDynamicTextBtn");
    RESOLVE(aod_class,"__vmt_LiveviewAodPage");
    RESOLVE(adv_text_class,"__vmt_MenuAdvancedText");
    RESOLVE(group_visible,"CoreGroup__OnSetVisible");
    RESOLVE(pannel_show,"ImageSettingImageSettingPannel_ShowThisPage");
    RESOLVE(pannel_hide,"ImageSettingImageSettingPannel_HideThisPage");
    RESOLVE(touch_hit,"CoreRoot__DriveMultiTouchHitting");
    RESOLVE(touch_move,"CoreRoot__DriveMultiTouchMovement");
    RESOLVE(touch_point[0],"CoreQuadView__OnSetPoint1");
    RESOLVE(touch_point[1],"CoreQuadView__OnSetPoint2");
    RESOLVE(touch_point[2],"CoreQuadView__OnSetPoint3");
    RESOLVE(touch_point[3],"CoreQuadView__OnSetPoint4");
#undef RESOLVE
    void *symbol=dlsym(RTLD_DEFAULT,"ArchwayCamera_IsNormalPhoto");
    memcpy(&ew.is_normal_photo,&symbol,sizeof(symbol));
    return 0;
}

static void *find_group(void *group,void *type,int depth,int *budget) {
    if(depth>24 || --*budget<0)return NULL;
    if(ew.cast(group,type))return group;
    void *child=NULL;
    while((child=ew.next_view(group,child,0)) && *budget>0) {
        if(child==panel)continue;
        if(ew.cast(child,ew.group_class)) {
            void *found=find_group(child,type,depth+1,budget);
            if(found)return found;
        } else --*budget;
    }
    return NULL;
}
static void *find(void *type) {int budget=4096;return find_group(root_object,type,0,&budget);}

static void configure_item(void *item,const char *title,void *self,void (*method)(void *,void *));
static void *make_text(void *parent,AcRect rect,const char *text,uint32_t color);

/* —— 参数面板（ImageSettingPannel）选项：间隔拍摄开关 + 间隔循环切换条 ——
   面板常驻 MenuLayer（HideThisPage 仅 SetVisible 0），按钮挂进去自动跟随显隐；
   refreshBtns 只 Remove 其内部数组(+0x1f0)记录的按钮，不动外部子节点；
   照片/延时模式 3 个真按钮（2×2 网格），右下空位 (532,228,692,336) 插入开关，
   其下加一条横向间隔条（单击循环 5→10→…→240→5）；视频模式 6 满格时隐藏。 */
static void *param_pannel,*param_btn,*param_value_text;
static int param_shown=-1;   /* 参数按钮当前显示态（-1 未知；2=拍摄中 1=配置开 0=关） */
static void *param_strip,*param_iv_text;
static int param_iv_shown=-1;      /* 间隔条当前显示的下标 */
static int param_iv_acked=1;       /* daemon 间隔与本地下标一致（本地请求在途时锁定，防回跳） */
static void cycle_interval(void);
static void refresh_interval_text(void);

/* 显示优先级：拍摄中 > 配置开 > 关 */
static int param_display_state(void) {
    if(atomic_load(&ml_status.shoot_running))return 2;
    return atomic_load(&ml_status.enable_cfg)?1:0;
}
static void param_show_state(int state) {
    if(!param_value_text)return;
    switch(state) {
        case 2: ew.text_string(param_value_text,string("拍摄中"));
                ew.text_color(param_value_text,0xff9a9a9a);break;
        case 1: ew.text_string(param_value_text,string("开"));
                ew.text_color(param_value_text,0xff43d17a);break;
        default:ew.text_string(param_value_text,string("关"));
                ew.text_color(param_value_text,0xff9a9a9a);break;
    }
    param_shown=state;
}

static int count_class_children(void *group,void *type) {
    int n=0;void *child=NULL;
    while((child=ew.next_view(group,child,0)))
        if(ew.cast(child,type))n++;
    return n;
}
static void param_slot(void *self,void *sender) {
    (void)sender;
    if(self!=param_btn || atomic_load(&ml_status.shoot_busy)
       || atomic_load(&ml_status.shoot_running))return;
    atomic_fetch_add(&ml_status.param_clicks,1);
    /* 只在空闲时改配置；显示等待 daemon 确认，不先翻转。 */
    atomic_store(&ml_status.enable_request,!atomic_load(&ml_status.enable_cfg));
}
/* 槽位随页面布局：横屏(712×400) 右下格；竖屏(400×712) 第 4 行。
   真按钮网格：横屏 2 列(x=356/532,y=104/228/…)、竖屏单列(x=108,y=104/236/368/…) */
static AcRect param_slot_rect(void *pannel) {
    AcRect p=bounds_of(pannel);
    if(p.x2-p.x1 > p.y2-p.y1)return (AcRect){532,228,692,336};
    return (AcRect){108,500,380,616};
}
/* 间隔条槽位：开关按钮正下方（横屏跨两列 / 竖屏单列宽），网格结束 y+8 起 */
static AcRect param_strip_rect(void *pannel) {
    AcRect p=bounds_of(pannel);
    if(p.x2-p.x1 > p.y2-p.y1)return (AcRect){356,344,692,396};
    return (AcRect){108,628,380,692};
}
static void param_iv_show(void) {
    if(!param_iv_text)return;
    char buf[24];
    interval_label(buf,sizeof(buf),ml_intervals[atomic_load(&ml_status.interval_idx)]);
    ew.text_string(param_iv_text,string(buf));
    param_iv_shown=atomic_load(&ml_status.interval_idx);
}
static void param_iv_slot(void *self,void *sender) {
    (void)sender;
    if(self!=param_strip)return;
    atomic_fetch_add(&ml_status.param_clicks,1);
    cycle_interval();
    param_iv_show();
}
/* 间隔条：开关同款边框/底色，左侧标题白、右侧当前值绿；点击循环切档 */
static void make_param_strip(void *pannel) {
    AcRect slot=param_strip_rect(pannel);
    param_strip=ew.new_object(ew.group_class,NULL);
    if(!param_strip)return;
    ew.lock(param_strip);
    ew.bounds(param_strip,slot);
    int w=slot.x2-slot.x1,h=slot.y2-slot.y1;
    void *border=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(border,(AcRect){0,0,w,h});
    ew.rectangle_color(border,0xff55555c);
    ew.add(param_strip,border,0);
    void *fill=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(fill,(AcRect){3,3,w-3,h-3});
    ew.rectangle_color(fill,0xff232327);
    ew.add(param_strip,fill,0);
    make_text(param_strip,(AcRect){14,4,150,h-4},"间隔时间",0xffffffff);
    param_iv_text=make_text(param_strip,(AcRect){w-170,4,w-14,h-4},"…",0xff43d17a);
    param_iv_show();
    void *blocker=ew.new_object(ew.touch_class,NULL);
    ew.bounds(blocker,(AcRect){0,0,w,h});
    AcPoint corners[]={{0,0},{w,0},{w,h},{0,h}};
    for(int i=0;i<4;i++)ew.touch_point[i](blocker,corners[i]);
    AcSlot press={param_strip,param_iv_slot};
    memcpy((char *)blocker+0xc0,&press,sizeof(press));
    ew.add(param_strip,blocker,0);
    int top=0;void *c=NULL;
    while((c=ew.next_view(pannel,c,0)))top++;
    ew.add(pannel,param_strip,top);
}
/* 仿制条目：视觉按钮挂 Pannel 内，跟随面板显隐；独立触摸槽处理点击。
   真 DynamicTextBtn 会触发页面重排而关闭面板。EW 子视图使用相对坐标。 */
static void make_param_button(void *pannel) {
    AcRect slot=param_slot_rect(pannel);
    param_btn=ew.new_object(ew.group_class,NULL);
    if(!param_btn)return;
    ew.lock(param_btn);
    ew.bounds(param_btn,slot);
    int w=slot.x2-slot.x1,h=slot.y2-slot.y1;
    void *border=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(border,(AcRect){0,0,w,h});
    ew.rectangle_color(border,0xff55555c);
    ew.add(param_btn,border,0);
    void *fill=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(fill,(AcRect){3,3,w-3,h-3});
    ew.rectangle_color(fill,0xff232327);
    ew.add(param_btn,fill,0);
    /* 初值 = daemon 状态（配置态优先级低于拍摄态；重开/gui 重启自动恢复） */
    param_value_text=make_text(param_btn,(AcRect){16,58,w-16,h-8},"…",0xff9a9a9a);
    param_shown=param_display_state();
    param_show_state(param_shown);
    make_text(param_btn,(AcRect){16,10,w-16,54},"间隔拍摄",0xffffffff);
    /* 点击：内嵌 SimpleTouchHandler + 直写事件槽（HandleEvent 经 EwSignal 调
       handler+0xa0 / +0xc0 的 slot——EW 工程编译期绑定的属性，运行时可写） */
    void *blocker=ew.new_object(ew.touch_class,NULL);
    ew.bounds(blocker,(AcRect){0,0,w,h});
    AcPoint corners[]={{0,0},{w,0},{w,h},{0,h}};
    for(int i=0;i<4;i++)ew.touch_point[i](blocker,corners[i]);
    AcSlot press={param_btn,param_slot};
    memcpy((char *)blocker+0xc0,&press,sizeof(press));
    ew.add(param_btn,blocker,0);
    int top=0;void *c=NULL;
    while((c=ew.next_view(pannel,c,0)))top++;
    ew.add(pannel,param_btn,top);

}
static void drop_param_button(void) {
    if(param_btn){ew.unlock(param_btn);param_btn=NULL;}
    param_value_text=NULL;
    param_shown=-1;
    if(param_strip){ew.unlock(param_strip);param_strip=NULL;}
    param_iv_text=NULL;
    param_iv_shown=-1;
    atomic_store(&ml_status.param_visible,0);
}
static int view_in_group(void *group,void *view) {
    void *c=NULL;
    while((c=ew.next_view(group,c,0)))if(c==view)return 1;
    return 0;
}

/* 档位按需查询握手（空闲零 dcam 的关机回归修复）：
   daemon 不再常连轮询档位，面板打开瞬间由 UI 发 "profile" 指令，
   daemon 短连接实读一次即断；UI 只在实读时间戳新于请求时刻时采纳，
   面板关闭即复位 —— 换档后陈旧档位绝不会让选项在他档面板闪现。 */
static int profile_state;      /* 0=待发起 1=已发待回 2=本次面板会话已有结论 */
static long profile_req_us;    /* 发起请求时的本地 monotonic 微秒 */
static uint32_t profile_ask_ms;/* 发起时刻（ew ticks，仅超时重发用） */
static long mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (long)ts.tv_sec*1000000+ts.tv_nsec/1000;
}
static void inspect_param(void) {
    void *pannel=find(ew.pannel_class);
    if(!pannel) {
        param_pannel=NULL;drop_param_button();
        profile_state=0;
        if(atomic_load(&ml_status.photo_mode))atomic_store(&ml_status.photo_mode,0);
        return;
    }
    if(pannel!=param_pannel) {param_pannel=pannel;drop_param_button();}
    /* EW autoobject 池可能复用同地址：地址相同也要验证按钮仍在本 Pannel
       子链上（面板关闭=整页从树移除，按钮成孤儿后新页可能落在原地址） */
    if(param_btn && !view_in_group(pannel,param_btn))drop_param_button();
    /* Pannel flags bit0 = 可见；显隐跟随（挂 Pannel 内部本可继承显隐，
       但整页移除时按钮随页消失，此处统一管理显示条件） */
    int pvisible=(int_at(pannel,0x40)&1)!=0;
    /* 档位握手：面板可见才查询；采纳条件 = 实读数据新于请求时刻 */
    if(pvisible) {
        if(profile_state==1) {
            if(atomic_load(&ml_status.profile_at_us)>profile_req_us) {
                profile_state=2;
                atomic_store(&ml_status.photo_mode,
                    atomic_load(&ml_status.daemon_profile)==5);
            } else if(ew.ticks()-profile_ask_ms>1500) {   /* daemon 忙/未起：重发 */
                profile_req_us=mono_us();profile_ask_ms=ew.ticks();
                atomic_store(&ml_status.profile_request,1);
            }
        } else if(profile_state==0) {
            profile_state=1;
            profile_req_us=mono_us();profile_ask_ms=ew.ticks();
            atomic_store(&ml_status.profile_request,1);
        }
    }
    int n=count_class_children(pannel,ew.dtbtn_class);
    /* 仅普通拍照档（上面握手采纳的 photo_mode）：照片/延时面板条目相同（曝光/白平衡/格式），
       结构无法区分（EW 树无档位签名，档位差异都在 WebView 层）；视频 6 满格亦隐藏防重叠 */
    int want=pvisible && n>0 && n<=4 && atomic_load(&ml_status.photo_mode);
    if(want && !param_btn) {
        make_param_button(pannel);
    }
    if(want && param_btn && !param_strip)make_param_strip(pannel);
    if(param_btn) {
        /* refreshLayout/CoreOutline/页面旋转：校正回当前布局的槽位 */
        AcRect slot=param_slot_rect(pannel);
        AcRect r=bounds_of(param_btn);
        if(r.x1!=slot.x1||r.y1!=slot.y1||r.x2!=slot.x2||r.y2!=slot.y2)
            ew.bounds(param_btn,slot);
        ew.group_visible(param_btn,want);
        atomic_store(&ml_status.param_visible,want);
    }
    if(param_strip) {
        AcRect ss=param_strip_rect(pannel);
        AcRect sr=bounds_of(param_strip);
        if(sr.x1!=ss.x1||sr.y1!=ss.y1||sr.x2!=ss.x2||sr.y2!=ss.y2)
            ew.bounds(param_strip,ss);
        ew.group_visible(param_strip,want);
        /* daemon 间隔回同步（仅稳态）：daemon 跟上本地值 → 解锁；解锁状态下
           daemon 值变化（外部改动/重启初始化）→ 才回写下标 */
        int di=atomic_load(&ml_status.shoot_interval);
        int idx_now=atomic_load(&ml_status.interval_idx);
        if(di>0 && di==ml_intervals[idx_now])param_iv_acked=1;
        else if(param_iv_acked && di>0) {
            for(int i=0;i<ml_interval_count;i++)
                if(ml_intervals[i]==di){atomic_store(&ml_status.interval_idx,i);break;}
            refresh_interval_text();
        }
        if(atomic_load(&ml_status.interval_idx)!=param_iv_shown)param_iv_show();
    }
}

static void find_three(void *group,void *ta,void *tb,void *tc,void **oa,void **ob,void **oc,int depth,int *budget,int *panel_alive) {
    if(depth>24 || --*budget<0)return;
    if(!*oa && ew.cast(group,ta))*oa=group;
    if(!*ob && ew.cast(group,tb))*ob=group;
    if(!*oc && ew.cast(group,tc))*oc=group;
    if(group==panel)*panel_alive=1;
    if(*oa && *ob && *oc && *panel_alive)return;
    void *child=NULL;
    while((child=ew.next_view(group,child,0)) && *budget>0) {
        if(child==panel)*panel_alive=1;
        if(ew.cast(child,ew.group_class)) {
            find_three(child,ta,tb,tc,oa,ob,oc,depth+1,budget,panel_alive);
            if(*oa && *ob && *oc && *panel_alive)return;
        } else --*budget;
    }
}

static void close_slot(void *self,void *sender) {
    (void)sender;
    if(self==panel) {close_pending=1;atomic_fetch_add(&ml_status.closes,1);}
}

static void interval_label(char *buf,size_t cap,int seconds) {
    if(seconds<60)snprintf(buf,cap,"%d 秒",seconds);
    else if(seconds%60==0)snprintf(buf,cap,"%d 分",seconds/60);
    else snprintf(buf,cap,"%d分%d秒",seconds/60,seconds%60);
}
static void refresh_interval_text(void) {
    if(!interval_text)return;
    char buf[24];
    interval_label(buf,sizeof(buf),ml_intervals[atomic_load(&ml_status.interval_idx)]);
    ew.text_string(interval_text,string(buf));
}

/* 单击循环切档：5→10→…→240→5，立即上屏并请求 daemon。
   ack 锁定：daemon 状态滞后 ~1s，期间禁止按 daemon 旧值回同步（否则显示回跳） */
static void cycle_interval(void) {
    int next=(atomic_load(&ml_status.interval_idx)+1)%ml_interval_count;
    atomic_store(&ml_status.interval_idx,next);
    atomic_store(&ml_status.interval_request,ml_intervals[next]);
    param_iv_acked=0;
    refresh_interval_text();
}
static void interval_cycle_slot(void *self,void *sender) {
    (void)sender;
    if(self!=panel)return;
    atomic_fetch_add(&ml_status.clicks,1);
    cycle_interval();
}

static void switch_slot(void *self,void *sender) {
    (void)sender;
    if(self!=panel || !status_text)return;
    atomic_fetch_add(&ml_status.clicks,1);
    if(atomic_load(&ml_status.shoot_busy))return;
    int on=atomic_load(&ml_status.shoot_running);
    atomic_store(&ml_status.start_request,on?2:1);
    ew.text_string(status_text,string(on?"停止中…":"启动中…"));
    ew.text_color(status_text,0xffe0a53a);
    if(switch_track)ew.rectangle_color(switch_track,0xffe0a53a);
}

static void configure_item(void *item,const char *title,void *self,void (*method)(void *,void *)) {
    ew.item_options(item,0x12);
    ew.item_state(item,0);
    ew.item_disable(item,0);
    ew.item_icon(item,NULL);
    ew.item_font(item,NULL);
    ew.item_prior_font(item,NULL);
    ew.item_heading(item,string(""));
    ew.item_foot(item,string(""));
    ew.item_string(item,string(title));
    ew.item_press(item,(AcSlot){self,method});
    ew.item_disabled_press(item,(AcSlot){0});
}

static void hide_panel(void) {
    if(!panel)return;
    void *parent=pointer_at(panel,VIEW_PARENT);
    if(parent)ew.remove(parent,panel);
    ew.unlock(panel);
    panel=NULL;interval_text=NULL;status_text=NULL;switch_track=NULL;switch_knob=NULL;
    shown_running=-1;shown_frames=-1;shown_idx=-1;
    atomic_store(&ml_status.panel_visible,0);
}

static void *make_text(void *parent,AcRect rect,const char *text,uint32_t color) {
    void *view=ew.new_object(ew.text_class,NULL);
    ew.bounds(view,rect);
    ew.text_string(view,string(text));
    void *font=ew.font_resource;
    for(const unsigned char *p=(const unsigned char *)text;*p;++p)
        if(*p>=0x80){font=ew.font_zh_resource;break;}
    ew.text_font(view,ew.load_resource(font,ew.font_class));
    ew.text_color(view,color);
    ew.text_alignment(view,0x12);
    ew.add(parent,view,0);
    return view;
}

static void make_hit(AcRect rect,void (*slot)(void *,void *)) {
    void *item=ew.new_object(ew.item_class,NULL);
    configure_item(item,"",panel,slot);
    ew.item_options(item,0);
    ew.item_count(item,1);ew.item_number(item,0);
    ew.bounds(item,rect);
    ew.add(panel,item,0);
}

/* 边框+底色+文字的可点按钮 */
static void make_button(AcRect rect,const char *label,void (*slot)(void *,void *),uint32_t bg) {
    make_hit(rect,slot);
    void *border=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(border,(AcRect){rect.x1-2,rect.y1-2,rect.x2+2,rect.y2+2});
    ew.rectangle_color(border,0xff6a6a6a);
    ew.add(panel,border,0);
    void *fill=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(fill,rect);
    ew.rectangle_color(fill,bg);
    ew.add(panel,fill,0);
    make_text(panel,rect,label,0xffffffff);
}

static void make_switch(int cx,int y) {
    int tw=132,th=64,pad=8,ks=th-2*pad,b=2,x=cx-tw/2;
    make_hit((AcRect){x-b,y-b,x+tw+b,y+th+b},switch_slot);
    void *border=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(border,(AcRect){x-b,y-b,x+tw+b,y+th+b});
    ew.rectangle_color(border,0xff9a9a9a);
    ew.add(panel,border,0);
    switch_track=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(switch_track,(AcRect){x,y,x+tw,y+th});
    ew.rectangle_color(switch_track,0xff5a5a5a);
    ew.add(panel,switch_track,0);
    switch_knob_off=(AcRect){x+pad,y+pad,x+pad+ks,y+pad+ks};
    switch_knob_on=(AcRect){x+tw-pad-ks,y+pad,x+tw-pad,y+pad+ks};
    switch_knob=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(switch_knob,switch_knob_off);
    ew.rectangle_color(switch_knob,0xffffffff);
    ew.add(panel,switch_knob,0);
}

static void show_panel(void) {
    if(panel)return;
    /* 挂 liveview 层（跨模式切换常驻，拍摄时可看预览）；设置页仅作 fallback */
    void *parent=find(ew.liveview_class);
    if(!parent){atomic_store(&ml_status.error,12);return;}
    if(!parent){atomic_store(&ml_status.error,12);return;}
    AcRect r=bounds_of(parent);
    int width=r.x2-r.x1,height=r.y2-r.y1;
    if(width<240 || height<240 || width>2048 || height>2048) {atomic_store(&ml_status.error,12);return;}
    panel=ew.new_object(ew.group_class,NULL);
    ew.lock(panel);
    ew.bounds(panel,(AcRect){0,0,width,height});
    void *background=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(background,(AcRect){0,0,width,height});
    ew.rectangle_color(background,0xff161616);
    ew.add(panel,background,0);
    void *blocker=ew.new_object(ew.touch_class,NULL);
    AcPoint corners[]={{0,0},{width,0},{width,height},{0,height}};
    for(int i=0;i<4;i++)ew.touch_point[i](blocker,corners[i]);
    ew.add(panel,blocker,0);
    make_text(panel,(AcRect){16,8,width/2,48},"间隔拍摄",0xffffffff);
    make_text(panel,(AcRect){16,52,width/2,84},"照片模式 · 40MP RAW 序列",0xff9a9a9a);
    /* 左列：间隔（点击数值打开仿原生选择页，横屏 712×400 布局，固定控件宽度防拉伸） */
    make_text(panel,(AcRect){16,104,140,144},"间隔",0xffffffff);
    make_hit((AcRect){16,150,388,230},interval_cycle_slot);
    void *iborder=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(iborder,(AcRect){14,148,390,232});
    ew.rectangle_color(iborder,0xff6a6a6a);
    ew.add(panel,iborder,0);
    void *ifill=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(ifill,(AcRect){16,150,388,230});
    ew.rectangle_color(ifill,0xff383838);
    ew.add(panel,ifill,0);
    interval_text=make_text(panel,(AcRect){16,150,388,230},"",0xff43d17a);
    /* 右列：拍摄开关 */
    make_text(panel,(AcRect){440,104,width-16,144},"拍摄",0xffffffff);
    make_switch((440+(width>456?(width-16):600))/2,150);
    /* 状态行 */
    status_text=make_text(panel,(AcRect){16,250,width-16,300},"读取中…",0xffb8b8b8);
    /* 返回（左下，固定宽） */
    make_button((AcRect){16,316,180,384},"返回",close_slot,0xff383838);
    /* 打开时与 daemon 同步间隔显示 */
    int daemon_interval=atomic_load(&ml_status.shoot_interval);
    if(daemon_interval>0) {
        for(int i=0;i<ml_interval_count;i++)
            if(ml_intervals[i]==daemon_interval){atomic_store(&ml_status.interval_idx,i);break;}
    }
    refresh_interval_text();
    ew.add(parent,panel,0);
    atomic_store(&ml_status.panel_visible,1);
}

/* 设置页不再插「间隔拍摄」条目（用户定向 2026-11-14：只留参数面板入口）；
   本函数仅保留快门接管 hook 与控制页探测 */
static void inspect_menu(void *page,void *control) {
    (void)page;
    atomic_store(&ml_status.control_found,control!=NULL);
    hook_shutter(control);   /* 快门接管：主控制页出现即 hook（配置开关在 daemon） */
}

static AcPoint physical_point(AcPoint scene) {
    switch(int_at(root_object,0x4cd0)) {
        case 0:return scene;
        case 1:return (AcPoint){scene.y,712-scene.x};
        case 2:return (AcPoint){400-scene.x,712-scene.y};
        case 3:return (AcPoint){400-scene.y,scene.x};
        default:return (AcPoint){-1,-1};
    }
}

static void start_gesture(int command) {
    uint64_t from=atomic_load(&ml_status.point_from),to=atomic_load(&ml_status.point_to);
    gesture.from=(AcPoint){(int32_t)from,(int32_t)(from>>32)};
    gesture.to=(AcPoint){(int32_t)to,(int32_t)(to>>32)};
    int width=atomic_load(&ml_status.root_width),height=atomic_load(&ml_status.root_height);
    if(gesture.from.x>=width || gesture.to.x>=width ||
       gesture.from.y>=height || gesture.to.y>=height) {atomic_store(&ml_status.command_result,-4);return;}
    gesture.duration=command==4?80:320;
    gesture.start=ew.ticks();gesture.active=1;
    int hit=ew.touch_hit(root_object,1,0,physical_point(gesture.from));
    if(hit)atomic_fetch_add(&ml_status.touch_hits,1);
    void *t=pointer_at(root_object,0xb8);
    snprintf(ml_tap_target,sizeof(ml_tap_target),"down: %p %s hit=%d",
             t,class_name(t),hit);
    dump_pending=1;
}

void ml_ui_tick(void *context,int32_t *changed) {
    void *outer=pointer_at(context,0);
    if(!outer)return;
    void *application=ew.cast(outer,ew.wrapper_class)?pointer_at(outer,0x4b0):outer;
    void *root=application?ew.cast(application,ew.app_class):NULL;
    if(!root)return;
    if(root_object && root!=root_object) {hide_panel();}
    root_object=root;
    uint32_t now=ew.ticks();
    if(!last_scan || now-last_scan>=50) {
        void *page=NULL,*control=NULL,*liveview=NULL;int budget=4096,alive=0;
        find_three(root_object,ew.settings_class,ew.control_class,ew.liveview_class,&page,&control,&liveview,0,&budget,&alive);
        /* 面板被转场摘除（父层重建）→ 解锁旧对象后静默重建，不做 remove（父指针可能悬空） */
        if(panel && !alive) {
            ew.unlock(panel);
            panel=NULL;interval_text=NULL;status_text=NULL;switch_track=NULL;switch_knob=NULL;
            shown_running=-1;shown_frames=-1;shown_idx=-1;
            atomic_store(&ml_status.panel_visible,0);
            show_panel();
        }
        AcRect r=bounds_of(liveview?liveview:root_object);
        atomic_store(&ml_status.root_width,r.x2-r.x1);
        atomic_store(&ml_status.root_height,r.y2-r.y1);
        inspect_menu(page,control);inspect_param();last_scan=now;
        update_capture_badge(liveview,changed);
    }
    if(gesture.active) {
        uint32_t elapsed=now-gesture.start;
        if(elapsed>gesture.duration)elapsed=gesture.duration;
        AcPoint at={gesture.from.x+(gesture.to.x-gesture.from.x)*(int)elapsed/(int)gesture.duration,
                    gesture.from.y+(gesture.to.y-gesture.from.y)*(int)elapsed/(int)gesture.duration};
        ew.touch_move(root_object,0,physical_point(at));
        if(elapsed==gesture.duration) {
            ew.touch_hit(root_object,0,0,physical_point(gesture.to));
            gesture.active=0;dump_pending=1;atomic_store(&ml_status.command_result,1);
        }
        if(changed)*changed=1;
    }
    int command=gesture.active?0:atomic_exchange(&ml_status.command,0);
    if(command) {
        atomic_store(&ml_status.command_result,0);
        if(command==1)open_pending=1;
        else if(command==2)close_pending=1;
        else if(command==3) {
            void *control=find(ew.control_class);
            if(control)ew.open_settings(control,control);
            else atomic_store(&ml_status.command_result,-3);
        } else if(command==4 || command==5)start_gesture(command);
        else if(command==7)dump_pending=1;
        else if(command==8) {
            void *pannel=find(ew.pannel_class);
            if(pannel){ew.pannel_show(pannel);atomic_store(&ml_status.command_result,1);}
            else atomic_store(&ml_status.command_result,-7);
        } else if(command==9) {
            void *pannel=find(ew.pannel_class);
            if(pannel){ew.pannel_hide(pannel);atomic_store(&ml_status.command_result,1);}
            else atomic_store(&ml_status.command_result,-7);
        } else if(command==11 || command==12) {
            void *aod=find(ew.aod_class);
            if(aod){ew.group_visible(aod,command==11?0:1);
                    atomic_store(&ml_status.command_result,1);}
            else atomic_store(&ml_status.command_result,-7);
        }
        if(changed)*changed=1;
    }
    if(close_pending) {hide_panel();close_pending=0;if(changed)*changed=1;}
    if(open_pending) {show_panel();open_pending=0;dump_pending=1;if(changed)*changed=1;}
    /* 面板状态刷新：daemon 的 running/frames 变化时更新文字与开关 */
    if(panel && status_text && !atomic_load(&ml_status.shoot_busy)) {
        int running=atomic_load(&ml_status.shoot_running);
        int frames=atomic_load(&ml_status.shoot_frames);
        if(running!=shown_running || frames!=shown_frames) {
            if(running) {
                char buf[64];
                snprintf(buf,sizeof(buf),"拍摄中 · 已拍 %d 张",frames);
                ew.text_string(status_text,string(buf));
                ew.text_color(status_text,0xff43d17a);
            } else {
                ew.text_string(status_text,string(frames>0?"已停止":"就绪"));
                ew.text_color(status_text,0xff9a9a9a);
            }
            if(switch_track)ew.rectangle_color(switch_track,running?0xff43d17a:0xff5a5a5a);
            if(switch_knob)ew.bounds(switch_knob,running?switch_knob_on:switch_knob_off);
            shown_running=running;shown_frames=frames;
            if(changed)*changed=1;
        }
    } else if(!panel) shown_running=-1;
    /* 参数面板小按钮：跟随 daemon（拍摄中/配置开/关）三态刷新 */
    if(param_value_text) {
        int state=param_display_state();
        if(state!=param_shown) {
            param_show_state(state);
            if(changed)*changed=1;
        }
    }
    if(dump_pending)dump_tree();
}
