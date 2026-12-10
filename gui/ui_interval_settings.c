/* The interval subpage uses stock Embedded Wizard controls with a local model. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

/* Verified against both supported GUI binaries in attach_extension. */
enum {
    MENU_SUBPAGE=0xb8,
    NATIVE_CARD_DISMISS_SLOT=0x190, NATIVE_CARD_RETURN_SLOT=0x1a0, PAGE_RETURN_SLOT=0xf8,
    INTERVAL_LEFT_MODEL=0x6d0, INTERVAL_LEFT_WHEEL=0x6f8,
    INTERVAL_RIGHT_WHEEL=0xe38, INTERVAL_LEFT_STATUS=0x1578, INTERVAL_RIGHT_STATUS=0x1a00,
    INTERVAL_CONFIRM=0x1e88, INTERVAL_SWITCH=0x24c0,
    INTERVAL_LEFT_STATUS_TINT=0x3158, INTERVAL_RIGHT_TINT_TOP=0x31f0, INTERVAL_RIGHT_TINT_BOTTOM=0x3288,
    INTERVAL_RIGHT_STATUS_TINT=0x3320,
    INTERVAL_SWITCH_LEFT_TEXT=0x1f0, INTERVAL_SWITCH_RIGHT_TEXT=0x530,
    INTERVAL_SWITCH_OBSERVER=0xa88,
    INTERVAL_SWITCH_SELECTED=0xb15, INTERVAL_WHEEL_SELECTED=0x724,
    INTERVAL_MODEL_VALUE=0x80,
    INTERVAL_VESSEL_CAPACITY=10
};

typedef struct {
    void *object;
    int32_t (*get)(void *);
    void (*set)(void *,int32_t);
} EwIntRef;

static struct {
    void *page_class,*wheel_class,*switch_class,*button_class,*status_class;
    void *model_class,*int_vessel_class,*text_vessel_class,*menu_auto,*menu_class;
    void (*show)(void *,void *),(*confirm)(void *,void *);
    void (*post_signal)(AcSlot,void *);
    void (*bind_left)(void *,void *),(*int_vessel)(void *,void *),(*text_vessel)(void *,void *);
    void (*model_outlet)(void *,EwIntRef);
    void (*int_length)(void *,int),(*text_length)(void *,int);
    void (*set_int)(void *,int,int),(*set_text)(void *,int,void *);
    int (*count)(void *),(*value)(void *,int);
    void (*set_index)(void *,int);
    void (*enabled)(void *,uint8_t),(*switch_layout)(void *);
    void (*text_opacity)(void *,int32_t);
    void (*switch_option)(void *,void *);
    void (*observer_outlet)(void *,EwIntRef);
    void (*switch_left)(void *,void *),(*switch_right)(void *,void *);
    void (*button_touch)(void *,AcSlot);
    void (*tint_visible)(void *,uint8_t);
    int ready;
} interval_ew;

void prepare_interval_settings(void) {
#define BIND(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return; memcpy(&interval_ew.field,&p,sizeof(p));} while(0)
    BIND(page_class,"__vmt_ImageSettingUniversalListPage");
    BIND(wheel_class,"__vmt_ImageSettingSmartList");
    BIND(switch_class,"__vmt_ImageSettingSimpleSwitchButton");
    BIND(button_class,"__vmt_ImageSettingNormalButton");
    BIND(status_class,"__vmt_ImageSettingMiniStatusWin");
    BIND(model_class,"__vmt_DjiDataEnumOption");
    BIND(int_vessel_class,"__vmt_DjiDataIntOptionList10");
    BIND(text_vessel_class,"__vmt_DjiDataStringOptionList10");
    BIND(menu_auto,"OsmoGuigMenuLayer");
    BIND(menu_class,"__vmt_OsmoGuiMenuLayer");
    BIND(show,"OsmoGuiMenuLayer_ShowMenu");
    BIND(confirm,"ImageSettingUniversalListPage_onTouchConfirm");
    BIND(post_signal,"EwPostSignal");
    BIND(bind_left,"ImageSettingUniversalListPage_OnSetLeftListOption");
    BIND(model_outlet,"DjiDataIntegerItem_OnSetOutletInt");
    BIND(int_vessel,"DjiDataIntItemOption_OnSetIntVessel");
    BIND(text_vessel,"DjiDataIntItemOption_OnSetStrVessel");
    BIND(int_length,"DjiDataIntOptionListBase_OnSetLen");
    BIND(text_length,"DjiDataStringOptionListBase_OnSetLen");
    BIND(set_int,"DjiDataIntOptionListBase__SetOptionInt");
    BIND(set_text,"DjiDataStringOptionListBase__SetOptionString");
    BIND(count,"DjiDataBaseItem__GetOptionNum");
    BIND(value,"DjiDataBaseItem__GetOptionInt");
    BIND(set_index,"DjiDataBaseItem__SetCurOptionIdx");
    BIND(enabled,"CoreGroup__OnSetEnabled");
    BIND(switch_layout,"ImageSettingSimpleSwitchButton_UpdateLayout");
    BIND(text_opacity,"ViewsText_OnSetOpacity");
    BIND(switch_option,"ImageSettingSimpleSwitchButton_OnSetOption");
    BIND(observer_outlet,"CorePropertyObserver_OnSetOutlet");
    BIND(switch_left,"ImageSettingSimpleSwitchButton_OnSetLeftCaption");
    BIND(switch_right,"ImageSettingSimpleSwitchButton_OnSetRightCaption");
    BIND(button_touch,"ImageSettingNormalButton_OnSetOnTouch");
    BIND(tint_visible,"ViewsGroup_OnSetVisible");
#undef BIND
    interval_ew.ready=1;
}

