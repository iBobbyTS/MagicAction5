/* Interval cards, shutter binding, preview countdown and the diagnostic panel. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void *panel,*interval_text,*status_text,*switch_track,*switch_knob;
static AcRect switch_knob_off,switch_knob_on;
static int close_pending;
static int shown_running=-1,shown_frames=-1;

/* 原生快门接管：拍摄中始终可停；空闲时由 enabled 决定是否启动间隔拍摄。 */
static void *shutter_page;         /* hook 所在的 CameraCtrlPage（兼作 slot.object 校验） */

/* —— 主页面间隔拍摄角标：空闲显示间隔，拍摄中显示倒计时 —— */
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
void update_capture_badge(void *liveview,int32_t *changed) {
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
void hook_shutter(void *page) {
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
static ParamCard param_toggle_card,param_interval_card,param_bracket_card,param_live_card,param_fps_card,param_hdr_card;
static const struct {ParamCard *card;const char *title;} param_options[]={
    {&param_toggle_card,"间隔拍摄"},{&param_interval_card,"间隔时间"},
    {&param_bracket_card,"计算摄影"},{&param_live_card,"Live Photo"},
    {&param_fps_card,"帧率模式"},{&param_hdr_card,"HDR"},
};
enum {PARAM_FPS_OPTION=1U<<4,PARAM_HDR_OPTION=1U<<5};
static ParamCard *param_cards[sizeof(param_options)/sizeof(*param_options)];
static size_t param_mounted_count;
static unsigned param_mounted_options;
static int param_shown=-1, param_iv_shown=-1;
static int param_bracket_shown=-1, param_live_shown=-1;
static int param_fps_shown=-1, param_hdr_shown=-1;
static int param_iv_acked=1;       /* daemon 未确认本地调档时避免显示回跳 */
static void cycle_interval(void);
static void refresh_interval_text(void);

static void *param_part(void *pannel,size_t offset) {return (char *)pannel+offset;}

void prepare_param_style(void) {
#define STYLE_SYMBOL(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return; memcpy(&param_ew.field,&p,sizeof(p));} while(0)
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
    param_ew.ready=1;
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
    if(atomic_load(&ml_status.shoot_busy) || atomic_load(&ml_status.shoot_running)
       || atomic_load(&ml_status.bracket_running))return;
    atomic_fetch_add(&ml_status.param_clicks,1);
    /* 只改配置；显示等待 daemon 确认。 */
    ml_request_enable(!atomic_load(&ml_status.enable_cfg));
}
static unsigned desired_options(int photo,int video) {
    if(!photo)
        return video && atomic_load(&ml_status.fps_ready)?PARAM_FPS_OPTION:0;
    return 3U
        | (atomic_load(&ml_status.bracket_hooked)?4U:0U)
        | (atomic_load(&ml_status.live_ready)?8U:0U)
        | (atomic_load(&ml_status.native_heif_ready)?PARAM_HDR_OPTION:0U);
}
static int hdr_available(void) {
    return atomic_load(&ml_status.native_heif)>0 && !atomic_load(&ml_status.burst_blocked);
}
static ParamCard *param_touch_card(void *self,void *sender) {
    if(!self || !sender)return NULL;
    for(size_t i=0;i<param_mounted_count;i++)
        if(self==param_cards[i]->view && sender==param_cards[i]->touch)return param_cards[i];
    return NULL;
}
static void param_leave(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if(card)param_ew.round_color(card->background,*param_ew.idle);
}
static void param_enter(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if((card==&param_live_card || card==&param_bracket_card)
       && atomic_load(&ml_status.burst_blocked))return;
    if(card==&param_hdr_card && (!hdr_available() || atomic_load(&ml_status.native_heif_busy)))return;
    if(card && param_pannel && pointer_at(self,VIEW_PARENT)==param_pannel && touch_tap(sender))
        param_ew.round_color(card->background,*param_ew.pressed);
}
static void param_release(void *self,void *sender) {
    ParamCard *card=param_touch_card(self,sender);
    if(!card)return;
    param_ew.round_color(card->background,*param_ew.idle);
    if(!param_pannel || !atomic_load(&ml_status.param_visible)
       || !(int_at(param_pannel,VIEW_FLAGS)&FLAG_VISIBLE)
       || pointer_at(self,VIEW_PARENT)!=param_pannel || !touch_tap(sender))return;
    if(front_display && !atomic_load(&ml_status.param_config_ready))return;
    if(card==&param_fps_card) {
        if(fps_video_profile()>=0 && atomic_load(&ml_status.fps_ready)) {
            atomic_fetch_add(&ml_status.param_clicks,1);
            ml_request_fps_mode(!atomic_load(&ml_status.integer_fps));
        }
        return;
    }
    if(!is_normal_photo())return;
    if(card==&param_toggle_card)param_toggle();
    else if(card==&param_bracket_card) {
        if(atomic_load(&ml_status.burst_blocked) || atomic_load(&ml_status.shoot_running)
           || atomic_load(&ml_status.shoot_busy)
           || atomic_load(&ml_status.bracket_running))return;
        atomic_fetch_add(&ml_status.param_clicks,1);
        ml_request_bracket_enable(!atomic_load(&ml_status.bracket_enabled));
    } else if(card==&param_live_card) {
        if(atomic_load(&ml_status.burst_blocked) || atomic_load(&ml_status.shoot_running)
           || atomic_load(&ml_status.shoot_busy)
           || atomic_load(&ml_status.bracket_running))return;
        atomic_fetch_add(&ml_status.param_clicks,1);
        ml_request_live_enable(!atomic_load(&ml_status.live_enabled));
    } else if(card==&param_hdr_card) {
        if(!hdr_available() || atomic_load(&ml_status.native_heif_busy)
           || atomic_load(&ml_status.photo_format_target)>=0)return;
        atomic_fetch_add(&ml_status.param_clicks,1);
        ml_request_photo_hdr(!atomic_load(&ml_status.photo_hdr));
    } else if(front_display) {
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
static void show_param_availability(ParamCard *card,int unavailable) {
    param_ew.text_color(card->title,unavailable?0xff9a9a9a:param_style.title.color);
    param_ew.text_color(card->value,unavailable?0xff9a9a9a:param_style.value.color);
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
    if(n<1 || n>(fps_video_profile()>=0?8:4) || !ew.cast(outline,ew.outline_class) || !ew.cast(tail,ew.param_tail_class)
       || pointer_at(outline,VIEW_PARENT)!=pannel || pointer_at(tail,VIEW_PARENT)!=pannel)
        return (ParamGrid){0};
    /* 对照原厂数组与 Outline 实际扫描的兄弟链；不接受另一组布局或瞬态重建。 */
    void *c=pointer_at(outline,VIEW_FRONT),*last=NULL;
    int i=0;
    for(int budget=32;c && c!=tail && budget;--budget,c=pointer_at(c,VIEW_FRONT)) {
        if(c==param_toggle_card.view || c==param_interval_card.view || c==param_bracket_card.view
           || c==param_live_card.view || c==param_fps_card.view || c==param_hdr_card.view)continue;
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
    void *anchor=param_part(pannel,PARAM_TAIL);
    for(size_t i=param_mounted_count;i>0;--i) {
        void *view=param_cards[i-1]->view;
        if(!view || pointer_at(anchor,VIEW_BEHIND)!=view || pointer_at(view,VIEW_PARENT)!=pannel)
            return 0;
        anchor=view;
    }
    return 1;
}
static void param_outline_changed(void *self,void *sender) {
    /* 仅在原厂的 Outline 观察者内临时扩展计数。该回调只做布局失效和
       UpdatePosition（算滚动下界），不遍历按钮数组；其余原厂逻辑看到原计数。 */
    int current=param_mounted_options==PARAM_FPS_OPTION?fps_video_profile()>=0:is_normal_photo();
    if(!self || self!=param_pannel || !param_cards_in_order(self) || !current
       || !(int_at(self,VIEW_FLAGS)&FLAG_VISIBLE)) {
        ew.param_native_outline_changed(self,sender);
        return;
    }
    ParamGrid grid=read_param_grid(self);
    if(!grid.count) {ew.param_native_outline_changed(self,sender);return;}
    int32_t visible_count=grid.count+(int32_t)param_mounted_count, native_count=grid.count;
    void *count=param_part(self,PARAM_NATIVE_COUNT);
    memcpy(count,&visible_count,sizeof(visible_count));
    ew.param_native_outline_changed(self,sender);
    memcpy(count,&native_count,sizeof(native_count));
}
void drop_param_cards(int restore_position) {
    if(!param_pannel)return;
    void *p=param_pannel,*outline=param_part(p,PARAM_OUTLINE);
    for(size_t i=0;i<param_mounted_count;i++)drop_param_card(param_cards[i]);
    ew.detach_observer((AcSlot){p,param_outline_changed},outline);
    ew.attach_observer((AcSlot){p,ew.param_native_outline_changed},outline,0);
    if(restore_position)ew.param_native_outline_changed(p,outline);
    param_pannel=NULL;
    param_mounted_count=0;
    param_mounted_options=0;
    param_shown=param_iv_shown=param_bracket_shown=param_live_shown=-1;
    param_fps_shown=param_hdr_shown=-1;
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
    /* refreshBtns 只摘原厂数组中的节点；重建后将卡片移回原厂末尾。 */
    for(size_t i=0;i<param_mounted_count;i++) {
        void *view=param_cards[i]->view;
        if(pointer_at(view,VIEW_PARENT)==pannel)ew.remove(pannel,view);
        ew.add_behind(pannel,view,tail);
        ew.embedded(view,1);
    }
}
void inspect_interval_cards(void *p,int photo,int video,int32_t *changed) {
    if(p!=param_pannel)drop_param_cards(0);
    unsigned wanted=desired_options(photo,video);
    if(param_pannel && wanted!=param_mounted_options)
        drop_param_cards(int_at(p,VIEW_FLAGS)&FLAG_VISIBLE);
    ParamGrid grid=wanted && atomic_load(&ml_status.param_config_ready)?read_param_grid(p):(ParamGrid){0};
    if(!grid.count)drop_param_cards(p && (int_at(p,VIEW_FLAGS)&FLAG_VISIBLE));
    else {
        if(photo && !front_display)sync_param_interval();
        int relayout=0;
        ParamStyle style;
        int have_style=read_param_style(grid.sample,&style);
        if(!param_pannel && have_style) {
            for(size_t i=0;i<sizeof(param_options)/sizeof(*param_options);i++) {
                if(!(wanted&(1U<<i)))continue;
                ParamCard *card=param_options[i].card;
                if(!create_param_card(card,param_options[i].title,grid,&style))break;
                param_cards[param_mounted_count++]=card;
                param_mounted_options|=1U<<i;
            }
            if(param_mounted_options==wanted) {
                param_style=style;
                param_show_state(param_display_state());
                param_iv_show();
                ew.lock(p);
                param_pannel=p;
                void *outline=param_part(p,PARAM_OUTLINE);
                ew.detach_observer((AcSlot){p,ew.param_native_outline_changed},outline);
                ew.attach_observer((AcSlot){p,param_outline_changed},outline,0);
            } else {
                for(size_t i=0;i<param_mounted_count;i++)drop_param_card(param_cards[i]);
                param_mounted_count=0;
                param_mounted_options=0;
            }
        }
        if(param_pannel) {
            if(have_style) {
                int restyle=memcmp(&style,&param_style,sizeof(style))!=0;
                for(size_t i=0;i<param_mounted_count;i++) {
                    ParamCard *card=param_cards[i];
                    AcRect r=bounds_of(card->view);
                    int resize=r.x2-r.x1!=grid.w || r.y2-r.y1!=grid.h;
                    if(resize || restyle) {
                        size_param_card(card,grid,&style);
                        if(card==&param_live_card)param_live_shown=-1;
                        if(card==&param_bracket_card)param_bracket_shown=-1;
                        if(card==&param_hdr_card)param_hdr_shown=-1;
                    }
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
            if(photo && param_iv_shown!=param_interval_seconds()) {
                param_iv_show();
                if(changed)*changed=1;
            }
        }
    }
    if(atomic_exchange(&ml_status.param_visible,param_pannel!=NULL)!=(param_pannel!=NULL) && changed)
        *changed=1;
}

void refresh_param_toggle(int32_t *changed) {
    if(!param_pannel)return;
    if(param_fps_card.value) {
        int mode=atomic_load(&ml_status.integer_fps);
        if(mode!=param_fps_shown) {
            param_ew.text_string(param_fps_card.value,string(mode?"整数帧率":"分数帧率"));
            param_fps_shown=mode;
            if(changed)*changed=1;
        }
    }
    if(!param_toggle_card.value)return;
    int state=param_display_state();
    if(state!=param_shown) {
        param_show_state(state);
        if(changed)*changed=1;
    }
    int burst_blocked=atomic_load(&ml_status.burst_blocked);
    if(param_bracket_card.value) {
        int frames=atomic_load(&ml_status.bracket_frames);
        int value=atomic_load(&ml_status.bracket_running)?10+frames:
            burst_blocked?3:!atomic_load(&ml_status.bracket_enabled)?0:
            atomic_load(&ml_status.bracket_result)<0?2:1;
        if(value!=param_bracket_shown) {
            char progress[24];
            static const char *labels[]={"关","4 张","已中止","不可用"};
            if(value>=10)snprintf(progress,sizeof(progress),"%d/4",frames);
            param_ew.text_string(param_bracket_card.value,string(value>=10?progress:labels[value]));
            show_param_availability(&param_bracket_card,value==3);
            param_bracket_shown=value;
            if(changed)*changed=1;
        }
    }
    if(param_live_card.value) {
        int value=burst_blocked?4:
            !atomic_load(&ml_status.live_enabled)?0:
            atomic_load(&ml_status.live_failed)?3:
            atomic_load(&ml_status.live_warm)?2:1;
        if(value!=param_live_shown) {
            static const char *labels[]={"关","准备中","开","失败","不可用"};
            param_ew.text_string(param_live_card.value,string(labels[value]));
            show_param_availability(&param_live_card,value==4);
            param_live_shown=value;
            if(changed)*changed=1;
        }
    }
    if(param_hdr_card.value) {
        int value=hdr_available()?!!atomic_load(&ml_status.photo_hdr):2;
        if(value!=param_hdr_shown) {
            static const char *labels[]={"关","开","不可用"};
            param_ew.text_string(param_hdr_card.value,string(labels[value]));
            show_param_availability(&param_hdr_card,value==2);
            param_hdr_shown=value;
            if(changed)*changed=1;
        }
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

void hide_panel(void) {
    if(!panel)return;
    void *parent=pointer_at(panel,VIEW_PARENT);
    if(parent)ew.remove(parent,panel);
    ew.unlock(panel);
    panel=NULL;interval_text=NULL;status_text=NULL;switch_track=NULL;switch_knob=NULL;
    shown_running=-1;shown_frames=-1;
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

void *interval_debug_panel(void) {return panel;}

void interval_debug_scan(int alive) {
    if(!panel || alive)return;
    /* The old parent can already be gone when the native tree is rebuilt. */
    ew.unlock(panel);
    panel=NULL;interval_text=NULL;status_text=NULL;switch_track=NULL;switch_knob=NULL;
    shown_running=-1;shown_frames=-1;
    atomic_store(&ml_status.panel_visible,0);
    show_panel();
}

void interval_debug_tick(int command,int *dump_pending,int32_t *changed) {
    if(close_pending || command==2) {hide_panel();close_pending=0;if(changed)*changed=1;}
    if(command==1) {show_panel();*dump_pending=1;if(changed)*changed=1;}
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
}
