/* magiclapse GUI 插件 UI：参数面板选项（间隔拍摄开关 + 间隔时间卡片）、快门接管、
   倒计时角标；调试面板（panel 命令）保留间隔行/启停开关。
   后屏完整路径继承自 action-control；双屏共用参数、RAW 和状态显示。 */
#define _GNU_SOURCE
#include "magiclapse.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    VIEW_PARENT=0x30, VIEW_BOUNDS=0x50,
    SETTINGS_LIST=0x13f8, SETTINGS_ITEM=0x1568, SETTINGS_LOAD_SLOT=0x1770,
    SETTINGS_INDEX=0x1ab4, SETTINGS_NATIVE_COUNT=0x2860,
    LIST_COUNT=0x6b8, ITEM_REFRESH_SLOT=0x1a0
};

static struct {
    void *group_class,*rectangle_class,*text_class,*item_class,*touch_class;
    void *settings_class,*control_class,*font_class,*font_resource,*font_zh_resource,*wrapper_class,*app_class,*liveview_class;
    void *front_page_class,*front_param_icon_class,*shadow_text_class;
    void (*shadow_string)(void *,void *);
    void (*shadow_size)(void *,int32_t),(*shadow_offset)(void *,int32_t);
    void (*shadow_color)(void *,uint32_t),(*shadow_align)(void *,uint32_t);
    void (*group_opacity)(void *,int32_t);
    void *(*new_object)(void *,void *);
    void *(*cast)(void *,void *);
    void *(*new_string)(const char *,int32_t);
    void *(*load_resource)(void *,void *);
    void (*lock)(void *);
    void (*unlock)(void *);
    uint32_t (*ticks)(void);
    void (*bounds)(void *,AcRect);
    void (*add)(void *,void *,int32_t);
    void (*add_behind)(void *,void *,void *);
    void (*attach_observer)(AcSlot,void *,int32_t);
    void (*detach_observer)(AcSlot,void *);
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
    void *pannel_class,*dtbtn_class,*aod_class,*adv_text_class,*outline_class,*param_tail_class;
    void (*param_native_outline_changed)(void *,void *);
    void (*group_visible)(void *,int32_t);
    void (*pannel_show)(void *);
    void (*pannel_hide)(void *);
    int32_t (*touch_hit)(void *,int32_t,int32_t,AcPoint);
    int32_t (*touch_move)(void *,int32_t,AcPoint);
    void (*touch_point[4])(void *,AcPoint);
    void (*touch_retarget)(void *,int32_t);
} ew;

/* Optional on top of the verified rear-GUI ABI; a missing symbol leaves stock Format intact. */
static struct {
    void *metadata_auto,*metadata_class,*raw_label;
    void *(*auto_object)(void *,void *);
    void *(*variant_string)(void *);
    int32_t (*get_int)(void *),(*count)(void *),(*value)(void *,int32_t);
    void (*release)(void *,void *),(*update)(void *),(*label)(void *,void *);
    void (*pressed)(void *,uint8_t);
    int ready;
} format_ew;
static void prepare_raw_format(void);
static void update_dlog_option(void *root,int32_t *changed);
static void prepare_dlog_list(void);
static void update_dlog_color_card(void *panel,int32_t *changed);
static int prepare_param_style(void);
static void disarm_raw_format(void);

static int resume_after_deploy(void) {
    struct {
        void *system_auto,*system_class;
        void *(*auto_object)(void *,void *);
        int (*boot_mode)(void *);
        uint8_t (*running)(void *);
        void (*enable)(void *);
        void (*sleep)(void *,uint8_t),(*preview)(void *,uint8_t),(*screen)(void *,uint8_t);
        int (*exit_aod)(int);
    } deploy_wake;
#define WAKE_SYMBOL(field,name) do { \
    void *symbol=dlsym(RTLD_DEFAULT,name); \
    if(!symbol)return -7; \
    memcpy(&deploy_wake.field,&symbol,sizeof(symbol)); \
} while(0)
    WAKE_SYMBOL(system_auto,"ArchwaygSystem");
    WAKE_SYMBOL(system_class,"__vmt_ArchwaySystem");
    WAKE_SYMBOL(auto_object,"EwGetAutoObject");
    WAKE_SYMBOL(boot_mode,"ArchwaySystem_OnGetBootMode");
    WAKE_SYMBOL(running,"ArchwaySystem_IsDeviceRunning");
    WAKE_SYMBOL(enable,"ArchwaySystem_SimulateDeviceEnable");
    WAKE_SYMBOL(sleep,"ArchwaySystem_SetSleepStatus");
    WAKE_SYMBOL(preview,"ArchwaySystem_SetTargetLiveviewStreamState");
    WAKE_SYMBOL(screen,"ArchwaySystem_SetScreenStatus");
    WAKE_SYMBOL(exit_aod,"display_controller_exit_aod");
#undef WAKE_SYMBOL
    void *system=deploy_wake.auto_object(deploy_wake.system_auto,deploy_wake.system_class);
    if(!system || deploy_wake.boot_mode(system)!=1)return -7;
    if(deploy_wake.running(system))return 1;
    /* Weston defers requests to power on a panel until it has exited AOD. */
    if(deploy_wake.exit_aod(0))return -7;
    deploy_wake.enable(system);
    deploy_wake.sleep(system,0);
    deploy_wake.preview(system,1);
    deploy_wake.screen(system,1);
    return deploy_wake.running(system)?1:-7;
}

static void *panel,*root_object;
static void *interval_text,*status_text,*switch_track,*switch_knob;
static AcRect switch_knob_off,switch_knob_on;
static int open_pending,close_pending,dump_pending;
static int shown_running=-1,shown_frames=-1,shown_idx=-1;
static uint32_t last_scan;
static int front_display;
static struct {int active;uint32_t start,duration;AcPoint from,to;} gesture;
static size_t debug_used;
char ml_tap_target[96];

/* 原生快门接管：拍摄中始终可停；空闲时由 enabled 决定是否启动间隔拍摄。 */
static void *shutter_page;         /* hook 所在的 CameraCtrlPage（兼作 slot.object 校验） */

/* —— 主页面间隔拍摄角标：空闲显示间隔，拍摄中显示倒计时 —— */
static AcRect bounds_of(void *object);
static void *pointer_at(void *object,size_t offset);
static void *make_text(void *parent,AcRect rect,const char *text,uint32_t color);
static void *find(void *type);
static void *string(const char *text);
static void interval_label(char *buf,size_t cap,int seconds);
static void *front_badge_placement(void *layer,AcRect *rect);
static void *capture_badge,*capture_badge_layer;
static int badge_running=-1,badge_remaining=-1,badge_interval=-1;
enum {BADGE_WIDTH=224,BADGE_HEIGHT=44,FRONT_BADGE_GAP=6,REAR_BADGE_MARGIN=8,REAR_BADGE_Y=130};
/* 两屏取景页原厂 EV 读数均使用 MenuShadowText 的这组样式。 */
enum {EV_FONT_SIZE=32,EV_OPACITY=204,EV_SHADOW_OFFSET=2,EV_RIGHT_VCENTER=0x14};

static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return ts.tv_sec*1000000L+ts.tv_nsec/1000;
}
static void place_capture_badge(AcRect rect) {
    ew.bounds(capture_badge,rect);
    /* 原厂 setter 根据 Bounds 重排前景字和阴影，宽度变化时也要调用。 */
    ew.shadow_offset(capture_badge,EV_SHADOW_OFFSET);
}
static int mount_capture_badge(void *parent,AcRect rect) {
    if(!capture_badge) {
        /* 独立创建原厂文字对象，不复用或修改正在显示 EV 的实例。 */
        capture_badge=ew.new_object(ew.shadow_text_class,NULL);
        if(!capture_badge)return 0;
        ew.lock(capture_badge);
        ew.shadow_size(capture_badge,EV_FONT_SIZE);
        ew.shadow_align(capture_badge,EV_RIGHT_VCENTER);
        ew.shadow_color(capture_badge,0xffffffff);
        ew.group_opacity(capture_badge,EV_OPACITY);
    }
    place_capture_badge(rect);
    /* 直到拆下角标前保持宿主有效，即使它已离开当前取景树。 */
    ew.lock(parent);
    ew.add(parent,capture_badge,0);
    capture_badge_layer=parent;
    return 1;
}
/* 原厂普通拍照谓词读取 GUI 已订阅的 CapMode；在已校验的固件上不使用 self。
   符号不可用时不显示依赖普通拍照模式的界面。 */