int interval_settings_ready(void) {
    return interval_ew.ready && parameter_ew.ready;
}

static int interval_settings_editable(void) {
    return atomic_load(&ml_status.param_config_ready) && is_normal_photo()
        && !atomic_load(&ml_status.shoot_running) && !atomic_load(&ml_status.shoot_busy)
        && !atomic_load(&ml_status.bracket_running) && !atomic_load(&ml_status.native_heif_busy);
}

/* Read the wheel's snapped row at confirmation even if its model timer is pending. */
static void interval_settings_confirm(void *self,void *sender) {
    unsigned char *page=self;
    if(!page)return;
    void *menu=parameter_ew.auto_object(interval_ew.menu_auto,interval_ew.menu_class);
    if(!menu || pointer_at(menu,MENU_SUBPAGE)!=page)return;
    void *model=pointer_at(page,INTERVAL_LEFT_MODEL);
    int selected=int_at(page+INTERVAL_LEFT_WHEEL,INTERVAL_WHEEL_SELECTED);
    if(!interval_settings_editable() || !model || selected<0 || selected>=interval_ew.count(model))
        return;
    int seconds=interval_ew.value(model,selected);
    if(seconds<1 || seconds>3600)return;
    int enable=!!page[INTERVAL_SWITCH+INTERVAL_SWITCH_SELECTED];
    if(enable!=atomic_load(&ml_status.enable_cfg) || seconds!=atomic_load(&ml_status.shoot_interval)) {
        int empty=0;
        if(!atomic_compare_exchange_strong(&ml_status.interval_settings_request,&empty,(seconds<<1)|enable))
            return;
        refresh_param_interval(NULL);
        ml_wake_command_worker();
    }
    interval_ew.confirm(page,sender);
}

static int32_t interval_draft_value(void *model) {
    return int_at(model,INTERVAL_MODEL_VALUE);
}

static void interval_draft_updated(void *model,int32_t value) {
    /* DjiDataIntegerItem_SetInt has already stored value before calling its outlet. */
    (void)model;
    (void)value;
}

/* Retain a nonstandard value set through the daemon so opening and confirming
   the page never silently replaces it with a preset. */
static void populate_interval_vessels(void *values,void *labels,void *model,int seconds) {
    int options[INTERVAL_VESSEL_CAPACITY],count=0,preset=0,selected=-1;
    while(preset<ml_interval_count || selected<0) {
        int next=preset<ml_interval_count?ml_intervals[preset]:3601;
        int value=selected<0 && seconds<next?seconds:ml_intervals[preset++];
        if(value==seconds)selected=count;
        options[count++]=value;
    }
    interval_ew.int_length(values,count);
    interval_ew.text_length(labels,count);
    for(int i=0;i<count;i++) {
        char label[24];
        snprintf(label,sizeof(label),"%d 秒",options[i]);
        interval_ew.set_int(values,i,options[i]);
        interval_ew.set_text(labels,i,string(label));
    }
    interval_ew.int_vessel(model,values);
    interval_ew.text_vessel(model,labels);
    interval_ew.model_outlet(model,(EwIntRef){model,interval_draft_value,interval_draft_updated});
    interval_ew.set_index(model,selected);
}

static int interval_parent_current(void *menu,void *parent) {
    if(!menu || !parent || !ew.cast(parent,ew.image_setting_page_class)
       || pointer_at(parent,VIEW_PARENT)!=menu || !(int_at(parent,VIEW_FLAGS)&FLAG_VISIBLE))
        return 0;
    /* A native return can restore the parameter page as a visible child,
       then clear the menu's active subpage while finishing the old page. */
    void *active=pointer_at(menu,MENU_SUBPAGE);
    return !active || active==parent;
}

