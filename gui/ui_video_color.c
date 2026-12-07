/* Native video color picker and its parameter card. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <string.h>

/* Front and rear GUI builds are checked by attach_extension. The right column of the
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

void prepare_dlog_list(void) {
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
    if(!panel || !(int_at(panel,VIEW_FLAGS)&FLAG_VISIBLE) || !parameter_ew.ready || !color_ew.ready
       || !atomic_load(&ml_status.dlog_active) || !color_ew.video(NULL) || !color_ew.pro(NULL))return NULL;
    void *metadata=parameter_ew.auto_object(parameter_ew.metadata_auto,parameter_ew.metadata_class);
    if(!metadata)return NULL;
    void *model=(char *)metadata+VIDEO_COLOR_CARD_MODEL;
    if(!ew.cast(model,color_ew.enum_class) || int_at(model,OPTION_COMMAND)!=VIDEO_COLOR_CARD_CMD)return NULL;
    int index=color_ew.index(model);
    if(index<0 || index>=color_ew.count(model) || color_ew.value(model,index)!=COLOR_DLOG_M_VALUE)return NULL;
    int count=int_at(panel,PARAM_NATIVE_COUNT);
    for(int i=0;i<count && i<16;i++) {
        void *button=pointer_at(panel,PARAM_NATIVE_BTNS+i*sizeof(void *));
        if(button && ew.cast(button,ew.dtbtn_class) && pointer_at(button,VIEW_PARENT)==panel
           && pointer_at(button,DTBTN_CHOICE)==model)return button;
    }
    return NULL;
}

void update_dlog_color_card(void *panel,int32_t *changed) {
    void *button=find_dlog_color_card(panel);
    if(button!=dlog_color_button) {
        if(dlog_color_button) {
            void *view=(char *)dlog_color_button+DTBTN_VALUE;
            if(dlog_color_text && pointer_at(view,ADV_TEXT_FORMAT_STRING)==dlog_color_text) {
                parameter_ew.update(dlog_color_button);
                if(changed)*changed=1;
            }
            ew.unlock(dlog_color_button);
        }
        dlog_color_button=button;
        dlog_color_text=NULL;
        if(button)ew.lock(button);
    }
    if(button) {
        void *view=(char *)button+DTBTN_VALUE;
        void *before=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        /* Stock refreshes can repopulate this field with D-Log M. Preserve the
           stock 10-bit icon and leave the choice model and touch slot intact. */
        if(!dlog_color_text || before!=dlog_color_text) {
            parameter_ew.label(view,string("D-Log{img0}"));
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

void update_dlog_option(void *root,int32_t *changed) {
    int eligible=root && color_ew.ready && color_ew.video(NULL) && color_ew.pro(NULL);
    atomic_store(&ml_status.dlog_eligible,eligible);
    void *page=eligible && atomic_load(&ml_status.dlog_ready)?find(color_ew.page_class):NULL;
    if(page) {
        AcRect r=bounds_of(page);
        int width=r.x2-r.x1,height=r.y2-r.y1;
        int geometry=front_display?(width==342 && height==342):
            ((width==712 && height==400) || (width==400 && height==712));
        if(!(int_at(page,VIEW_FLAGS)&FLAG_VISIBLE) || !geometry)page=NULL;
    }
    if(page!=dlog_list.page || (page && pointer_at(page,COLOR_MODEL)!=dlog_list.model)) {
        detach_dlog_list();
        if(page)mount_dlog_list(page);
        atomic_store(&ml_status.dlog_menu,dlog_list.page!=NULL);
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
