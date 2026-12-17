/* Native video color picker and its parameter card. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include "../daemon/video/color/video_color_state.h"
#include <dlfcn.h>
#include <string.h>

/* Front and rear GUI builds are checked by attach_extension. The right column
   of the native color picker is a SmartList with a stock color enum. */
enum {
    VIDEO_COLOR_CARD_MODEL=0xc370, VIDEO_COLOR_CARD_CMD=3642, COLOR_DLOG_M_VALUE=5,
    COLOR_MODEL=0x6d8, COLOR_RIGHT_LIST=0xe38, COLOR_CONFIRM_BUTTON=0x1e88,
    COLOR_LEFT_LIST=0x6f8, COLOR_LEFT_MODEL=0x6d0,
    COLOR_APPLY_TIMER=0x3d78, COLOR_APPLY_SLOT=0x3d98,
    COLOR_PENDING_INDEX=0x4cd4, SMART_MODEL=0xa8, SMART_CORE_LIST=0xc0,
    SMART_SELECT_SLOT=0xb0,
    SMART_ROW=0x1a8, SMART_LOAD_SLOT=0x1c8, SMART_LOADING_INDEX=0x1ec,
    SMART_ROW_HEIGHT=0x200, SMART_ROW_COUNT=0x204,
    SMART_OPTION_OBSERVER=0x640, SMART_CHANGE_SLOT=0x660, SMART_REFRESH_SLOT=0x6f8,
    SMART_PADDING=0x720, SMART_SELECTED=0x724, SMART_RANGE=0x72c, SMART_FORWARD_OPTION=0x73c,
    SMART_ROLLING=0x73e,
    ITEM_TITLE=0xa8, ITEM_CACHED_TITLE=0xae8, BUTTON_TOUCH_SLOT=0x110, BUTTON_RELEASE_SLOT=0x5a8,
    CORE_TIMER_HANDLE=0x30
};
static struct {
    void *page_class,*smart_class,*row_class,*enum_class,*button_class;
    uint8_t (*video)(void *),(*pro)(void *);
    int (*count)(void *),(*index)(void *),(*value)(void *,int);
    void (*range)(void *,int),(*scroll)(void *,int);
    void (*load)(void *,void *),(*apply)(void *,void *),(*option_changed)(void *,void *);
    void (*confirm)(void *,void *),(*reset_timer)(void *);
    void (*set_button_touch)(void *,AcSlot);
    void *(*share_string)(void *);
    int ready;
} color_ew;
static struct {
    void *page,*list,*model;
    int stock_count,custom_count,last_active,pending;
    uint32_t since;
} video_color_list;
static void *video_color_button,*video_color_text;
static int video_color_card_profile;
static struct {
    void *page,*list,*model;
    int stock_count,original_range,last_effective;
    AcSlot native_change;
} preview_choice;