static void initialize_interval_switch(unsigned char *toggle,int enabled) {
    /* The inherited stock model reapplies its selection when the button
       receives its first layout. The interval switch owns a local draft. */
    interval_ew.switch_option(toggle,NULL);
    interval_ew.observer_outlet(toggle+INTERVAL_SWITCH_OBSERVER,(EwIntRef){0});
    toggle[INTERVAL_SWITCH_SELECTED]=!!enabled;
    interval_ew.text_opacity(toggle+INTERVAL_SWITCH_LEFT_TEXT,enabled?153:255);
    interval_ew.text_opacity(toggle+INTERVAL_SWITCH_RIGHT_TEXT,enabled?255:153);
    interval_ew.switch_layout(toggle);
}

int open_interval_settings(void *panel) {
    if(!interval_settings_ready() || !interval_settings_editable()
       || atomic_load(&ml_status.interval_settings_request)
       || ml_interval_count>=INTERVAL_VESSEL_CAPACITY)return 0;
    int seconds=atomic_load(&ml_status.shoot_interval);
    if(seconds<1 || seconds>3600)return 0;
    void *menu=parameter_ew.auto_object(interval_ew.menu_auto,interval_ew.menu_class);
    void *parent=panel?pointer_at(panel,VIEW_PARENT):NULL;
    if(!interval_parent_current(menu,parent))return 0;
    void *native=pointer_at(panel,PARAM_NATIVE_BTNS);
    if(!native || !ew.cast(native,ew.dtbtn_class) || pointer_at(native,VIEW_PARENT)!=panel)
        return 0;
    AcSlot dismiss,return_slot;
    memcpy(&dismiss,(char *)native+NATIVE_CARD_DISMISS_SLOT,sizeof(dismiss));
    memcpy(&return_slot,(char *)native+NATIVE_CARD_RETURN_SLOT,sizeof(return_slot));
    if(dismiss.object!=panel || !dismiss.method)return 0;
    unsigned char *page=ew.new_object(interval_ew.page_class,NULL);
    if(!page)return 0;
    ew.lock(page);
    int opened=0;
    void *left=page+INTERVAL_LEFT_WHEEL,*right=page+INTERVAL_RIGHT_WHEEL;
    void *toggle=page+INTERVAL_SWITCH,*confirm=page+INTERVAL_CONFIRM;
    void *left_status=page+INTERVAL_LEFT_STATUS,*right_status=page+INTERVAL_RIGHT_STATUS;
    if(ew.cast(left,interval_ew.wheel_class) && ew.cast(right,interval_ew.wheel_class)
       && ew.cast(toggle,interval_ew.switch_class) && ew.cast(confirm,interval_ew.button_class)
       && ew.cast(left_status,interval_ew.status_class) && ew.cast(right_status,interval_ew.status_class)
       && pointer_at(confirm,VIEW_PARENT)==page) {
        void *model=ew.new_object(interval_ew.model_class,NULL);
        void *values=ew.new_object(interval_ew.int_vessel_class,NULL);
        void *labels=ew.new_object(interval_ew.text_vessel_class,NULL);
        if(model && values && labels) {
            populate_interval_vessels(values,labels,model,seconds);
            interval_ew.bind_left(page,model);
            ew.group_visible(left,1);
            interval_ew.enabled(left,1);
            ew.group_visible(right,0);
            ew.group_visible(left_status,0);
            ew.group_visible(right_status,0);
            interval_ew.tint_visible(page+INTERVAL_LEFT_STATUS_TINT,0);
            interval_ew.tint_visible(page+INTERVAL_RIGHT_TINT_TOP,0);
            interval_ew.tint_visible(page+INTERVAL_RIGHT_TINT_BOTTOM,0);
            interval_ew.tint_visible(page+INTERVAL_RIGHT_STATUS_TINT,0);
            /* The generated caption setters target the opposite rendered halves. */
            interval_ew.switch_left(toggle,string("开"));
            interval_ew.switch_right(toggle,string("关"));
            initialize_interval_switch(toggle,atomic_load(&ml_status.enable_cfg));
            ew.group_visible(toggle,1);
            interval_ew.enabled(toggle,1);
            interval_ew.button_touch(confirm,(AcSlot){page,interval_settings_confirm});
            /* Match the stock exposure card's handoff from the outer page. */
            memcpy(page+PAGE_RETURN_SLOT,&return_slot,sizeof(return_slot));
            interval_ew.post_signal(dismiss,native);
            interval_ew.show(menu,page);
            opened=pointer_at(menu,MENU_SUBPAGE)==page;
        }
    }
    ew.unlock(page);
    return opened;
}
