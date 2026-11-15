/* magiclapse 面板：间隔阶梯（−/+）、启停开关、状态行、返回。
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
    void *pannel_class,*dtbtn_class,*aod_class,*adv_text_class;
    void (*group_visible)(void *,int32_t);
    void (*pannel_show)(void *);
    void (*pannel_hide)(void *);
    int32_t (*touch_hit)(void *,int32_t,int32_t,AcPoint);
    int32_t (*touch_move)(void *,int32_t,AcPoint);
    void (*touch_point[4])(void *,AcPoint);
} ew;

static void *settings,*panel,*root_object;
static void *interval_text,*status_text,*switch_track,*switch_knob;
static AcRect switch_knob_off,switch_knob_on;
static AcSlot original_load;
static int open_pending,close_pending,dump_pending;
static int shown_running=-1,shown_frames=-1,shown_idx=-1;
static uint32_t last_scan;
static struct {int active;uint32_t start,duration;AcPoint from,to;} gesture;
static size_t debug_used;
char ml_tap_target[96];

/* 原生快门接管：enabled 配置时快门启停间隔拍摄，否则透传原生行为 —— */
static void *shutter_page;         /* hook 所在的 CameraCtrlPage（兼作 slot.object 校验） */
static size_t shutter_slot_off;    /* snapshot slot 在页面对象内的偏移 */
static AcSlot original_snapshot;

/* —— 主页面倒计时角标：拍摄运行时叠加在取景层（WebView 主界面之上） —— */
static AcRect bounds_of(void *object);
static void *make_text(void *parent,AcRect rect,const char *text,uint32_t color);
static void *find(void *type);
static void *countdown,*countdown_text,*countdown_layer;
static int countdown_shown=-999;   /* 当前显示的剩余秒（去重刷新） */

static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return ts.tv_sec*1000000L+ts.tv_nsec/1000;
}
static void drop_countdown(void) {
    if(countdown){
        /* 正常停止：从挂载层移除；层已重建（父指针悬空）则只解锁交给 GC */
        void *lv=find(ew.liveview_class);
        if(lv && lv==countdown_layer)ew.remove(lv,countdown);
        ew.unlock(countdown);countdown=NULL;
    }
    countdown_text=NULL;countdown_shown=-999;
}
static void make_countdown(void *parent) {
    AcRect r=bounds_of(parent);
    int width=r.x2-r.x1,height=r.y2-r.y1;
    countdown=ew.new_object(ew.group_class,NULL);
    ew.lock(countdown);
    ew.bounds(countdown,(AcRect){0,0,width,height});
    void *bg=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(bg,(AcRect){width-168,68,width-8,124});
    ew.rectangle_color(bg,0x80101010);   /* 半透明黑底 */
    ew.add(countdown,bg,0);
    countdown_text=make_text(countdown,(AcRect){width-160,76,width-16,116},
                             "…",0xff43d17a);
    ew.add(parent,countdown,0);
    countdown_layer=parent;
    countdown_shown=-999;
}