void prepare_video_color_list(void) {
#define COLOR_SYMBOL(field,name) do {void *symbol=dlsym(RTLD_DEFAULT,name); if(!symbol)return; memcpy(&color_ew.field,&symbol,sizeof(symbol));} while(0)
    COLOR_SYMBOL(page_class,"__vmt_ImageSettingColorModePage");
    COLOR_SYMBOL(smart_class,"__vmt_ImageSettingSmartList");
    COLOR_SYMBOL(row_class,"__vmt_ImageSettingSimpleItem");
    COLOR_SYMBOL(enum_class,"__vmt_DjiDataEnumOption");
    COLOR_SYMBOL(button_class,"__vmt_ImageSettingNormalButton");
    COLOR_SYMBOL(video,"ArchwayCamera_IsNormalVideo");
    COLOR_SYMBOL(pro,"ArchwayCamera_IsProMode");
    COLOR_SYMBOL(count,"DjiDataBaseItem__GetOptionNum");
    COLOR_SYMBOL(index,"DjiDataBaseItem__GetCurOptionIdx");
    COLOR_SYMBOL(value,"DjiDataBaseItem__GetOptionInt");
    COLOR_SYMBOL(range,"ImageSettingSmartList_OnSetRangeLimit");
    COLOR_SYMBOL(scroll,"CoreVerticalList_OnSetScrollOffset");
    COLOR_SYMBOL(load,"ImageSettingSmartList_OnLoadItem");
    COLOR_SYMBOL(share_string,"EwShareString");
    COLOR_SYMBOL(apply,"ImageSettingColorModePage_OnDelayTimer");
    COLOR_SYMBOL(confirm,"ImageSettingUniversalListPage_onTouchConfirm");
    COLOR_SYMBOL(reset_timer,"EwResetTimer");
    COLOR_SYMBOL(set_button_touch,"ImageSettingNormalButton_OnSetOnTouch");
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
   properties. The final stock index supplies the template for both custom rows. */
static void video_color_load_row(void *self,void *sender) {
    int loading=int_at(self,SMART_LOADING_INDEX);
    int padding=int_at(self,SMART_PADDING)/2;
    int custom=loading-padding-video_color_list.stock_count;
    if(self!=video_color_list.list || custom<0 || custom>=video_color_list.custom_count) {
        color_ew.load(self,sender);
        return;
    }
    int template_index=video_color_list.stock_count+padding-1;
    memcpy((char *)self+SMART_LOADING_INDEX,&template_index,sizeof(template_index));
    color_ew.load(self,sender);
    memcpy((char *)self+SMART_LOADING_INDEX,&loading,sizeof(loading));
    void *row=pointer_at(self,SMART_ROW);
    if(row && ew.cast(row,color_ew.row_class)) {
        /* Stock OnLoadItem skips writes when the cached title matches. Update
           that cache too so recycled rows are relabeled when they turn stock. */
        void *title=string(custom==0?"D-Log":"C-Log2");
        void *cached=color_ew.share_string(title);
        memcpy((char *)row+ITEM_CACHED_TITLE,&cached,sizeof(cached));
        ew.shadow_string((char *)row+ITEM_TITLE,title);
    }
}

/* When the active carrier is C-Log2 with HDR available, the restoration
   list gains one synthetic last row.  The two native rows keep their stock
   application path; the last row maps to the separate HDR live preview. */
static void preview_choice_load_row(void *self,void *sender) {
    int loading=int_at(self,SMART_LOADING_INDEX);
    int padding=int_at(self,SMART_PADDING)/2;
    int row=loading-padding;
    if(self!=preview_choice.list || row<preview_choice.stock_count-1 || row>preview_choice.stock_count) {
        color_ew.load(self,sender);
        return;
    }
    int template_index=preview_choice.stock_count+padding-1;
    memcpy((char *)self+SMART_LOADING_INDEX,&template_index,sizeof(template_index));
    color_ew.load(self,sender);
    memcpy((char *)self+SMART_LOADING_INDEX,&loading,sizeof(loading));
    void *template=pointer_at(self,SMART_ROW);
    if(template && ew.cast(template,color_ew.row_class)) {
        void *title=string(row==preview_choice.stock_count?"HDR":"SDR");
        void *cached=color_ew.share_string(title);
        memcpy((char *)template+ITEM_CACHED_TITLE,&cached,sizeof(cached));
        ew.shadow_string((char *)template+ITEM_TITLE,title);
    }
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
    int index=color_ew.index(video_color_list.model);
    return index>=0 && index<video_color_list.stock_count?index:-1;
}

static int video_color_is_selected(int index) {
    if(index>=0 && color_ew.value(video_color_list.model,index)==COLOR_DLOG_M_VALUE)
        return atomic_load(&ml_status.video_color_active);
    return ML_COLOR_STOCK;
}

static void *video_color_carrier_model(void) {
    if(!parameter_ew.ready || !color_ew.ready)return NULL;
    void *metadata=parameter_ew.auto_object(parameter_ew.metadata_auto,parameter_ew.metadata_class);
    if(!metadata)return NULL;
    void *model=(char *)metadata+VIDEO_COLOR_CARD_MODEL;
    if(!ew.cast(model,color_ew.enum_class) || int_at(model,OPTION_COMMAND)!=VIDEO_COLOR_CARD_CMD)return NULL;
    int index=color_ew.index(model);
    if(index<0 || index>=color_ew.count(model) || color_ew.value(model,index)!=COLOR_DLOG_M_VALUE)return NULL;
    return model;
}

static void *find_video_color_card(void *panel,int profile) {
    if(!panel || !(int_at(panel,VIEW_FLAGS)&FLAG_VISIBLE) || !color_ew.ready
       || !profile || !color_ew.video(NULL) || !color_ew.pro(NULL))return NULL;
    void *model=video_color_carrier_model();
    if(!model)return NULL;
    int count=int_at(panel,PARAM_NATIVE_COUNT);
    for(int i=0;i<count && i<16;i++) {
        void *button=pointer_at(panel,PARAM_NATIVE_BTNS+i*sizeof(void *));
        if(button && ew.cast(button,ew.dtbtn_class) && pointer_at(button,VIEW_PARENT)==panel
           && pointer_at(button,DTBTN_CHOICE)==model)return button;
    }
    return NULL;
}

void update_video_color_card(void *panel,int32_t *changed) {
    int profile=atomic_load(&ml_status.video_color_active);
    void *button=find_video_color_card(panel,profile);
    if(button!=video_color_button) {
        if(video_color_button) {
            void *view=(char *)video_color_button+DTBTN_VALUE;
            if(video_color_text && pointer_at(view,ADV_TEXT_FORMAT_STRING)==video_color_text) {
                parameter_ew.update(video_color_button);
                if(changed)*changed=1;
            }
            ew.unlock(video_color_button);
        }
        video_color_button=button;
        video_color_text=NULL;
        video_color_card_profile=ML_COLOR_STOCK;
        if(button)ew.lock(button);
    }
    if(button) {
        void *view=(char *)button+DTBTN_VALUE;
        void *before=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        /* Stock refreshes can repopulate this field with D-Log M. Preserve the
           stock 10-bit icon and leave the choice model and touch slot intact. */
        if(profile!=video_color_card_profile || !video_color_text || before!=video_color_text) {
            parameter_ew.label(view,string(profile==ML_COLOR_CLOG2?"C-Log2{img0}":"D-Log{img0}"));
            video_color_text=pointer_at(view,ADV_TEXT_FORMAT_STRING);
            video_color_card_profile=profile;
            if(changed && before!=video_color_text)*changed=1;
        }
    }
}

/* Return zero when the native picker can apply the stock option itself. */
static int video_color_apply_index(int index,int confirming) {
    if(index<0 || index>=video_color_list.stock_count+video_color_list.custom_count)return 1;
    int request;
    if(index>=video_color_list.stock_count) {
        if(!atomic_load(&ml_status.video_color_ready))return 1;
        int profile=index-video_color_list.stock_count+ML_COLOR_DLOG;
        if(profile==ML_COLOR_CLOG2 && !atomic_load(&ml_status.clog2_ready))return 1;
        if(confirming && !video_color_list.pending && profile==atomic_load(&ml_status.video_color_active)
           && profile==video_color_is_selected(stock_color_index()))return 1;
        request=profile;
    } else if(atomic_load(&ml_status.video_color_active) || video_color_list.pending) {
        int color=stock_color_code(color_ew.value(video_color_list.model,index));
        if(color<0)return 1;
        request=-color-1;
    } else {
        return 0;
    }
    if(confirming && request==video_color_list.pending)return 1;
    video_color_list.pending=request;
    video_color_list.since=ew.ticks();
    ml_request_video_color(request);
    return 1;
}

static void video_color_apply_row(void *self,void *sender) {
    if(self==video_color_list.page && !video_color_apply_index(int_at(self,COLOR_PENDING_INDEX),0))
        color_ew.apply(self,sender);
}

static void video_color_confirm_row(void *self,void *sender) {
    /* Confirm can close the page before the 500 ms stock timer fires. Submit
       the row shown in the wheel before the native close tears down its timer. */
    if(self==video_color_list.page && video_color_apply_index(int_at(video_color_list.list,SMART_SELECTED),1)) {
        /* CoreTimer_restart schedules this handle directly. */
        void *timer=pointer_at(self,COLOR_APPLY_TIMER+CORE_TIMER_HANDLE);
        if(timer)color_ew.reset_timer(timer);
    }
    color_ew.confirm(self,sender);
}

static void video_color_scroll_to(int index) {
    if(index<0)return;
    memcpy((char *)video_color_list.list+SMART_SELECTED,&index,sizeof(index));
    color_ew.scroll((char *)video_color_list.list+SMART_CORE_LIST,
                    -index*int_at(video_color_list.list,SMART_ROW_HEIGHT));
}

static void preview_choice_scroll_to(int index) {
    if(!preview_choice.list || index<0)return;
    memcpy((char *)preview_choice.list+SMART_SELECTED,&index,sizeof(index));
    color_ew.scroll((char *)preview_choice.list+SMART_CORE_LIST,
                    -index*int_at(preview_choice.list,SMART_ROW_HEIGHT));
}

/* The stock left-list action writes SMART_SELECTED straight into its
   database model.  Index 2 is only our synthetic HDR row, so never pass it
   to the original action.  Rows 0/1 keep the stock switch and SDR behavior. */
static void preview_choice_changed(void *self,void *sender) {
    if(self!=preview_choice.page || sender!=preview_choice.list)return;
    int index=int_at(sender,SMART_SELECTED);
    if(index==preview_choice.stock_count) {
        if(!ml_log_preview_select_hdr(1))preview_choice_scroll_to(ml_log_preview_selection());
    } else if(index>=0 && index<preview_choice.stock_count) {
        (void)ml_log_preview_select_hdr(0);
        preview_choice.native_change.method(self,sender);
    }
}


static void preview_choice_detach(void) {
    if(!preview_choice.page)return;
    void *list=preview_choice.list;
    if(color_slot_is(list,SMART_LOAD_SLOT,list,preview_choice_load_row))
        set_color_slot(list,SMART_LOAD_SLOT,list,color_ew.load);
    AcSlot change;
    memcpy(&change,(char *)list+SMART_SELECT_SLOT,sizeof(change));
    if(change.object==preview_choice.native_change.object && change.method==preview_choice_changed)
        set_color_slot(list,SMART_SELECT_SLOT,preview_choice.native_change.object,preview_choice.native_change.method);
    if(color_ew.range)color_ew.range(list,preview_choice.original_range);
    int index=color_ew.index(preview_choice.model);
    if(index<0 || index>=preview_choice.stock_count)index=0;
    preview_choice_scroll_to(index);
    memset(&preview_choice,0,sizeof(preview_choice));
}

static int preview_choice_mount(void *page) {
    void *list=(char *)page+COLOR_LEFT_LIST;
    void *model=pointer_at(page,COLOR_LEFT_MODEL);
    if(!ew.cast(list,color_ew.smart_class) || pointer_at(list,VIEW_PARENT)!=page
       || !model || !ew.cast(model,color_ew.enum_class)
       || pointer_at(list,SMART_MODEL)!=model
       || !color_slot_is(list,SMART_LOAD_SLOT,list,color_ew.load))return 0;
    int count=color_ew.count(model), padding=int_at(list,SMART_PADDING);
    if(count!=2 || (padding!=3 && padding!=5)
       || int_at(list,SMART_ROW_COUNT)!=count+padding-1)return 0;
    AcSlot change;
    memcpy(&change,(char *)list+SMART_SELECT_SLOT,sizeof(change));
    if(change.object!=page || !change.method)return 0;
    preview_choice.page=page;preview_choice.list=list;preview_choice.model=model;
    preview_choice.stock_count=count;preview_choice.original_range=int_at(list,SMART_RANGE);
    preview_choice.native_change=change;
    preview_choice.last_effective=-1;
    set_color_slot(list,SMART_LOAD_SLOT,list,preview_choice_load_row);
    set_color_slot(list,SMART_SELECT_SLOT,change.object,preview_choice_changed);
    color_ew.range(list,count);
    return 1;
}

static void preview_choice_sync(void) {
    /* Native onOptionChange restores its two-state index after a gesture.
       Only the selection callback is input; a redraw must never clear HDR. */
    unsigned char *list=preview_choice.list;
    if(!list || list[SMART_ROLLING])return;
    int desired=ml_log_preview_selection();
    if(desired!=preview_choice.last_effective ||
       (desired==2 && int_at(list,SMART_SELECTED)!=desired)) {
        preview_choice_scroll_to(desired);
        preview_choice.last_effective=desired;
    }
}


static void video_color_stock_option_changed(void *self,void *sender) {
    if(self==video_color_list.list && video_color_is_selected(stock_color_index())) {
        unsigned char *list=self;
        /* D-Log M can notify while the native apply timer is still waiting.
           Keep the wheel at the user's new row and let the active profile
           update position it after the camera acknowledges the change. */
        if(!list[SMART_FORWARD_OPTION] || sender!=list+SMART_OPTION_OBSERVER)return;
    }
    color_ew.option_changed(self,sender);
}

static void detach_video_color_list(void) {
    void *page=video_color_list.page,*list=video_color_list.list;
    if(!page)return;
    void *button=(char *)page+COLOR_CONFIRM_BUTTON;
    if(color_slot_is(button,BUTTON_TOUCH_SLOT,page,video_color_confirm_row))
        color_ew.set_button_touch(button,(AcSlot){page,color_ew.confirm});
    if(color_slot_is(list,SMART_LOAD_SLOT,list,video_color_load_row))
        set_color_slot(list,SMART_LOAD_SLOT,list,color_ew.load);
    if(color_slot_is(list,SMART_CHANGE_SLOT,list,video_color_stock_option_changed))
        set_color_slot(list,SMART_CHANGE_SLOT,list,color_ew.option_changed);
    if(color_slot_is(list,SMART_REFRESH_SLOT,list,video_color_stock_option_changed))
        set_color_slot(list,SMART_REFRESH_SLOT,list,color_ew.option_changed);
    if(color_slot_is(page,COLOR_APPLY_SLOT,page,video_color_apply_row)) {
        /* A timer already queued for the appended row may still fire. */
        int index=int_at(page,COLOR_PENDING_INDEX);
        if(index>=video_color_list.stock_count) {
            index=stock_color_index();
            if(index<0)index=0;
            memcpy((char *)page+COLOR_PENDING_INDEX,&index,sizeof(index));
        }
        set_color_slot(page,COLOR_APPLY_SLOT,page,color_ew.apply);
    }
    if(pointer_at(list,SMART_MODEL)==video_color_list.model
       && int_at(list,SMART_RANGE)==video_color_list.stock_count+video_color_list.custom_count-1) {
        color_ew.range(list,-1);
        video_color_scroll_to(stock_color_index());
    }
    ew.unlock(page);
    memset(&video_color_list,0,sizeof(video_color_list));
}

static int mount_video_color_list(void *page,int custom_count) {
    void *list=(char *)page+COLOR_RIGHT_LIST;
    void *button=(char *)page+COLOR_CONFIRM_BUTTON;
    void *model=pointer_at(page,COLOR_MODEL);
    if(!ew.cast(list,color_ew.smart_class) || pointer_at(list,VIEW_PARENT)!=page
       || !model || !ew.cast(model,color_ew.enum_class) || pointer_at(list,SMART_MODEL)!=model
       || !color_slot_is(list,SMART_LOAD_SLOT,list,color_ew.load)
       || !color_slot_is(list,SMART_CHANGE_SLOT,list,color_ew.option_changed)
       || !color_slot_is(list,SMART_REFRESH_SLOT,list,color_ew.option_changed)
       || !color_slot_is(page,COLOR_APPLY_SLOT,page,color_ew.apply)
       || !ew.cast(button,color_ew.button_class) || pointer_at(button,VIEW_PARENT)!=page
       || !color_slot_is(button,BUTTON_TOUCH_SLOT,page,color_ew.confirm)
       || !color_slot_is(button,BUTTON_RELEASE_SLOT,page,color_ew.confirm)
       || int_at(list,SMART_RANGE)!=-1)return 0;
    int count=color_ew.count(model);
    int padding=int_at(list,SMART_PADDING);
    if(count<1 || count>5 || (padding!=3 && padding!=5)
       || int_at(list,SMART_ROW_COUNT)!=count+padding-1)return 0;
    for(int i=0;i<count;i++)if(stock_color_code(color_ew.value(model,i))<0)return 0;
    ew.lock(page);
    video_color_list.page=page;video_color_list.list=list;video_color_list.model=model;
    video_color_list.stock_count=count;video_color_list.custom_count=custom_count;video_color_list.last_active=-1;
    set_color_slot(list,SMART_LOAD_SLOT,list,video_color_load_row);
    set_color_slot(list,SMART_CHANGE_SLOT,list,video_color_stock_option_changed);
    set_color_slot(list,SMART_REFRESH_SLOT,list,video_color_stock_option_changed);
    set_color_slot(page,COLOR_APPLY_SLOT,page,video_color_apply_row);
    color_ew.set_button_touch(button,(AcSlot){page,video_color_confirm_row});
    color_ew.range(list,count+custom_count-1);
    return 1;
}

void update_video_color_option(void *root,int32_t *changed) {
    int eligible=root && color_ew.ready && color_ew.video(NULL) && color_ew.pro(NULL);
    atomic_store(&ml_status.video_color_eligible,eligible);
    if(eligible || ml_log_preview_mode())
        ml_sync_log_preview(eligible && video_color_carrier_model()!=NULL);
    void *page=eligible && atomic_load(&ml_status.video_color_ready)?find(color_ew.page_class):NULL;
    if(page) {
        AcRect r=bounds_of(page);
        int width=r.x2-r.x1,height=r.y2-r.y1;
        int geometry=front_display?(width==342 && height==342):
            ((width==712 && height==400) || (width==400 && height==712));
        if(!(int_at(page,VIEW_FLAGS)&FLAG_VISIBLE) || !geometry)page=NULL;
    }
    int custom_count=atomic_load(&ml_status.clog2_ready)?2:1;
    int remount=page!=video_color_list.page || (page && (pointer_at(page,COLOR_MODEL)!=video_color_list.model
        || custom_count!=video_color_list.custom_count));
    int hdr_offer=atomic_load(&ml_status.video_color_active)==ML_COLOR_CLOG2 &&
                  ml_log_preview_hdr_available();
    /* This list shares the page's existing lock, so restore it before the
       right list releases that lock. */
    if(preview_choice.page && (!hdr_offer || preview_choice.page!=page || remount
       || (page && pointer_at(page,COLOR_LEFT_MODEL)!=preview_choice.model)))
        preview_choice_detach();
    if(remount) {
        detach_video_color_list();
        if(page)mount_video_color_list(page,custom_count);
        atomic_store(&ml_status.video_color_menu,video_color_list.page!=NULL);
        if(changed)*changed=1;
    }
    if(hdr_offer && page && video_color_list.page && !preview_choice.page)preview_choice_mount(page);
    if(preview_choice.page)preview_choice_sync();
    if(!video_color_list.page)return;
    int index=stock_color_index();
    int active=video_color_is_selected(index);
    if(video_color_list.pending) {
        int settled=video_color_list.pending>0?active==video_color_list.pending:
            !atomic_load(&ml_status.video_color_active) && index>=0 &&
            stock_color_code(color_ew.value(video_color_list.model,index))==-video_color_list.pending-1;
        if(!settled && ew.ticks()-video_color_list.since<8000)return;
        video_color_list.pending=0;
        video_color_list.last_active=-1;
    }
    if(active!=video_color_list.last_active) {
        video_color_list.last_active=active;
        video_color_scroll_to(active && active<=video_color_list.custom_count?
                       video_color_list.stock_count+active-ML_COLOR_DLOG:index);
        if(changed)*changed=1;
    }
}
