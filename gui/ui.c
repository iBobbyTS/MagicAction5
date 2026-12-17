/* Shared native UI bindings, tree lifecycle and diagnostic controls. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include "../daemon/video/frame_rate/integer_fps_rates.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

EwApi ew;
EwParameterApi parameter_ew;
int front_display;
static struct {
    int profile;
    const char *predicate;
    uint8_t (*active)(void *);
} video_profiles[] = {
    {ML_FPS_NIGHT, "ArchwayCamera_IsLowLightVideo", NULL},
    {ML_FPS_TRACK, "ArchwayCamera_IsSmartTracking", NULL},
    {ML_FPS_SLOW, "ArchwayCamera_IsSlowMotion", NULL},
    {ML_FPS_HYPERLAPSE, "ArchwayCamera_IsHyperlapse", NULL},
    {ML_FPS_TIMELAPSE, "ArchwayCamera_IsTimelapse", NULL},
};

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

static void *root_object;
static int dump_pending;
static uint32_t last_scan;
static struct {int active;uint32_t start,duration;AcPoint from,to;} gesture;
static size_t debug_used;
char ml_tap_target[96];

void *pointer_at(void *object,size_t offset) {
    void *value;memcpy(&value,(char *)object+offset,sizeof(value));return value;
}
int32_t int_at(void *object,size_t offset) {
    int32_t value;memcpy(&value,(char *)object+offset,sizeof(value));return value;
}
AcRect bounds_of(void *object) {
    AcRect value;memcpy(&value,(char *)object+VIEW_BOUNDS,sizeof(value));return value;
}
void *string(const char *text) {return ew.new_string(text,(int32_t)strlen(text));}
/* 原厂普通拍照谓词读取 GUI 已订阅的 CapMode；在已校验的固件上不使用 self。
   符号不可用时不显示依赖普通拍照模式的界面。 */
int is_normal_photo(void) {
    return ew.is_normal_photo && ew.is_normal_photo(NULL);
}
int is_normal_video(void) {
    return ew.is_normal_video && ew.is_normal_video(NULL);
}
int fps_video_profile(void) {
    for(size_t i=0;i<sizeof(video_profiles)/sizeof(*video_profiles);++i)
        if(video_profiles[i].active && video_profiles[i].active(NULL))
            return video_profiles[i].profile;
    return is_normal_video()?1:-1;
}
int touch_tap(const unsigned char *touch) {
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
        "touch target: %p %s; panel: %p; %s\n",hit,class_name(hit),interval_debug_panel(),ml_tap_target);
    int budget=2048;dump_group(root_object,0,&budget);
    atomic_store(&ml_ui_debug_ready,1);
    dump_pending=0;
}

static void prepare_parameter_options(void) {
#define OPTION_SYMBOL(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return; memcpy(&parameter_ew.field,&p,sizeof(p));} while(0)
    OPTION_SYMBOL(metadata_auto,"MetaDatagMetadata");
    OPTION_SYMBOL(metadata_class,"__vmt_MetaDataMetadataClass");
    OPTION_SYMBOL(auto_object,"EwGetAutoObject");
    OPTION_SYMBOL(update,"ImageSettingDynamicTextBtn_UpdateViewState");
    OPTION_SYMBOL(label,"MenuAdvancedText_OnSetFormatString");
#undef OPTION_SYMBOL
    parameter_ew.ready=1;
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
    RESOLVE(image_setting_page_class,"__vmt_ImageSettingImageSettingPage");
    RESOLVE(image_setting_back,"ImageSettingImageSettingPage_onPressBack");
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
    symbol=dlsym(RTLD_DEFAULT,"ArchwayCamera_IsNormalVideo");
    memcpy(&ew.is_normal_video,&symbol,sizeof(symbol));
    for(size_t i=0;i<sizeof(video_profiles)/sizeof(*video_profiles);++i) {
        symbol=dlsym(RTLD_DEFAULT,video_profiles[i].predicate);
        memcpy(&video_profiles[i].active,&symbol,sizeof(symbol));
    }
    if(front_display) {
        ew.front_page_class=dlsym(RTLD_DEFAULT,"__vmt_LiveviewLiveviewPage");
        ew.front_param_icon_class=dlsym(RTLD_DEFAULT,"__vmt_LiveviewImageSettingIcon");
    }
    prepare_parameter_options();
    prepare_thermal_gauge();
    prepare_interval_settings();
    if(!front_display)prepare_encoding_menu();
    prepare_video_color_list();
    prepare_photo_format();
    prepare_param_style();
    return 0;
}