static void snapshot_hook(void *self,void *sender) {
    if(self==shutter_page && atomic_load(&ml_status.enable_cfg)
       && !atomic_load(&ml_status.shoot_busy)) {
        /* 接管：未拍→启动；拍着→停止（复用 worker 的 start_request 通道） */
        int running=atomic_load(&ml_status.shoot_running);
        atomic_store(&ml_status.start_request,running?2:1);
        atomic_store(&ml_status.shoot_busy,1);
        return;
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

/* —— 参数面板（ImageSettingPannel）试验选项：纯 UI，无实际效果 ——
   面板常驻 MenuLayer（HideThisPage 仅 SetVisible 0），按钮挂进去自动跟随显隐；
   refreshBtns 只 Remove 其内部数组(+0x1f0)记录的按钮，不动外部子节点；
   照片/延时模式 3 个真按钮（2×2 网格），右下空位 (532,228,692,336) 插入仿制条目；
   视频模式 6 个满格时隐藏。 */
static void *param_pannel,*param_btn,*param_value_text;
static int param_shown=-1;   /* 参数按钮当前显示态（-1 未知；2=拍摄中 1=配置开 0=关） */

/* 显示优先级：拍摄中 > 配置开 > 关 */
static int param_display_state(void) {
    if(atomic_load(&ml_status.shoot_running))return 2;
    return atomic_load(&ml_status.enable_cfg)?1:0;
}
static void param_show_state(int state) {
    if(!param_value_text)return;
    switch(state) {
        case 2: ew.text_string(param_value_text,string("拍摄中"));
                ew.text_color(param_value_text,0xff43d17a);break;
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
    if(self!=param_btn)return;
    atomic_fetch_add(&ml_status.param_clicks,1);
    /* 配置语义：点击切换 enabled（不直接启停）；拍摄由原生快门操作 */
    int en=atomic_load(&ml_status.enable_cfg);
    atomic_store(&ml_status.enable_request,en?0:1);
    if(param_value_text && !atomic_load(&ml_status.shoot_running)) {
        ew.text_string(param_value_text,string(en?"关":"开"));
        ew.text_color(param_value_text,en?0xff9a9a9a:0xff43d17a);
        param_shown=param_display_state();
    }
}
/* 槽位随页面布局：横屏(712×400) 右下格；竖屏(400×712) 第 4 行。
   真按钮网格：横屏 2 列(x=356/532,y=104/228/…)、竖屏单列(x=108,y=104/236/368/…) */
static AcRect param_slot_rect(void *pannel) {
    AcRect p=bounds_of(pannel);
    if(p.x2-p.x1 > p.y2-p.y1)return (AcRect){532,228,692,336};
    return (AcRect){108,500,380,616};
}
/* 仿制条目：视觉按钮挂 Pannel 内（跟随面板显隐/生命周期）。
   点击无实际效果——页面触摸 retarget 只认自己管理的按钮，外部点击天然蒸发，
   恰好满足「无实际效果」的要求。真 DynamicTextBtn 方案已试：插入触发页面
   重排导致面板自动关闭（refreshLayout 不容外部同类子视图），不可用。
   注意：EW 子视图坐标相对父视图原点——背景/文字必须用相对坐标。 */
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
    atomic_store(&ml_status.param_visible,0);
}
static int view_in_group(void *group,void *view) {
    void *c=NULL;
    while((c=ew.next_view(group,c,0)))if(c==view)return 1;
    return 0;
}
static void inspect_param(void) {
    void *pannel=find(ew.pannel_class);
    if(!pannel) {param_pannel=NULL;drop_param_button();return;}
    if(pannel!=param_pannel) {param_pannel=pannel;drop_param_button();}
    /* EW autoobject 池可能复用同地址：地址相同也要验证按钮仍在本 Pannel
       子链上（面板关闭=整页从树移除，按钮成孤儿后新页可能落在原地址） */
    if(param_btn && !view_in_group(pannel,param_btn))drop_param_button();
    /* Pannel flags bit0 = 可见；显隐跟随（挂 Pannel 内部本可继承显隐，
       但整页移除时按钮随页消失，此处统一管理显示条件） */
    int pvisible=(int_at(pannel,0x40)&1)!=0;
    int n=count_class_children(pannel,ew.dtbtn_class);
    /* 仅普通拍照档（daemon 报 topmode==5）：照片/延时面板条目相同（曝光/白平衡/格式），
       结构无法区分，档位由 daemon 经 status.json 下发；视频 6 满格亦隐藏防重叠 */
    int want=pvisible && n>0 && n<=4 && atomic_load(&ml_status.photo_mode);
    if(want && !param_btn) {
        make_param_button(pannel);
    }
    if(param_btn) {
        /* refreshLayout/CoreOutline/页面旋转：校正回当前布局的槽位 */
        AcRect slot=param_slot_rect(pannel);
        AcRect r=bounds_of(param_btn);
        if(r.x1!=slot.x1||r.y1!=slot.y1||r.x2!=slot.x2||r.y2!=slot.y2)
            ew.bounds(param_btn,slot);
        ew.group_visible(param_btn,want);
        atomic_store(&ml_status.param_visible,want);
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

static void open_slot(void *self,void *sender) {
    (void)sender;
    if(self==settings) {open_pending=1;atomic_fetch_add(&ml_status.entries,1);}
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
    char buf[32];
    interval_label(buf,sizeof(buf),ml_intervals[atomic_load(&ml_status.interval_idx)]);
    snprintf(buf+strlen(buf),sizeof(buf)-strlen(buf),"  ›");
    ew.text_string(interval_text,string(buf));
}

/* —— 间隔选择页：仿原生 ImageSetting::WBPage 布局（标题/平铺列表/底部取消确定） —— */
static void *picker;
static void *picker_row_hit[8],*picker_row_bg[8],*picker_row_text[8];
static void *picker_accent_top,*picker_accent_bottom;
static int picker_sel,picker_shown_sel=-1;
static int open_picker_pending,picker_close_pending,picker_commit;

static void picker_refresh(void) {
    if(!picker)return;
    for(int i=0;i<ml_interval_count;i++) {
        ew.text_color(picker_row_text[i],i==picker_sel?0xff43d17a:0xffb8b8b8);
        ew.rectangle_color(picker_row_bg[i],i==picker_sel?0xff23402e:0xff1d1d20);
    }
    /* 选中行上下细线（仿 WBPage 中央 Line 指示） */
    AcRect r=bounds_of(picker_row_hit[picker_sel]);
    if(picker_accent_top) {
        ew.bounds(picker_accent_top,(AcRect){r.x1,r.y1-3,r.x2,r.y1-1});
        ew.bounds(picker_accent_bottom,(AcRect){r.x1,r.y2+1,r.x2,r.y2+3});
    }
    picker_shown_sel=picker_sel;
}
static void hide_picker(void) {
    if(!picker)return;
    void *parent=pointer_at(picker,VIEW_PARENT);
    if(parent)ew.remove(parent,picker);
    ew.unlock(picker);
    picker=NULL;picker_accent_top=NULL;picker_accent_bottom=NULL;
    for(int i=0;i<ml_interval_count;i++)picker_row_hit[i]=picker_row_bg[i]=picker_row_text[i]=NULL;
    picker_shown_sel=-1;
    atomic_store(&ml_status.picker_visible,0);
}
static void picker_row_slot(void *self,void *sender) {
    (void)sender;
    for(int i=0;i<ml_interval_count;i++)
        if(self==picker_row_hit[i]) {
            atomic_fetch_add(&ml_status.clicks,1);
            if(picker_sel!=i){picker_sel=i;picker_refresh();}
            return;
        }
}
static void picker_cancel_slot(void *self,void *sender) {
    (void)sender;
    if(self!=picker)return;
    picker_close_pending=1;picker_commit=0;
    atomic_fetch_add(&ml_status.clicks,1);
}
static void picker_ok_slot(void *self,void *sender) {
    (void)sender;
    if(self!=picker)return;
    picker_close_pending=1;picker_commit=1;
    atomic_fetch_add(&ml_status.clicks,1);
}
static void interval_open_slot(void *self,void *sender) {
    (void)sender;
    if(self!=panel)return;
    atomic_fetch_add(&ml_status.clicks,1);
    if(!picker)open_picker_pending=1;
}
static void make_picker(void) {
    if(!panel)return;   /* 入口在间隔拍摄面板内，面板不在则不开 */
    void *parent=pointer_at(panel,VIEW_PARENT);
    if(!parent){open_picker_pending=0;return;}
    AcRect p=bounds_of(parent);
    int width=p.x2-p.x1,height=p.y2-p.y1;
    picker=ew.new_object(ew.group_class,NULL);
    ew.lock(picker);
    ew.bounds(picker,(AcRect){0,0,width,height});
    void *background=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(background,(AcRect){0,0,width,height});
    ew.rectangle_color(background,0xff101012);
    ew.add(picker,background,0);
    void *blocker=ew.new_object(ew.touch_class,NULL);
    AcPoint corners[]={{0,0},{width,0},{width,height},{0,height}};
    for(int i=0;i<4;i++)ew.touch_point[i](blocker,corners[i]);
    ew.add(picker,blocker,0);
    /* 顶部标题（仿 MiniStatusWin 区） */
    make_text(picker,(AcRect){16,6,width/2,38},"间隔拍摄",0xffffffff);
    make_text(picker,(AcRect){16,40,width/2,66},"选择间隔时间",0xff9a9a9a);
    /* 中部平铺列表（仿 SmartList 区）：行高随区域自适应，7 值全显 */
    int list_x1=16,list_x2=width-16,list_y1=72,list_y2=height-104;
    int list_w=list_x2-list_x1,n=ml_interval_count;
    int row_h=(list_y2-list_y1-8)/n;
    if(row_h>48)row_h=48;
    int list_h=row_h*n+8;
    int list_y=list_y1+((list_y2-list_y1)-list_h)/2;
    picker_accent_top=ew.new_object(ew.rectangle_class,NULL);
    ew.rectangle_color(picker_accent_top,0xff43d17a);
    ew.add(picker,picker_accent_top,0);
    picker_accent_bottom=ew.new_object(ew.rectangle_class,NULL);
    ew.rectangle_color(picker_accent_bottom,0xff43d17a);
    ew.add(picker,picker_accent_bottom,0);
    for(int i=0;i<n;i++) {
        AcRect row={list_x1+8,list_y+4+i*row_h,list_x1+8+list_w-16,list_y+4+(i+1)*row_h-4};
        void *item=ew.new_object(ew.item_class,NULL);
        configure_item(item,"",item,picker_row_slot);
        ew.item_options(item,0);
        ew.item_count(item,1);ew.item_number(item,0);
        ew.bounds(item,row);
        ew.add(picker,item,0);
        picker_row_hit[i]=item;
        void *bg=ew.new_object(ew.rectangle_class,NULL);
        ew.bounds(bg,row);
        ew.add(picker,bg,0);
        picker_row_bg[i]=bg;
        char label[24];
        interval_label(label,sizeof(label),ml_intervals[i]);
        picker_row_text[i]=make_text(picker,row,label,0xffb8b8b8);
    }
    /* 底部：取消 | 确定（仿 WBPage 332×80 双钮几何） */
    int btn_h=80,btn_y=height-btn_h-16;
    int half=(width-48)/2;
    void *cancel=ew.new_object(ew.item_class,NULL);
    configure_item(cancel,"取消",picker,picker_cancel_slot);
    ew.item_options(cancel,0);ew.item_count(cancel,1);ew.item_number(cancel,0);
    ew.bounds(cancel,(AcRect){16,btn_y,16+half,btn_y+btn_h});
    ew.add(picker,cancel,0);
    void *cb=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(cb,(AcRect){16,btn_y,16+half,btn_y+btn_h});
    ew.rectangle_color(cb,0xff2a2a2e);
    ew.add(picker,cb,0);
    make_text(picker,(AcRect){16,btn_y,16+half,btn_y+btn_h},"取消",0xffffffff);
    void *ok=ew.new_object(ew.item_class,NULL);
    configure_item(ok,"确定",picker,picker_ok_slot);
    ew.item_options(ok,0);ew.item_count(ok,1);ew.item_number(ok,0);
    ew.bounds(ok,(AcRect){32+half,btn_y,32+half+half,btn_y+btn_h});
    ew.add(picker,ok,0);
    void *ob=ew.new_object(ew.rectangle_class,NULL);
    ew.bounds(ob,(AcRect){32+half,btn_y,32+half+half,btn_y+btn_h});
    ew.rectangle_color(ob,0xff43d17a);
    ew.add(picker,ob,0);
    make_text(picker,(AcRect){32+half,btn_y,32+half+half,btn_y+btn_h},"确定",0xff101012);
    picker_sel=atomic_load(&ml_status.interval_idx);
    if(picker_sel<0||picker_sel>=n)picker_sel=0;
    picker_refresh();
    ew.add(parent,picker,0);   /* panel 之后添加 → 盖在面板上 */
    atomic_store(&ml_status.picker_visible,1);
    open_picker_pending=0;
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

static void menu_load(void *self,void *sender) {
    if(self!=settings)return;
    int count=int_at(self,SETTINGS_NATIVE_COUNT),index=int_at(self,SETTINGS_INDEX);
    if(index!=count) {
        if(original_load.method)original_load.method(original_load.object,sender);
        return;
    }
    void *item=ew.cast(pointer_at(self,SETTINGS_ITEM),ew.item_class);
    if(!item)return;
    configure_item(item,"间隔拍摄",self,open_slot);
    ew.item_count(item,1);
    ew.item_number(item,0);
    ew.embedded(item,1);
    AcSlot refresh={(char *)self+SETTINGS_LIST,ew.list_refresh};
    memcpy((char *)item+ITEM_REFRESH_SLOT,&refresh,sizeof(refresh));
    AcRect r=bounds_of(item),page=bounds_of(self);
    r.x2=r.x1+page.x2-page.x1-32;
    ew.bounds(item,r);
    atomic_fetch_add(&ml_status.menu_loads,1);
}

static void hide_panel(void) {
    hide_picker();
    picker_close_pending=0;picker_commit=0;open_picker_pending=0;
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
    if(!parent)parent=settings;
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
    make_hit((AcRect){16,150,388,230},interval_open_slot);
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

static void detach_menu(void) {
    if(!settings)return;
    /* 面板挂在 liveview 层，独立于设置页生命周期：设置页关闭不再隐藏面板 */
    AcSlot current;memcpy(&current,(char *)settings+SETTINGS_LOAD_SLOT,sizeof(current));
    if(current.object==settings && current.method==menu_load) {
        memcpy((char *)settings+SETTINGS_LOAD_SLOT,&original_load,sizeof(original_load));
        int count=int_at(settings,SETTINGS_NATIVE_COUNT);
        if(count==29 || count==32)ew.list_count((char *)settings+SETTINGS_LIST,count);
    }
    ew.unlock(settings);settings=NULL;original_load=(AcSlot){0};
    atomic_store(&ml_status.menu_attached,0);
}

static void inspect_menu(void *page,void *control) {
    atomic_store(&ml_status.control_found,control!=NULL);
    hook_shutter(control);   /* 快门接管：主控制页出现即 hook（配置开关在 daemon） */
    if(page!=settings)detach_menu();
    if(!page)return;
    int count=int_at(page,SETTINGS_NATIVE_COUNT);
    if(count!=29 && count!=32)return;
    if(!settings) {
        AcSlot slot;memcpy(&slot,(char *)page+SETTINGS_LOAD_SLOT,sizeof(slot));
        if(slot.object!=page || slot.method!=ew.native_load) {atomic_store(&ml_status.error,6);return;}
        ew.lock(page);settings=page;original_load=slot;
        slot=(AcSlot){page,menu_load};
        memcpy((char *)page+SETTINGS_LOAD_SLOT,&slot,sizeof(slot));
    }
    void *list=(char *)page+SETTINGS_LIST;
    if(int_at(list,LIST_COUNT)!=count+1)ew.list_count(list,count+1);
    atomic_store(&ml_status.native_items,count);
    atomic_store(&ml_status.menu_attached,1);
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
    if(root_object && root!=root_object) {detach_menu();hide_panel();}
    root_object=root;
    uint32_t now=ew.ticks();
    if(!last_scan || now-last_scan>=50) {
        void *page=NULL,*control=NULL,*liveview=NULL;int budget=4096,alive=0;
        find_three(root_object,ew.settings_class,ew.control_class,ew.liveview_class,&page,&control,&liveview,0,&budget,&alive);
        /* 面板被转场摘除（父层重建）→ 解锁旧对象后静默重建，不做 remove（父指针可能悬空） */
        if(panel && !alive) {
            hide_picker();
            ew.unlock(panel);
            panel=NULL;interval_text=NULL;status_text=NULL;switch_track=NULL;switch_knob=NULL;
            shown_running=-1;shown_frames=-1;shown_idx=-1;
            atomic_store(&ml_status.panel_visible,0);
            show_panel();
        }
        AcRect r=bounds_of(settings?settings:(liveview?liveview:root_object));
        atomic_store(&ml_status.root_width,r.x2-r.x1);
        atomic_store(&ml_status.root_height,r.y2-r.y1);
        inspect_menu(page,control);inspect_param();last_scan=now;
        /* 倒计时角标生命周期：拍摄中创建/跟随 liveview 层重建，停止即撤 */
        if(atomic_load(&ml_status.shoot_running)) {
            if(countdown && liveview && countdown_layer!=liveview)drop_countdown();
            if(!countdown && liveview)make_countdown(liveview);
        } else if(countdown)drop_countdown();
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
        else if(command==6 && settings) {
            void *list=(char *)settings+SETTINGS_LIST;
            void *item=ew.list_item(list,int_at(settings,SETTINGS_NATIVE_COUNT));
            if(item) {
                AcRect row=bounds_of(item),viewport=bounds_of(list);
                int32_t offset=int_at(list,0x6c0);
                ew.list_scroll(list,offset+(viewport.y2-viewport.y1)-16-row.y2);
            } else atomic_store(&ml_status.command_result,-6);
        }
        if(changed)*changed=1;
    }
    if(close_pending) {hide_panel();close_pending=0;if(changed)*changed=1;}
    if(open_pending) {show_panel();open_pending=0;dump_pending=1;if(changed)*changed=1;}
    /* 间隔选择页：面板内打开/关闭（确定才提交间隔） */
    if(open_picker_pending) {
        if(panel && !picker)make_picker();
        else open_picker_pending=0;
        if(changed)*changed=1;
    }
    if(picker_close_pending) {
        if(picker && picker_commit) {
            atomic_store(&ml_status.interval_idx,picker_sel);
            atomic_store(&ml_status.interval_request,ml_intervals[picker_sel]);
            refresh_interval_text();
        }
        hide_picker();
        picker_close_pending=0;picker_commit=0;
        if(changed)*changed=1;
    }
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
    /* 倒计时角标文本：本地时钟对 daemon next_at 每帧倒数 */
    if(countdown_text) {
        long next=atomic_load(&ml_status.shoot_next_us);
        int remain=next?(int)((next-now_us()+999999)/1000000):0;
        if(remain<0)remain=0;
        if(remain!=countdown_shown) {
            char buf[32];
            if(remain>1)snprintf(buf,sizeof(buf),"下一张 %ds",remain);
            else snprintf(buf,sizeof(buf),"拍摄中…");
            ew.text_string(countdown_text,string(buf));
            countdown_shown=remain;
            if(changed)*changed=1;
        }
    }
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