static int is_normal_photo(void) {
    return ew.is_normal_photo && ew.is_normal_photo(NULL);
}
static void update_capture_badge(void *liveview,int32_t *changed) {
    int running=atomic_load(&ml_status.shoot_running);
    int interval=atomic_load(&ml_status.shoot_interval);
    int visible=liveview && (running || (atomic_load(&ml_status.enable_cfg) && interval>0))
        && is_normal_photo();
    AcRect rect={0};
    void *host=liveview;
    if(visible && front_display) {
        host=front_badge_placement(liveview,&rect);
        visible=host!=NULL;
    } else if(visible) {
        AcRect area=bounds_of(liveview);
        int right=area.x2-area.x1-REAR_BADGE_MARGIN;
        int left=right>BADGE_WIDTH?right-BADGE_WIDTH:0;
        rect=(AcRect){left,REAR_BADGE_Y,right,REAR_BADGE_Y+BADGE_HEIGHT};
        visible=right>EV_SHADOW_OFFSET && rect.y2<=area.y2-area.y1;
    }
    if(capture_badge_layer && (!visible || host!=capture_badge_layer
       || pointer_at(capture_badge,VIEW_PARENT)!=capture_badge_layer)) {
        if(pointer_at(capture_badge,VIEW_PARENT)==capture_badge_layer)
            ew.remove(capture_badge_layer,capture_badge);
        ew.unlock(capture_badge_layer);
        capture_badge_layer=NULL;
        if(changed)*changed=1;
    }
    if(!visible)return;
    if(!capture_badge_layer) {
        if(!mount_capture_badge(host,rect))return;
        if(changed)*changed=1;
    } else {
        AcRect old=bounds_of(capture_badge);
        if(memcmp(&old,&rect,sizeof(old))) {
            place_capture_badge(rect);
            if(changed)*changed=1;
        }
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
    ew.shadow_string(capture_badge,string(buf));
    badge_running=running;
    badge_remaining=remaining;
    badge_interval=interval;
    if(changed)*changed=1;
}

static void snapshot_hook(void *self,void *sender) {
    if(self==shutter_page && is_normal_photo() && !atomic_load(&ml_status.shoot_busy)) {
        int running=atomic_load(&ml_status.shoot_running);
        if(running || atomic_load(&ml_status.enable_cfg)) {
            atomic_store(&ml_status.start_request,running?ML_STOP:ML_START_SHUTTER);
            atomic_store(&ml_status.shoot_busy,1);
            return;
        }
    }
    ew.native_snapshot(self,sender);
}

/* 页面对象内找 {page,&OnPressSnapshot} 形态的 slot 并置换。
   页面重建（地址变）→ 重 hook 新页；旧对象随树销毁或被 EW Init 重置，
   snapshot_hook 的 self==shutter_page 校验挡掉一切残留调用 */
static void hook_shutter(void *page) {
    if(!page || shutter_page==page)return;
    shutter_page=NULL;
    atomic_store(&ml_status.shutter_hooked,0);
    char *p=(char *)page;
    for(size_t off=0x40;off<0x4000;off+=8) {
        AcSlot slot;memcpy(&slot,p+off,sizeof(slot));
        if(slot.object==page && slot.method==ew.native_snapshot) {
            shutter_page=page;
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

int ml_ui_prepare(int front_only) {
    front_display=front_only;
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
    RESOLVE(shadow_text_class,"__vmt_MenuShadowText");
    RESOLVE(shadow_string,"MenuShadowText_OnSetString");
    RESOLVE(shadow_size,"MenuShadowText_OnSetFontSize");
    RESOLVE(shadow_align,"MenuShadowText_OnSetAlignment");
    RESOLVE(shadow_offset,"MenuShadowText_OnSetShadowOfftet");
    RESOLVE(shadow_color,"MenuShadowText_OnSetColor");
    RESOLVE(group_opacity,"CoreGroup__OnSetOpacity");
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
    RESOLVE(add_behind,"CoreGroup__AddBehind");
    RESOLVE(attach_observer,"EwAttachObjObserver");
    RESOLVE(detach_observer,"EwDetachObjObserver");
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
    RESOLVE(outline_class,"__vmt_DjiWebView2Outline");
    RESOLVE(param_tail_class,"__vmt_DjiWebView2Image");
    RESOLVE(param_native_outline_changed,"ImageSettingImageSettingPannel_onOutlinePosChg");
    RESOLVE(aod_class,"__vmt_LiveviewAodPage");
    RESOLVE(adv_text_class,"__vmt_MenuAdvancedText");
    RESOLVE(group_visible,"CoreGroup__OnSetVisible");
    RESOLVE(pannel_show,"ImageSettingImageSettingPannel_ShowThisPage");
    RESOLVE(pannel_hide,"ImageSettingImageSettingPannel_HideThisPage");
    RESOLVE(touch_hit,"CoreRoot__DriveMultiTouchHitting");
    RESOLVE(touch_move,"CoreRoot__DriveMultiTouchMovement");
    RESOLVE(touch_retarget,"CoreSimpleTouchHandler_OnSetRetargetOffset");
    RESOLVE(touch_point[0],"CoreQuadView__OnSetPoint1");
    RESOLVE(touch_point[1],"CoreQuadView__OnSetPoint2");
    RESOLVE(touch_point[2],"CoreQuadView__OnSetPoint3");
    RESOLVE(touch_point[3],"CoreQuadView__OnSetPoint4");
#undef RESOLVE
    void *symbol=dlsym(RTLD_DEFAULT,"ArchwayCamera_IsNormalPhoto");
    memcpy(&ew.is_normal_photo,&symbol,sizeof(symbol));
    if(front_display) {
        ew.front_page_class=dlsym(RTLD_DEFAULT,"__vmt_LiveviewLiveviewPage");
        ew.front_param_icon_class=dlsym(RTLD_DEFAULT,"__vmt_LiveviewImageSettingIcon");
    }
    if(!front_display)prepare_dlog_list();
    prepare_raw_format();
    int style_ready=prepare_param_style();
    return front_display && (!ew.is_normal_photo || !style_ready)?-1:0;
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

/* 两张间隔卡片参与原厂 Outline 排版，但只复用 DynamicTextBtn 的
   渲染组件和样式，不进入原厂按钮数组，也不绑定原厂参数。 */
enum {
    PARAM_OUTLINE=0x8f0, PARAM_TAIL=0x1020, PARAM_NATIVE_BTNS=0x1f0, PARAM_NATIVE_COUNT=0x2468,
    VIEW_FRONT=0x20, VIEW_BEHIND=0x28, VIEW_FLAGS=0x40,
    FLAG_VISIBLE=0x1, FLAG_OUTLINE=0x200, FLAG_EMBEDDED=0x400,
    TOUCH_LEAVE_SLOT=0x80, TOUCH_ENTER_SLOT=0x90, TOUCH_RELEASE_SLOT=0xb0,
    TOUCH_PRESS_SLOT=0xc0, TOUCH_HIT_POS=0xf0, TOUCH_CURRENT_POS=0xf8,
    TOUCH_RETARGET_CONDITION=0x108, TOUCH_DIRECT_EVENTS=0x118,
    TOUCH_INSIDE=0x11a, TOUCH_AUTO_DEFLECTED=0x11b,
    PARAM_RETARGET=20, PARAM_RETARGET_DIRECTIONS=0x0f,
    DTBTN_BACKGROUND=0x1d0, DTBTN_TITLE=0x5a8, DTBTN_VALUE=0xaa0,
    ROUND_RADIUS=0x3b8, ADV_TEXT_ALIGN=0x4e0, ADV_TEXT_SIZE=0x4e4,
    ADV_TEXT_COLOR=0x4e8, ADV_TEXT_GAP=0x4f0
};
static void *front_badge_placement(void *layer,AcRect *rect) {
    if(!ew.front_page_class || !ew.front_param_icon_class || !(int_at(layer,VIEW_FLAGS)&FLAG_VISIBLE))return NULL;
    int budget=1024;
    void *icon=find_group(layer,ew.front_param_icon_class,0,&budget);
    void *page=icon?pointer_at(icon,VIEW_PARENT):NULL;
    if(!page || !ew.cast(page,ew.front_page_class) || pointer_at(page,VIEW_PARENT)!=layer
       || !(int_at(page,VIEW_FLAGS)&FLAG_VISIBLE))return NULL;
    /* Use the stock icon's parent coordinates. The native canvas can have a
       different logical size from the 342px screen and can move with layout. */
    AcRect area=bounds_of(page),r=bounds_of(icon);
    int32_t w=area.x2-area.x1,h=area.y2-area.y1;
    const int margin=FRONT_BADGE_GAP;
    if(r.x1<0 || r.y1<0 || r.x2<=r.x1 || r.y2<=r.y1 || r.x2>w
       || r.x2<=margin+EV_SHADOW_OFFSET || r.y2>h-margin-BADGE_HEIGHT)return NULL;
    int32_t x=r.x2-BADGE_WIDTH,y=r.y2+margin;
    if(x<margin)x=margin;
    *rect=(AcRect){x,y,r.x2,y+BADGE_HEIGHT};
    return page;
}

typedef struct {void *view,*background,*title,*value,*touch;} ParamCard;
typedef struct {int count,w,h;void *sample;} ParamGrid;
typedef struct {AcRect bounds;uint32_t align,color;int32_t size,gap;} ParamTextStyle;
typedef struct {AcRect background;int32_t radius;ParamTextStyle title,value;} ParamStyle;
static struct {
    void *round_class;
    const uint32_t *idle,*pressed;
    void (*round_bounds)(void *,AcRect);
    void (*round_radius)(void *,int32_t);
    void (*round_color)(void *,uint32_t);
    void (*text_string)(void *,void *);
    void (*text_size)(void *,int32_t),(*text_gap)(void *,int32_t);
    void (*text_align)(void *,uint32_t),(*text_color)(void *,uint32_t);
    int ready;
} param_ew;
static ParamStyle param_style;
static void *param_pannel;
static ParamCard param_toggle_card,param_interval_card;
static int param_shown=-1, param_iv_shown=-1;
static int param_iv_acked=1;       /* daemon 未确认本地调档时避免显示回跳 */
static void cycle_interval(void);
static void refresh_interval_text(void);

static void *param_part(void *pannel,size_t offset) {return (char *)pannel+offset;}

static int prepare_param_style(void) {
#define STYLE_SYMBOL(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return 0; memcpy(&param_ew.field,&p,sizeof(p));} while(0)
    STYLE_SYMBOL(round_class,"__vmt_MenuRoundRectangleComponent");
    STYLE_SYMBOL(idle,"ApperanceStyleControlCenterBgIdleColor");
    STYLE_SYMBOL(pressed,"ApperanceStyleControlCenterBgPressColor");
    STYLE_SYMBOL(round_bounds,"MenuRoundRectangleComponent_OnSetBounds");
    STYLE_SYMBOL(round_radius,"MenuRoundRectangleComponent_OnSetRadius");
    STYLE_SYMBOL(round_color,"MenuRoundRectangleComponent_OnSetColor");
    STYLE_SYMBOL(text_string,"MenuAdvancedText_OnSetFormatString");
    STYLE_SYMBOL(text_size,"MenuAdvancedText_OnSetFontSize");
    STYLE_SYMBOL(text_gap,"MenuAdvancedText_OnSetTextGap");
    STYLE_SYMBOL(text_align,"MenuAdvancedText_OnSetAlignment");
    STYLE_SYMBOL(text_color,"MenuAdvancedText_OnSetColor");
#undef STYLE_SYMBOL
    return param_ew.ready=1;
}

static int param_display_state(void) {
    if(atomic_load(&ml_status.shoot_running))return 2;
    return atomic_load(&ml_status.enable_cfg)?1:0;
}
static void param_show_state(int state) {
    void *value=param_toggle_card.value;
    if(!value)return;
    param_ew.text_string(value,string(state==2?"拍摄中":state==1?"开":"关"));
    param_shown=state;
}
static int param_interval_seconds(void) {
    return front_display?atomic_load(&ml_status.shoot_interval)
        :ml_intervals[atomic_load(&ml_status.interval_idx)];
}
static void param_iv_show(void) {
    if(!param_interval_card.value)return;
    char buf[24];
    int seconds=param_interval_seconds();
    interval_label(buf,sizeof(buf),seconds);
    param_ew.text_string(param_interval_card.value,string(buf));
    param_iv_shown=seconds;
}
static void param_toggle(void) {
    if(atomic_load(&ml_status.shoot_busy) || atomic_load(&ml_status.shoot_running))return;
    atomic_fetch_add(&ml_status.param_clicks,1);
    /* 只改配置；显示等待 daemon 确认。 */
    ml_request_enable(!atomic_load(&ml_status.enable_cfg));
}
static int touch_tap(const unsigned char *touch) {
    /* 原厂移交会对旧 handler 发一次取消式释放，即使触点还在卡片内。 */
    if(!touch[TOUCH_INSIDE] || touch[TOUCH_AUTO_DEFLECTED])return 0;
    /* SimpleTouchHandler 和真卡片用同一移交阈值。即使未找到接手的滚动器，
       释放点也不能把拖动末尾当成点击。位移在 handler 本地坐标系中比较。 */
    AcPoint hit,current;
    memcpy(&hit,touch+TOUCH_HIT_POS,sizeof(hit));
    memcpy(&current,touch+TOUCH_CURRENT_POS,sizeof(current));
    int64_t dx=(int64_t)current.x-hit.x,dy=(int64_t)current.y-hit.y;
    return dx>-PARAM_RETARGET && dx<PARAM_RETARGET && dy>-PARAM_RETARGET && dy<PARAM_RETARGET;
}
static ParamCard *param_touch_card(void *self,void *sender) {
    ParamCard *card=self==param_toggle_card.view?&param_toggle_card:&param_interval_card;
    return self && sender && self==card->view && sender==card->touch?card:NULL;
}
static void param_leave(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if(card)param_ew.round_color(card->background,*param_ew.idle);
}
static void param_enter(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if(card && param_pannel && pointer_at(self,VIEW_PARENT)==param_pannel && touch_tap(sender))
        param_ew.round_color(card->background,*param_ew.pressed);
}
static void param_release(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if(!card)return;
    param_ew.round_color(card->background,*param_ew.idle);
    if(!param_pannel || !atomic_load(&ml_status.param_visible) || !is_normal_photo()
       || !(int_at(param_pannel,VIEW_FLAGS)&FLAG_VISIBLE)
       || pointer_at(self,VIEW_PARENT)!=param_pannel || !touch_tap(sender))return;
    if(front_display && !atomic_load(&ml_status.param_config_ready))return;
    if(card==&param_toggle_card)param_toggle();
    else if(front_display) {
        /* 前后屏共同读 daemon；不把尚未送达的值当成已生效。 */
        if(atomic_load(&ml_status.shoot_running) || atomic_load(&ml_status.shoot_busy))return;
        int interval=atomic_load(&ml_status.shoot_interval);
        int next=0;
        for(int i=0;i<ml_interval_count;i++)if(ml_intervals[i]==interval) {
            next=(i+1)%ml_interval_count;
            break;
        }
        atomic_fetch_add(&ml_status.param_clicks,1);
        atomic_store(&ml_status.interval_request,ml_intervals[next]);
    } else {
        atomic_fetch_add(&ml_status.param_clicks,1);
        cycle_interval();
        param_iv_show();
    }
}

static int usable_style_bounds(AcRect r) {
    return r.x1>=-512 && r.y1>=-256 && r.x2<=1024 && r.y2<=512 && r.x1<r.x2 && r.y1<r.y2;
}
static ParamTextStyle read_param_text_style(void *view) {
    return (ParamTextStyle){bounds_of(view),int_at(view,ADV_TEXT_ALIGN),int_at(view,ADV_TEXT_COLOR),
                            int_at(view,ADV_TEXT_SIZE),int_at(view,ADV_TEXT_GAP)};
}
static int read_param_style(void *sample,ParamStyle *style) {
    if(!param_ew.ready || !sample)return 0;
    /* 取当前布局的局部边界和标量样式；不复制 EW 对象、图片或观察者。 */
    void *bg=param_part(sample,DTBTN_BACKGROUND),*title=param_part(sample,DTBTN_TITLE),
         *value=param_part(sample,DTBTN_VALUE);
    if(!ew.cast(bg,param_ew.round_class) || !ew.cast(title,ew.adv_text_class)
       || !ew.cast(value,ew.adv_text_class) || pointer_at(bg,VIEW_PARENT)!=sample
       || pointer_at(title,VIEW_PARENT)!=sample || pointer_at(value,VIEW_PARENT)!=sample)return 0;
    *style=(ParamStyle){bounds_of(bg),int_at(bg,ROUND_RADIUS),
                        read_param_text_style(title),read_param_text_style(value)};
    return usable_style_bounds(style->background) && usable_style_bounds(style->title.bounds)
        && usable_style_bounds(style->value.bounds);
}
static void apply_param_text_style(void *view,ParamTextStyle style) {
    ew.bounds(view,style.bounds);
    param_ew.text_align(view,style.align);
    param_ew.text_color(view,style.color);
    param_ew.text_size(view,style.size);
    param_ew.text_gap(view,style.gap);
}
static void size_param_card(ParamCard *card,ParamGrid grid,const ParamStyle *style) {
    AcRect old=bounds_of(card->view);
    int w=grid.w,h=grid.h;
    ew.bounds(card->view,(AcRect){old.x1,old.y1,old.x1+w,old.y1+h});
    param_ew.round_bounds(card->background,style->background);
    param_ew.round_radius(card->background,style->radius);
    apply_param_text_style(card->title,style->title);
    apply_param_text_style(card->value,style->value);
    AcPoint corners[]={{0,0},{w,0},{w,h},{0,h}};
    for(int i=0;i<4;i++)ew.touch_point[i](card->touch,corners[i]);
}
static void drop_param_card(ParamCard *card) {
    if(!card->view)return;
    if(pointer_at(card->view,VIEW_PARENT)==param_pannel && param_pannel)
        ew.remove(param_pannel,card->view);
    ew.unlock(card->view);
    *card=(ParamCard){0};
}
static int create_param_card(ParamCard *card,const char *title,ParamGrid grid,const ParamStyle *style) {
    card->view=ew.new_object(ew.group_class,NULL);
    if(!card->view)return 0;
    ew.lock(card->view);
    card->background=ew.new_object(param_ew.round_class,NULL);
    card->title=ew.new_object(ew.adv_text_class,NULL);
    card->value=ew.new_object(ew.adv_text_class,NULL);
    card->touch=ew.new_object(ew.touch_class,NULL);
    if(!card->background || !card->title || !card->value || !card->touch) {
        drop_param_card(card);
        return 0;
    }
    ew.add(card->view,card->background,0);
    ew.add(card->view,card->title,0);
    ew.add(card->view,card->value,0);
    param_ew.round_color(card->background,*param_ew.idle);
    param_ew.text_string(card->title,string(title));
    /* 保持原厂拖动移交；按下只改底色，只有有效释放才改设置。 */
    ew.touch_retarget(card->touch,PARAM_RETARGET);
    unsigned char *touch=card->touch;
    const uint32_t directions=PARAM_RETARGET_DIRECTIONS;
    memcpy(touch+TOUCH_RETARGET_CONDITION,&directions,sizeof(directions));
    touch[TOUCH_DIRECT_EVENTS]=1;
    AcSlot leave={card->view,param_leave},enter={card->view,param_enter},release={card->view,param_release};
    memcpy(touch+TOUCH_LEAVE_SLOT,&leave,sizeof(leave));
    memcpy(touch+TOUCH_ENTER_SLOT,&enter,sizeof(enter));
    memcpy(touch+TOUCH_PRESS_SLOT,&enter,sizeof(enter));
    memcpy(touch+TOUCH_RELEASE_SLOT,&release,sizeof(release));
    ew.add(card->view,card->touch,0);
    size_param_card(card,grid,style);
    return 1;
}

static ParamGrid read_param_grid(void *pannel) {
    void *outline=param_part(pannel,PARAM_OUTLINE),*tail=param_part(pannel,PARAM_TAIL);
    int n=int_at(pannel,PARAM_NATIVE_COUNT);
    if(n<1 || n>4 || !ew.cast(outline,ew.outline_class) || !ew.cast(tail,ew.param_tail_class)
       || pointer_at(outline,VIEW_PARENT)!=pannel || pointer_at(tail,VIEW_PARENT)!=pannel)
        return (ParamGrid){0};
    /* 对照原厂数组与 Outline 实际扫描的兄弟链；不接受另一组布局或瞬态重建。 */
    void *c=pointer_at(outline,VIEW_FRONT),*last=NULL;
    int i=0;
    for(int budget=32;c && c!=tail && budget;--budget,c=pointer_at(c,VIEW_FRONT)) {
        if(c==param_toggle_card.view || c==param_interval_card.view)continue;
        int f=int_at(c,VIEW_FLAGS);
        if(f&FLAG_OUTLINE)return (ParamGrid){0};
        if(!(f&FLAG_EMBEDDED))continue;
        if(i>=n || c!=pointer_at(pannel,PARAM_NATIVE_BTNS+i*sizeof(void *))
           || !(f&FLAG_VISIBLE) || !ew.cast(c,ew.dtbtn_class))return (ParamGrid){0};
        last=c;
        ++i;
    }
    if(c!=tail || i!=n)return (ParamGrid){0};
    AcRect r=bounds_of(last);
    int w=r.x2-r.x1,h=r.y2-r.y1;
    return w>=128 && w<=512 && h>=80 && h<=256?(ParamGrid){n,w,h,last}:(ParamGrid){0};
}
static int param_cards_in_order(void *pannel) {
    void *tail=param_part(pannel,PARAM_TAIL);
    return param_toggle_card.view && param_interval_card.view
        && pointer_at(tail,VIEW_BEHIND)==param_interval_card.view
        && pointer_at(param_interval_card.view,VIEW_BEHIND)==param_toggle_card.view
        && pointer_at(param_toggle_card.view,VIEW_PARENT)==pannel
        && pointer_at(param_interval_card.view,VIEW_PARENT)==pannel;
}
static void param_outline_changed(void *self,void *sender) {
    /* 仅在原厂的 Outline 观察者内临时扩展计数。该回调只做布局失效和
       UpdatePosition（算滚动下界），不遍历按钮数组；其余原厂逻辑看到原计数。 */
    if(!self || self!=param_pannel || !param_cards_in_order(self) || !is_normal_photo()
       || !(int_at(self,VIEW_FLAGS)&FLAG_VISIBLE)) {
        ew.param_native_outline_changed(self,sender);
        return;
    }
    ParamGrid grid=read_param_grid(self);
    if(!grid.count) {ew.param_native_outline_changed(self,sender);return;}
    int32_t visible_count=grid.count+2, native_count=grid.count;
    void *count=param_part(self,PARAM_NATIVE_COUNT);
    memcpy(count,&visible_count,sizeof(visible_count));
    ew.param_native_outline_changed(self,sender);
    memcpy(count,&native_count,sizeof(native_count));
}
static void drop_param_cards(int restore_position) {
    if(!param_pannel)return;
    void *p=param_pannel,*outline=param_part(p,PARAM_OUTLINE);
    drop_param_card(&param_toggle_card);
    drop_param_card(&param_interval_card);
    ew.detach_observer((AcSlot){p,param_outline_changed},outline);
    ew.attach_observer((AcSlot){p,ew.param_native_outline_changed},outline,0);
    if(restore_position)ew.param_native_outline_changed(p,outline);
    param_pannel=NULL;
    param_shown=param_iv_shown=-1;
    ew.unlock(p);
}
static void sync_param_interval(void) {
    int di=atomic_load(&ml_status.shoot_interval);
    int idx=atomic_load(&ml_status.interval_idx);
    if(di>0 && di==ml_intervals[idx])param_iv_acked=1;
    else if(param_iv_acked && di>0) {
        for(int i=0;i<ml_interval_count;i++)
            if(ml_intervals[i]==di){atomic_store(&ml_status.interval_idx,i);break;}
        refresh_interval_text();
    }
}
static void insert_param_cards(void *pannel) {
    void *tail=param_part(pannel,PARAM_TAIL);
    ParamCard *cards[]={&param_toggle_card,&param_interval_card};
    /* refreshBtns 只摘原厂数组中的节点；重建后将两张卡片移回原厂末尾。 */
    for(size_t i=0;i<sizeof(cards)/sizeof(*cards);i++) {
        void *view=cards[i]->view;
        if(pointer_at(view,VIEW_PARENT)==pannel)ew.remove(pannel,view);
        ew.add_behind(pannel,view,tail);
        ew.embedded(view,1);
    }
}
/* Photo PRO Format is a stock cycle, not a popup. Keep its option model and only
   interpose on the one confirmed release slot: JPEG → JPEG+RAW → RAW → JPEG.
   The third position is display/policy only; no unsupported enum reaches DJI. */
enum {
    PHOTO_FORMAT_OPTION=0xf68, FORMAT_CHOICE=0x170, FORMAT_VALUE_LABEL=0xaa0,
    FORMAT_TOUCH=0x1038, FORMAT_BLOCKED=0x1110, FORMAT_DISABLED=0x1153,
    FORMAT_BEHAVIOR=0x1218, FORMAT_CMD=0x60, PHOTO_FORMAT_CMD=703,
    ADV_TEXT_FORMAT_STRING=0x4b8,
    FORMAT_JPEG=2, FORMAT_JPEG_RAW=3
};
static const char *raw_gate_dir="/run/magiclapse-gui/raw-format";
static int raw_gate_fd=-1,raw_rear_lease=-1,format_shows_raw;
static void *format_button,*format_panel;

static void prepare_raw_format(void) {
#define FORMAT_SYMBOL(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return; memcpy(&format_ew.field,&p,sizeof(p));} while(0)
    FORMAT_SYMBOL(metadata_auto,"MetaDatagMetadata");
    FORMAT_SYMBOL(metadata_class,"__vmt_MetaDataMetadataClass");
    FORMAT_SYMBOL(auto_object,"EwGetAutoObject");
    FORMAT_SYMBOL(variant_string,"EwGetVariantOfString");
    FORMAT_SYMBOL(raw_label,"Stringssid_image_photo_format_raw");
    FORMAT_SYMBOL(get_int,"DjiDataBaseItem__GetInt");
    FORMAT_SYMBOL(count,"DjiDataBaseItem__GetOptionNum");
    FORMAT_SYMBOL(value,"DjiDataBaseItem__GetOptionInt");
    FORMAT_SYMBOL(release,"ImageSettingDynamicTextBtn_OnRelease");
    FORMAT_SYMBOL(update,"ImageSettingDynamicTextBtn_UpdateViewState");
    FORMAT_SYMBOL(pressed,"ImageSettingDynamicTextBtn_OnSetPressed");
    FORMAT_SYMBOL(label,"MenuAdvancedText_OnSetFormatString");
#undef FORMAT_SYMBOL
    format_ew.ready=1;
}
static void *photo_format_option(void) {
    if(!format_ew.ready)return NULL;
    void *metadata=format_ew.auto_object(format_ew.metadata_auto,format_ew.metadata_class);
    return metadata?(char *)metadata+PHOTO_FORMAT_OPTION:NULL;
}
static int supported_format(void *option) {
    return option && int_at(option,FORMAT_CMD)==PHOTO_FORMAT_CMD && format_ew.count(option)==2
        && format_ew.value(option,0)==FORMAT_JPEG && format_ew.value(option,1)==FORMAT_JPEG_RAW;
}
/* The compactor still uses only the locked, empty selected inode.  UI writers
   serialize changes separately so either screen can revoke the other owner. */
static int raw_directory(void) {
    int dir=open(raw_gate_dir,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir>=0) {
        struct stat st;
        if(!fstat(dir,&st) && st.st_uid==geteuid() && (st.st_mode&0777)==0700)return dir;
        close(dir);
    }
    return -1;
}
static int same_raw_file(int dir,const char *name,int fd) {
    struct stat st,current;
    return !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid()
        && (st.st_mode&0777)==0600 && !st.st_size
        && !fstatat(dir,name,&current,AT_SYMLINK_NOFOLLOW)
        && st.st_dev==current.st_dev && st.st_ino==current.st_ino;
}
static int raw_control_lock(int dir,const char *name) {
    int fd=openat(dir,name,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    if(fd>=0) {
        if(!flock(fd,LOCK_EX|LOCK_NB) && same_raw_file(dir,name,fd))return fd;
        close(fd);
    }
    return -1;
}
static int raw_file_state(int dir,const char *name) {
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return errno==ENOENT?0:-1;
    int locked=flock(fd,LOCK_SH|LOCK_NB);
    int busy=locked<0 && errno==EWOULDBLOCK;
    int state=same_raw_file(dir,name,fd)?(busy?1:(locked<0?-1:0)):-1;
    close(fd);
    return state;
}
static int raw_compactor_online(int dir) {
    /* Compactor holds the directory exclusively while the watch is registered. */
    /* Reopen: probing must not hold a shared lock on a caller-owned fd. */
    int fd=openat(dir,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    int ready=flock(fd,LOCK_SH|LOCK_NB)<0 && errno==EWOULDBLOCK;
    close(fd);
    return ready;
}
static int raw_peer_ready(int dir) {
    if(!front_display) {
        if(raw_rear_lease<0)raw_rear_lease=raw_control_lock(dir,".rear-shared");
        return 1; /* Rear continues to work with a stock or unmodified front. */
    }
    return raw_file_state(dir,".rear-shared")==1;
}
static void forget_raw_owner(void) {
    if(raw_gate_fd>=0)close(raw_gate_fd);
    raw_gate_fd=-1;
}
static int arm_raw_format(int dir) {
    char stage[256];
    int n=snprintf(stage,sizeof(stage),"%s/.selected.XXXXXX",raw_gate_dir);
    if(n<0 || (size_t)n>=sizeof(stage))return 0;
    int fd=mkstemp(stage);
    if(fd<0)return 0;
    if(fcntl(fd,F_SETFD,FD_CLOEXEC) || flock(fd,LOCK_EX|LOCK_NB)
       || renameat(AT_FDCWD,stage,dir,"selected")) {
        (void)unlink(stage);
        close(fd);
        return 0;
    }
    raw_gate_fd=fd;
    return 1;
}
static void disarm_raw_format(void) {
    if(raw_gate_fd<0)return;
    int dir=raw_directory();
    if(dir>=0) {
        int guard=raw_control_lock(dir,".ui-transition");
        if(guard>=0) {
            if(same_raw_file(dir,"selected",raw_gate_fd))(void)unlinkat(dir,"selected",0);
            close(guard);
        }
        close(dir);
    }
    /* Even if unlink or the mutex fails, releasing the owner invalidates the gate. */
    forget_raw_owner();
}
static void paint_raw_format(int selected,int32_t *changed) {
    if(!format_button)return;
    if(selected) {
        void *view=(char *)format_button+FORMAT_VALUE_LABEL;
        void *before=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        void *text=format_ew.variant_string(format_ew.raw_label);
        if(!text)return;
        format_ew.label(view,text);
        format_shows_raw=1;
        if(changed && before!=pointer_at(view,ADV_TEXT_FORMAT_STRING))*changed=1;
    } else if(format_shows_raw) {
        format_ew.update(format_button);
        format_shows_raw=0;
        if(changed)*changed=1;
    }
}
static void raw_format_release(void *self,void *sender) {
    if(self!=format_button || !self)return;
    const char *button=self;
    void *option=photo_format_option();
    if(!is_normal_photo() || pointer_at(self,VIEW_PARENT)!=format_panel
       || pointer_at(self,FORMAT_CHOICE)!=option || !supported_format(option) || int_at(self,FORMAT_BEHAVIOR)) {
        disarm_raw_format();
        paint_raw_format(0,NULL);
        format_ew.release(self,sender);
        return;
    }
    if(sender!=button+FORMAT_TOUCH || !touch_tap(sender)
       || !(int_at(self,VIEW_FLAGS)&FLAG_VISIBLE) || !(int_at(format_panel,VIEW_FLAGS)&FLAG_VISIBLE)
       || int_at(self,FORMAT_BLOCKED) || button[FORMAT_DISABLED]
       || atomic_load(&ml_status.shoot_busy) || atomic_load(&ml_status.shoot_running)) {
        format_ew.pressed(self,0);
        return;
    }
    int dir=raw_directory();
    if(dir<0) {
        disarm_raw_format();
        paint_raw_format(0,NULL);
        format_ew.release(self,sender);
        return;
    }
    int guard=raw_control_lock(dir,".ui-transition");
    int native_release=0;
    if(guard>=0) {
        int state=raw_file_state(dir,"selected"), format=format_ew.get_int(option);
        if(raw_gate_fd>=0 && !same_raw_file(dir,"selected",raw_gate_fd))forget_raw_owner();
        if(state==1) {
            /* Revoke first, even when this screen didn't create the gate. */
            if(!unlinkat(dir,"selected",0)) {
                forget_raw_owner();
                paint_raw_format(0,NULL);
                native_release=(format==FORMAT_JPEG_RAW);
            }
        } else if(state==0 && !format_shows_raw) {
            if(format==FORMAT_JPEG_RAW && raw_peer_ready(dir) && raw_compactor_online(dir)
               && format_ew.variant_string(format_ew.raw_label) && arm_raw_format(dir))paint_raw_format(1,NULL);
            else native_release=1;
        } else if(state==0)paint_raw_format(0,NULL); /* A tap on a stale RAW label cannot re-arm. */
        if(native_release)format_ew.release(self,sender);
        close(guard);
    }
    close(dir);
    if(!native_release)format_ew.pressed(self,0);
}
static void unhook_format_button(void) {
    if(!format_button)return;
    void *slot_address=(char *)format_button+FORMAT_TOUCH+TOUCH_RELEASE_SLOT;
    AcSlot slot;
    memcpy(&slot,slot_address,sizeof(slot));
    if(slot.object==format_button && slot.method==raw_format_release) {
        slot.method=format_ew.release;
        memcpy(slot_address,&slot,sizeof(slot));
    }
    paint_raw_format(0,NULL);
    ew.unlock(format_button);
    format_button=format_panel=NULL;
}
static void inspect_raw_format(void *p,int visible,int32_t *changed) {
    if(!format_ew.ready)return;
    int dir=-1, shared=0, selected=0;
    if(visible || raw_gate_fd>=0 || (!front_display && raw_rear_lease<0)) {
        dir=raw_directory();
        if(dir>=0) {
            shared=raw_peer_ready(dir);
            if(raw_gate_fd>=0 && !same_raw_file(dir,"selected",raw_gate_fd))forget_raw_owner();
            if(shared && (visible || raw_gate_fd>=0))selected=raw_file_state(dir,"selected")==1;
            close(dir);
        }
    }
    if(!visible && !format_button && raw_gate_fd<0)return;
    int photo=visible || is_normal_photo();
    void *option=photo?photo_format_option():NULL,*candidate=NULL;
    int supported=supported_format(option);
    int raw_native=supported && format_ew.get_int(option)==FORMAT_JPEG_RAW;
    if(raw_gate_fd>=0 && (!shared || !raw_native)) {
        disarm_raw_format();
        selected=0;
    }
    if(visible && supported && (!front_display || shared)) {
        int fits=int_at(p,PARAM_NATIVE_COUNT);
        for(int i=0;i<fits && i<16;i++) {
            void *b=pointer_at(p,PARAM_NATIVE_BTNS+i*sizeof(void *));
            if(!b || !ew.cast(b,ew.dtbtn_class) || pointer_at(b,VIEW_PARENT)!=p
               || pointer_at(b,FORMAT_CHOICE)!=option || int_at(b,FORMAT_BEHAVIOR))continue;
            candidate=b;
            break;
        }
    }
    if(candidate!=format_button || (candidate && p!=format_panel))unhook_format_button();
    if(candidate && !format_button) {
        void *slot_address=(char *)candidate+FORMAT_TOUCH+TOUCH_RELEASE_SLOT;
        AcSlot slot;
        memcpy(&slot,slot_address,sizeof(slot));
        if(slot.object==candidate && slot.method==format_ew.release) {
            ew.lock(candidate);
            format_button=candidate;format_panel=p;
            slot.method=raw_format_release;
            memcpy(slot_address,&slot,sizeof(slot));
        }
    }
    paint_raw_format(selected && raw_native,changed);
}

static void inspect_param(int32_t *changed) {
    void *p=find(ew.pannel_class);
    if(!front_display)update_dlog_color_card(p,changed);
    int photo=p && (int_at(p,VIEW_FLAGS)&FLAG_VISIBLE) && is_normal_photo();
    inspect_raw_format(p,photo,changed);
    atomic_store(&ml_status.photo_mode,photo);
    if(p!=param_pannel)drop_param_cards(0);
    ParamGrid grid=photo && atomic_load(&ml_status.param_config_ready)?read_param_grid(p):(ParamGrid){0};
    if(!grid.count)drop_param_cards(p && (int_at(p,VIEW_FLAGS)&FLAG_VISIBLE));
    else {
        if(!front_display)sync_param_interval();
        int relayout=0;
        ParamStyle style;
        int have_style=read_param_style(grid.sample,&style);
        if(!param_pannel && have_style) {
            if(create_param_card(&param_toggle_card,"间隔拍摄",grid,&style)
               && create_param_card(&param_interval_card,"间隔时间",grid,&style)) {
                param_style=style;
                param_show_state(param_display_state());
                param_iv_show();
                ew.lock(p);
                param_pannel=p;
                void *outline=param_part(p,PARAM_OUTLINE);
                ew.detach_observer((AcSlot){p,ew.param_native_outline_changed},outline);
                ew.attach_observer((AcSlot){p,param_outline_changed},outline,0);
            } else {
                drop_param_card(&param_toggle_card);
                drop_param_card(&param_interval_card);
            }
        }
        if(param_pannel) {
            ParamCard *cards[]={&param_toggle_card,&param_interval_card};
            if(have_style) {
                int restyle=memcmp(&style,&param_style,sizeof(style))!=0;
                for(size_t i=0;i<sizeof(cards)/sizeof(*cards);i++) {
                    AcRect r=bounds_of(cards[i]->view);
                    int resize=r.x2-r.x1!=grid.w || r.y2-r.y1!=grid.h;
                    if(resize || restyle)size_param_card(cards[i],grid,&style);
                    relayout|=resize;
                }
                if(restyle) {
                    param_style=style;
                    if(changed)*changed=1;
                }
            }
            if(!param_cards_in_order(p)) {insert_param_cards(p);relayout=1;}
            if(!param_cards_in_order(p))drop_param_cards(1);
            else if(relayout) {
                param_outline_changed(p,param_part(p,PARAM_OUTLINE));
                if(changed)*changed=1;
            }
            if(param_iv_shown!=param_interval_seconds()) {
                param_iv_show();
                if(changed)*changed=1;
            }
        }
    }
    if(atomic_exchange(&ml_status.param_visible,param_pannel!=NULL)!=(param_pannel!=NULL) && changed)
        *changed=1;
}

static void refresh_param_toggle(int32_t *changed) {
    if(!param_pannel || !param_toggle_card.value)return;
    int state=param_display_state();
    if(state!=param_shown) {
        param_show_state(state);
        if(changed)*changed=1;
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
    atomic_store(&ml_status.start_request,on?ML_STOP:ML_START_MANUAL);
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

/* Exact rear GUI build, checked by attach_extension. The right column of the
   native color picker is a SmartList whose stock enum does not contain D-Log. */
enum {
    VIDEO_COLOR_CARD_MODEL=0xc370, VIDEO_COLOR_CARD_CMD=3642, COLOR_DLOG_M_VALUE=5,
    COLOR_MODEL=0x6d8, COLOR_RIGHT_LIST=0xe38, COLOR_APPLY_SLOT=0x3d98,
    COLOR_PENDING_INDEX=0x4cd4, SMART_MODEL=0xa8, SMART_CORE_LIST=0xc0,
    SMART_ROW=0x1a8, SMART_LOAD_SLOT=0x1c8, SMART_LOADING_INDEX=0x1ec,
    SMART_ROW_HEIGHT=0x200, SMART_ROW_COUNT=0x204,
    SMART_CHANGE_SLOT=0x660, SMART_REFRESH_SLOT=0x6f8, SMART_PADDING=0x720,
    SMART_SELECTED=0x724, SMART_RANGE=0x72c, ITEM_TITLE=0xa8
};
static struct {
    void *page_class,*smart_class,*row_class,*enum_class;
    uint8_t (*video)(void *),(*pro)(void *);
    int (*count)(void *),(*index)(void *),(*value)(void *,int);
    void (*range)(void *,int),(*scroll)(void *,int);
    void (*load)(void *,void *),(*apply)(void *,void *),(*option_changed)(void *,void *);
    int ready;
} color_ew;
static struct {
    void *page,*list,*model;
    int stock_count,last_active,pending;
    uint32_t since;
} dlog_list;
static void *dlog_color_button,*dlog_color_text;

static void prepare_dlog_list(void) {
#define COLOR_SYMBOL(field,name) do {void *symbol=dlsym(RTLD_DEFAULT,name); if(!symbol)return; memcpy(&color_ew.field,&symbol,sizeof(symbol));} while(0)
    COLOR_SYMBOL(page_class,"__vmt_ImageSettingColorModePage");
    COLOR_SYMBOL(smart_class,"__vmt_ImageSettingSmartList");
    COLOR_SYMBOL(row_class,"__vmt_ImageSettingSimpleItem");
    COLOR_SYMBOL(enum_class,"__vmt_DjiDataEnumOption");
    COLOR_SYMBOL(video,"ArchwayCamera_IsNormalVideo");
    COLOR_SYMBOL(pro,"ArchwayCamera_IsProMode");
    COLOR_SYMBOL(count,"DjiDataBaseItem__GetOptionNum");
    COLOR_SYMBOL(index,"DjiDataBaseItem__GetCurOptionIdx");
    COLOR_SYMBOL(value,"DjiDataBaseItem__GetOptionInt");
    COLOR_SYMBOL(range,"ImageSettingSmartList_OnSetRangeLimit");
    COLOR_SYMBOL(scroll,"CoreVerticalList_OnSetScrollOffset");
    COLOR_SYMBOL(load,"ImageSettingSmartList_OnLoadItem");
    COLOR_SYMBOL(apply,"ImageSettingColorModePage_OnDelayTimer");
    COLOR_SYMBOL(option_changed,"ImageSettingSmartList_onOptionChange");
#undef COLOR_SYMBOL
    color_ew.ready=1;
}

static void set_color_slot(void *object,size_t offset,void *self,void (*method)(void *,void *)) {
    AcSlot slot={self,method};
    memcpy((char *)object+offset,&slot,sizeof(slot));
}

static int color_slot_is(void *object,size_t offset,void *self,void (*method)(void *,void *)) {
    AcSlot slot;
    memcpy(&slot,(char *)object+offset,sizeof(slot));
    return slot.object==self && slot.method==method;
}

/* Use the native row's load callback to apply its layout, font and scrolling
   properties. A valid stock index supplies the template for the appended row. */
static void dlog_load_row(void *self,void *sender) {
    int loading=int_at(self,SMART_LOADING_INDEX);
    int last=loading-int_at(self,SMART_PADDING)/2;
    if(self!=dlog_list.list || last!=dlog_list.stock_count) {
        color_ew.load(self,sender);
        return;
    }
    int template_index=loading-1;
    memcpy((char *)self+SMART_LOADING_INDEX,&template_index,sizeof(template_index));
    color_ew.load(self,sender);
    memcpy((char *)self+SMART_LOADING_INDEX,&loading,sizeof(loading));
    void *row=pointer_at(self,SMART_ROW);
    if(row && ew.cast(row,color_ew.row_class))
        ew.shadow_string((char *)row+ITEM_TITLE,string("D-Log"));
}

static int stock_color_code(int value) {
    switch(value) {
        case 1:return 0;   /* Normal 8-bit */
        case 6:return 63;  /* Normal 10-bit */
        case 3:return 60;  /* HLG */
        case 5:return 61;  /* D-Log M */
        default:return -1;
    }
}

static int stock_color_index(void) {
    int index=color_ew.index(dlog_list.model);
    return index>=0 && index<dlog_list.stock_count?index:-1;
}

static int dlog_is_selected(int index) {
    return index>=0 && color_ew.value(dlog_list.model,index)==COLOR_DLOG_M_VALUE
        && atomic_load(&ml_status.dlog_active);
}

static void *find_dlog_color_card(void *panel) {
    if(!panel || !(int_at(panel,VIEW_FLAGS)&FLAG_VISIBLE) || !format_ew.ready || !color_ew.ready
       || !atomic_load(&ml_status.dlog_active) || !color_ew.video(NULL) || !color_ew.pro(NULL))return NULL;
    void *metadata=format_ew.auto_object(format_ew.metadata_auto,format_ew.metadata_class);
    if(!metadata)return NULL;
    void *model=(char *)metadata+VIDEO_COLOR_CARD_MODEL;
    if(!ew.cast(model,color_ew.enum_class) || int_at(model,FORMAT_CMD)!=VIDEO_COLOR_CARD_CMD)return NULL;
    int index=color_ew.index(model);
    if(index<0 || index>=color_ew.count(model) || color_ew.value(model,index)!=COLOR_DLOG_M_VALUE)return NULL;
    int count=int_at(panel,PARAM_NATIVE_COUNT);
    for(int i=0;i<count && i<16;i++) {
        void *button=pointer_at(panel,PARAM_NATIVE_BTNS+i*sizeof(void *));
        if(button && ew.cast(button,ew.dtbtn_class) && pointer_at(button,VIEW_PARENT)==panel
           && pointer_at(button,FORMAT_CHOICE)==model)return button;
    }
    return NULL;
}

static void update_dlog_color_card(void *panel,int32_t *changed) {
    void *button=find_dlog_color_card(panel);
    if(button!=dlog_color_button) {
        if(dlog_color_button) {
            void *view=(char *)dlog_color_button+FORMAT_VALUE_LABEL;
            if(dlog_color_text && pointer_at(view,ADV_TEXT_FORMAT_STRING)==dlog_color_text) {
                format_ew.update(dlog_color_button);
                if(changed)*changed=1;
            }
            ew.unlock(dlog_color_button);
        }
        dlog_color_button=button;
        dlog_color_text=NULL;
        if(button)ew.lock(button);
    }
    if(button) {
        void *view=(char *)button+FORMAT_VALUE_LABEL;
        void *before=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        /* Stock refreshes can repopulate this field with D-Log M. Preserve the
           stock 10-bit icon and leave the choice model and touch slot intact. */
        if(!dlog_color_text || before!=dlog_color_text) {
            format_ew.label(view,string("D-Log{img0}"));
            dlog_color_text=pointer_at(view,ADV_TEXT_FORMAT_STRING);
            if(changed && before!=dlog_color_text)*changed=1;
        }
    }
}

/* The native picker applies a stopped wheel selection through this timer. */
static void dlog_apply_row(void *self,void *sender) {
    int index=int_at(self,COLOR_PENDING_INDEX);
    if(self!=dlog_list.page || index<0 || index>dlog_list.stock_count)return;
    if(index==dlog_list.stock_count) {
        if(!atomic_load(&ml_status.dlog_ready))return;
        dlog_list.pending=1;
    } else if(atomic_load(&ml_status.dlog_active) || dlog_list.pending) {
        int color=stock_color_code(color_ew.value(dlog_list.model,index));
        if(color<0)return;
        dlog_list.pending=color+2;
    } else {
        color_ew.apply(self,sender);
        return;
    }
    dlog_list.since=ew.ticks();
    atomic_store(&ml_status.dlog_request,dlog_list.pending);
}

static void dlog_scroll_to(int index) {
    if(index<0)return;
    memcpy((char *)dlog_list.list+SMART_SELECTED,&index,sizeof(index));
    color_ew.scroll((char *)dlog_list.list+SMART_CORE_LIST,
                    -index*int_at(dlog_list.list,SMART_ROW_HEIGHT));
}

static void dlog_stock_option_changed(void *self,void *sender) {
    color_ew.option_changed(self,sender);
    /* The stock notification reports the D-Log M carrier and can arrive after the
       daemon has finished selecting D-Log. Keep the extended row centered. */
    if(self==dlog_list.list && dlog_list.pending<=1 && dlog_is_selected(stock_color_index()))
        dlog_scroll_to(dlog_list.stock_count);
}

static void detach_dlog_list(void) {
    void *page=dlog_list.page,*list=dlog_list.list;
    if(!page)return;
    if(color_slot_is(list,SMART_LOAD_SLOT,list,dlog_load_row))
        set_color_slot(list,SMART_LOAD_SLOT,list,color_ew.load);
    if(color_slot_is(list,SMART_CHANGE_SLOT,list,dlog_stock_option_changed))
        set_color_slot(list,SMART_CHANGE_SLOT,list,color_ew.option_changed);
    if(color_slot_is(list,SMART_REFRESH_SLOT,list,dlog_stock_option_changed))
        set_color_slot(list,SMART_REFRESH_SLOT,list,color_ew.option_changed);
    if(color_slot_is(page,COLOR_APPLY_SLOT,page,dlog_apply_row)) {
        /* A timer already queued for the appended row may still fire. */
        int index=int_at(page,COLOR_PENDING_INDEX);
        if(index>=dlog_list.stock_count) {
            index=stock_color_index();
            if(index<0)index=0;
            memcpy((char *)page+COLOR_PENDING_INDEX,&index,sizeof(index));
        }
        set_color_slot(page,COLOR_APPLY_SLOT,page,color_ew.apply);
    }
    if(pointer_at(list,SMART_MODEL)==dlog_list.model
       && int_at(list,SMART_RANGE)==dlog_list.stock_count) {
        color_ew.range(list,-1);
        dlog_scroll_to(stock_color_index());
    }
    ew.unlock(page);
    memset(&dlog_list,0,sizeof(dlog_list));
}

static int mount_dlog_list(void *page) {
    void *list=(char *)page+COLOR_RIGHT_LIST;
    void *model=pointer_at(page,COLOR_MODEL);
    if(!ew.cast(list,color_ew.smart_class) || pointer_at(list,VIEW_PARENT)!=page
       || !model || !ew.cast(model,color_ew.enum_class) || pointer_at(list,SMART_MODEL)!=model
       || !color_slot_is(list,SMART_LOAD_SLOT,list,color_ew.load)
       || !color_slot_is(list,SMART_CHANGE_SLOT,list,color_ew.option_changed)
       || !color_slot_is(list,SMART_REFRESH_SLOT,list,color_ew.option_changed)
       || !color_slot_is(page,COLOR_APPLY_SLOT,page,color_ew.apply)
       || int_at(list,SMART_RANGE)!=-1)return 0;
    int count=color_ew.count(model);
    int padding=int_at(list,SMART_PADDING);
    if(count<1 || count>5 || (padding!=3 && padding!=5)
       || int_at(list,SMART_ROW_COUNT)!=count+padding-1)return 0;
    for(int i=0;i<count;i++)if(stock_color_code(color_ew.value(model,i))<0)return 0;
    ew.lock(page);
    dlog_list.page=page;dlog_list.list=list;dlog_list.model=model;
    dlog_list.stock_count=count;dlog_list.last_active=-1;
    set_color_slot(list,SMART_LOAD_SLOT,list,dlog_load_row);
    set_color_slot(list,SMART_CHANGE_SLOT,list,dlog_stock_option_changed);
    set_color_slot(list,SMART_REFRESH_SLOT,list,dlog_stock_option_changed);
    set_color_slot(page,COLOR_APPLY_SLOT,page,dlog_apply_row);
    color_ew.range(list,count);
    return 1;
}

static void update_dlog_option(void *root,int32_t *changed) {
    void *page=root && color_ew.ready && atomic_load(&ml_status.dlog_ready)
        && color_ew.video(NULL) && color_ew.pro(NULL)?find(color_ew.page_class):NULL;
    if(page) {
        AcRect r=bounds_of(page);
        int width=r.x2-r.x1,height=r.y2-r.y1;
        if(!(int_at(page,VIEW_FLAGS)&FLAG_VISIBLE) ||
           !((width==712 && height==400) || (width==400 && height==712)))page=NULL;
    }
    if(page!=dlog_list.page || (page && pointer_at(page,COLOR_MODEL)!=dlog_list.model)) {
        detach_dlog_list();
        if(page)mount_dlog_list(page);
        if(changed)*changed=1;
    }
    if(!dlog_list.page)return;
    int index=stock_color_index();
    int active=dlog_is_selected(index);
    if(dlog_list.pending) {
        int settled=dlog_list.pending==1?active:
            !atomic_load(&ml_status.dlog_active) && index>=0 &&
            stock_color_code(color_ew.value(dlog_list.model,index))==dlog_list.pending-2;
        if(!settled && ew.ticks()-dlog_list.since<8000)return;
        dlog_list.pending=0;
        dlog_list.last_active=-1;
    }
    if(active!=dlog_list.last_active) {
        dlog_list.last_active=active;
        dlog_scroll_to(active?dlog_list.stock_count:index);
        if(changed)*changed=1;
    }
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
    void *application=outer && ew.cast(outer,ew.wrapper_class)?pointer_at(outer,0x4b0):outer;
    void *root=application?ew.cast(application,ew.app_class):NULL;
    if(front_display) {
        if(root!=root_object) {
            disarm_raw_format();
            unhook_format_button();
            update_capture_badge(NULL,changed);
            drop_param_cards(0);
            root_object=root;
            last_scan=0;
            atomic_store(&ml_status.param_visible,0);
            atomic_store(&ml_status.photo_mode,0);
        }
        atomic_store(&ml_status.root_ready,root!=NULL);
        if(!root)return;
        uint32_t now=ew.ticks();
        if(!last_scan || now-last_scan>=50) {
            AcRect r=bounds_of(root);
            atomic_store(&ml_status.root_width,r.x2-r.x1);
            atomic_store(&ml_status.root_height,r.y2-r.y1);
            inspect_param(changed);
            void *liveview=NULL;
            if(atomic_load(&ml_status.param_config_ready) && !atomic_load(&ml_status.photo_mode))
                liveview=find(ew.liveview_class);
            update_capture_badge(liveview,changed);
            last_scan=now;
        }
        refresh_param_toggle(changed);
        return; /* 前屏不挂快门、不使用后屏调试手势。 */
    }
    if(!root) {disarm_raw_format();unhook_format_button();update_dlog_option(NULL,changed);update_dlog_color_card(NULL,changed);return;}
    if(root_object && root!=root_object) {disarm_raw_format();unhook_format_button();update_dlog_color_card(NULL,changed);hide_panel();}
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
        inspect_menu(page,control);inspect_param(changed);last_scan=now;
        update_capture_badge(liveview,changed);
        update_dlog_option(root,changed);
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
        } else if(command==ML_RESUME_AFTER_DEPLOY) {
            atomic_store(&ml_status.command_result,resume_after_deploy());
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
    refresh_param_toggle(changed);
    if(dump_pending)dump_tree();
}