void *find_group(void *group,void *type,int depth,int *budget) {
    if(depth>24 || --*budget<0)return NULL;
    if(ew.cast(group,type))return group;
    void *child=NULL;
    while((child=ew.next_view(group,child,0)) && *budget>0) {
        if(child==interval_debug_panel())continue;
        if(ew.cast(child,ew.group_class)) {
            void *found=find_group(child,type,depth+1,budget);
            if(found)return found;
        } else --*budget;
    }
    return NULL;
}
void *find(void *type) {int budget=4096;return find_group(root_object,type,0,&budget);}

static void inspect_param(int32_t *changed) {
    void *p=find(ew.pannel_class);
    update_video_color_card(p,changed);
    int visible=p && (int_at(p,VIEW_FLAGS)&FLAG_VISIBLE);
    int profile=fps_video_profile();
    static int prior_profile=-1;
    if(profile!=prior_profile && atomic_load(&ml_status.fps_ready)) {
        prior_profile=profile;
        if(profile>=0) {
            atomic_store(&ml_status.fps_profile_request,profile);
            ml_wake_command_worker();
        }
    }
    int photo=visible && is_normal_photo(),video=visible && profile>=0;
    inspect_photo_format(p,photo,changed);
    atomic_store(&ml_status.photo_mode,photo);
    inspect_interval_cards(p,photo,video,changed);
}

static void find_three(void *group,void *ta,void *tb,void *tc,void **oa,void **ob,void **oc,int depth,int *budget,int *panel_alive) {
    if(depth>24 || --*budget<0)return;
    if(!*oa && ew.cast(group,ta))*oa=group;
    if(!*ob && ew.cast(group,tb))*ob=group;
    if(!*oc && ew.cast(group,tc))*oc=group;
    if(group==interval_debug_panel())*panel_alive=1;
    if(*oa && *ob && *oc && *panel_alive)return;
    void *child=NULL;
    while((child=ew.next_view(group,child,0)) && *budget>0) {
        if(child==interval_debug_panel())*panel_alive=1;
        if(ew.cast(child,ew.group_class)) {
            find_three(child,ta,tb,tc,oa,ob,oc,depth+1,budget,panel_alive);
            if(*oa && *ob && *oc && *panel_alive)return;
        } else --*budget;
    }
}

static void inspect_menu(void *page,void *control) {
    inspect_encoding_menu(page);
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
            update_video_color_option(NULL,changed);
            update_video_color_card(NULL,changed);
            update_capture_badge(NULL,changed);
            update_thermal_gauge(NULL,changed);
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
            update_video_color_option(root,changed);
            void *liveview=NULL;
            if(atomic_load(&ml_status.param_config_ready) && !atomic_load(&ml_status.photo_mode))
                liveview=find(ew.liveview_class);
            update_capture_badge(liveview,changed);
            update_thermal_gauge(liveview,changed);
            last_scan=now;
        }
        refresh_param_toggle(changed);
        return; /* 前屏不挂快门、不使用后屏调试手势。 */
    }
    if(!root || (root_object && root!=root_object)) {
        inspect_encoding_menu(NULL);
        update_thermal_gauge(NULL,changed);
    }
    if(!root) {disarm_raw_format();unhook_format_button();update_video_color_option(NULL,changed);update_video_color_card(NULL,changed);return;}
    if(root_object && root!=root_object) {disarm_raw_format();unhook_format_button();update_video_color_card(NULL,changed);hide_panel();}
    root_object=root;
    uint32_t now=ew.ticks();
    if(!last_scan || now-last_scan>=50) {
        void *page=NULL,*control=NULL,*liveview=NULL;int budget=4096,alive=0;
        find_three(root_object,ew.settings_class,ew.control_class,ew.liveview_class,&page,&control,&liveview,0,&budget,&alive);
        interval_debug_scan(alive);
        AcRect r=bounds_of(liveview?liveview:root_object);
        atomic_store(&ml_status.root_width,r.x2-r.x1);
        atomic_store(&ml_status.root_height,r.y2-r.y1);
        inspect_menu(page,control);inspect_param(changed);last_scan=now;
        update_capture_badge(liveview,changed);
        update_thermal_gauge(liveview,changed);
        update_video_color_option(root,changed);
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
        if(command==3) {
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
            void *page=pannel?pointer_at(pannel,VIEW_PARENT):NULL;
            if(page && (int_at(pannel,VIEW_FLAGS)&FLAG_VISIBLE)
               && ew.cast(page,ew.image_setting_page_class)) {
                /* Close the native page so it returns to liveview. Hiding
                 * only its child panel leaves the page covering liveview. */
                ew.image_setting_back(page,pannel);
                atomic_store(&ml_status.command_result,1);
            } else atomic_store(&ml_status.command_result,-7);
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
    interval_debug_tick(command,&dump_pending,changed);
    refresh_param_toggle(changed);
    if(dump_pending)dump_tree();
}
