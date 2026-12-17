/* AC204 rear System Settings: keep the factory bitrate row and its subpage.
 * The four new rows use GeneralSettingPage's own external list provider. */
#include "ui_internal.h"
#include <dlfcn.h>
#include <string.h>

enum {
    SETTINGS_LIST=0x13f8, SETTINGS_NATIVE_COUNT=0x2860,
    LIST_LOAD=0x378, LIST_COUNT=0x6b8, LIST_INDEX=0x6bc, LIST_ITEM=0x170,
    ITEM_PRESS=0x190, ITEM_REFRESH=0x1a0, ITEM_VALUE=0x1650,
    ITEM_NUMBER=0x2308, GENERAL_LOAD=0x15d8, GENERAL_LIST=0x18c0,
    BITRATE_INDEX=13, QUALITY_ROW=14, EXTRA_ROWS=4,
    QUALITY=0, RAW, LRV, RECORD
};
_Static_assert(QUALITY_ROW+EXTRA_ROWS-1==RECORD+14,"row order follows the kind order");

static const char *const quality_labels[]={"Light","Medium","High","Extra High","Max"};
static const char *const toggle_labels[]={"关","开"};
static const char *const kind_titles[]={"HEIC 画质","RAW 无损压缩","LRV 还原","LRV 录制"};
static const char *const kind_notes[]={
    "高画质照片占用更多存储空间。",
    "适用于仅 RAW 和 HEIC+RAW，不改变原始像素。",
    "D-Log / C-Log2 录像的低码率代理使用还原后的画面，便于机身回放。",
    "关闭后不录制完整的低码率代理，只保留每秒一帧的幻灯片代理。从下一段录像起生效。",
};
static struct {
    void *page_class,*list_class,*bitmap_class,*photo_icon,*card_icon;
    void (*set_subpage)(void *,void *),(*title)(void *,void *),(*note)(void *,void *);
    void (*provider)(void *,AcSlot),(*external)(void *,int),(*count)(void *,int);
    void (*check)(void *,int),(*observe)(void *,void *),(*refresh)(void *);
    void (*bitrate)(void *,void *);
    int ready;
} encoding_ew;
static void *settings, *choice_page;
static int choice_kind, shown[EXTRA_ROWS];

void prepare_encoding_menu(void) {
#define BIND(field,name) do {void *p=dlsym(RTLD_DEFAULT,name);if(!p)return;memcpy(&encoding_ew.field,&p,sizeof(p));} while(0)
    BIND(page_class,"__vmt_CameraCtrlGeneralSettingPage");
    BIND(bitmap_class,"__vmt_ResourcesBitmap");
    BIND(photo_icon,"BitmapsIc_Liveview_Model_Photo");
    BIND(card_icon,"BitmapsIc_SystemSet_Card");
    BIND(list_class,"__vmt_WidgetsVerticalListEx");
    BIND(set_subpage,"OsmoGuiOsmoBasePage_SetSubPage");
    BIND(title,"CameraCtrlGeneralSettingPage_OnSetTitleString");
    BIND(note,"CameraCtrlGeneralSettingPage_OnSetFootnoteString");
    BIND(external,"CameraCtrlGeneralSettingPage_OnSetUseExternalMethod");
    BIND(provider,"CameraCtrlGeneralSettingPage_OnSetLoadList");
    BIND(count,"CameraCtrlGeneralSettingPage_OnSetNoOfItems");
    BIND(refresh,"CameraCtrlGeneralSettingPage_RefreshList");
    BIND(check,"WidgetsListItem_OnSetCheckOn");
    BIND(observe,"WidgetsListItem_OnSetObserveOptions");
    BIND(bitrate,"CameraCtrlCameraSettingPage_onPressBitRate");
#undef BIND
    encoding_ew.ready=1;
}

static int kind_count(int kind) { return kind==QUALITY?5:2; }

static int selection(int kind) {
    return atomic_load(kind==QUALITY?&ml_status.heic_quality:kind==RAW?&ml_status.raw_lossless:
                       kind==LRV?&ml_status.proxy_restore:&ml_status.proxy_record);
}

static _Atomic int *request_of(int kind) {
    return kind==QUALITY?&ml_status.heic_quality_request:kind==RAW?&ml_status.raw_lossless_request:
           kind==LRV?&ml_status.proxy_restore_request:&ml_status.proxy_record_request;
}

static const char *encoding_label(int kind,int index) {
    if(kind<QUALITY || kind>RECORD || index<0 || index>=kind_count(kind))return "";
    return kind==QUALITY?quality_labels[index]:toggle_labels[index];
}

static void choose_encoding(void *self,void *sender) {
    if(!self || self!=choice_page || !sender || !atomic_load(&ml_status.encoding_ready) ||
       !ew.cast(sender,ew.item_class) || !ew.cast(self,encoding_ew.page_class))return;
    int index=int_at(sender,ITEM_NUMBER);
    void *list=(char *)self+GENERAL_LIST;
    if(int_at(list,LIST_COUNT)!=kind_count(choice_kind) || index<0 || index>=kind_count(choice_kind) ||
       ew.list_item(list,index)!=sender)return;
    atomic_store(request_of(choice_kind),index+1);
    ml_wake_command_worker();
}

static void finish_row(void *item,void *list,int index,int count) {
    ew.item_number(item,index);
    ew.item_count(item,count);
    ew.embedded(item,1);
    AcSlot slot={list,ew.list_refresh};
    memcpy((char *)item+ITEM_REFRESH,&slot,sizeof(slot));
    AcRect r=bounds_of(item),viewport=bounds_of(list);
    r.x2=r.x1+viewport.x2-viewport.x1;
    ew.bounds(item,r);
}

static void load_choices(void *self,void *list) {
    if(!self || self!=choice_page || !list || list!=(char *)self+GENERAL_LIST || !ew.cast(list,encoding_ew.list_class))return;
    int index=int_at(list,LIST_INDEX),count=int_at(list,LIST_COUNT);
    void *item=ew.cast(pointer_at(list,LIST_ITEM),ew.item_class);
    if(!item || count!=kind_count(choice_kind) || index<0 || index>=count)return;
    ew.item_options(item,0x82); /* Native single choice with the green check. */
    ew.item_string(item,string(encoding_label(choice_kind,index)));
    ew.item_disable(item,0);
    ew.item_press(item,(AcSlot){self,choose_encoding});
    encoding_ew.check(item,selection(choice_kind)==index);
    finish_row(item,list,index,count);
}

static void open_encoding(void *self,void *sender) {
    if(!self || self!=settings || !sender || !atomic_load(&ml_status.encoding_ready))return;
    void *list=(char *)self+SETTINGS_LIST;
    int kind=QUALITY;
    while(kind<EXTRA_ROWS && sender!=ew.list_item(list,QUALITY_ROW+kind))kind++;
    if(kind==EXTRA_ROWS)return;
    void *page=ew.new_object(encoding_ew.page_class,NULL);
    if(!page)return;
    ew.lock(page);
    choice_page=page;
    choice_kind=kind;
    encoding_ew.title(page,string(kind_titles[kind]));
    encoding_ew.note(page,string(kind_notes[kind]));
    encoding_ew.external(page,0);
    encoding_ew.provider(page,(AcSlot){page,load_choices});
    encoding_ew.count(page,kind_count(kind));
    encoding_ew.set_subpage(self,page);
    ew.unlock(page);
}

static void row_value(void *item,int kind) {
    void *text=(char *)item+ITEM_VALUE;
    if(ew.cast(text,ew.text_class))ew.text_string(text,string(encoding_label(kind,selection(kind))));
}

static int factory_index(int row) {
    if(row<QUALITY_ROW)return row;
    return row<QUALITY_ROW+EXTRA_ROWS?-1:row-EXTRA_ROWS;
}

static void load_settings(void *page,void *list) {
    if(!page || page!=settings || list!=(char *)page+SETTINGS_LIST)return;
    int row=int_at(list,LIST_INDEX),native=factory_index(row);
    if(row<0 || row>=int_at(list,LIST_COUNT))return;
    if(native>=0) {
        /* The stock loader consumes LIST_INDEX synchronously. Restore the
         * physical index before the native list continues its layout pass. */
        memcpy((char *)list+LIST_INDEX,&native,sizeof(native));
        ew.native_load(page,list);
        memcpy((char *)list+LIST_INDEX,&row,sizeof(row));
        return;
    }
    void *item=ew.cast(pointer_at(list,LIST_ITEM),ew.item_class);
    if(!item)return;
    ew.item_options(item,0x17);
    void *icon=row==QUALITY_ROW?encoding_ew.photo_icon:encoding_ew.card_icon;
    ew.item_icon(item,ew.load_resource(icon,encoding_ew.bitmap_class));
    ew.item_string(item,string(kind_titles[row-QUALITY_ROW]));
    encoding_ew.observe(item,NULL);
    ew.item_disable(item,0);
    ew.item_press(item,(AcSlot){page,open_encoding});
    ew.item_disabled_press(item,(AcSlot){0});
    row_value(item,row-QUALITY_ROW);
    finish_row(item,list,0,1);
    atomic_fetch_add(&ml_status.menu_loads,1);
}

static void detach_settings(void) {
    if(!settings)return;
    void *page=settings,*list=(char *)page+SETTINGS_LIST;
    AcSlot slot;
    memcpy(&slot,(char *)list+LIST_LOAD,sizeof(slot));
    if(slot.object==page && slot.method==load_settings) {
        slot.method=ew.native_load;
        memcpy((char *)list+LIST_LOAD,&slot,sizeof(slot));
        int count=int_at(page,SETTINGS_NATIVE_COUNT);
        if(count==29 || count==32) {
            ew.list_count(list,QUALITY_ROW);
            ew.list_count(list,count);
        }
    }
    choice_page=NULL;
    settings=NULL;
    ew.unlock(page);
    atomic_store(&ml_status.menu_attached,0);
}

void inspect_encoding_menu(void *page) {
    if(!encoding_ew.ready)return;
    if(page!=settings)detach_settings();
    if(!page)return;
    int count=int_at(page,SETTINGS_NATIVE_COUNT);
    void *list=(char *)page+SETTINGS_LIST;
    if((count!=29 && count!=32) || !ew.cast(list,encoding_ew.list_class))return;
    if(!settings) {
        if(!atomic_load(&ml_status.encoding_ready) || int_at(list,LIST_COUNT)!=count)return;
        AcSlot slot,rate;
        memcpy(&slot,(char *)list+LIST_LOAD,sizeof(slot));
        void *bitrate=ew.list_item(list,BITRATE_INDEX);
        if(!bitrate || !ew.cast(bitrate,ew.item_class))return;
        memcpy(&rate,(char *)bitrate+ITEM_PRESS,sizeof(rate));
        if(slot.object!=page || slot.method!=ew.native_load ||
           rate.object!=page || rate.method!=encoding_ew.bitrate)return;
        ew.lock(page);
        settings=page;
        /* Discard shifted views so no previous item's switch, observer or
         * press handler can be reused for a different factory action. */
        ew.list_count(list,QUALITY_ROW);
        slot.method=load_settings;
        memcpy((char *)list+LIST_LOAD,&slot,sizeof(slot));
        for(int kind=0;kind<EXTRA_ROWS;kind++)shown[kind]=-1;
    }
    if(int_at(list,LIST_COUNT)!=count+EXTRA_ROWS)ew.list_count(list,count+EXTRA_ROWS);
    atomic_store(&ml_status.menu_attached,1);
    atomic_store(&ml_status.native_items,count);
    int changed=0;
    for(int kind=0;kind<EXTRA_ROWS;kind++) {
        int value=selection(kind);
        if(value!=shown[kind]) { changed=1; break; }
    }
    if(!changed)return;
    for(int kind=0;kind<EXTRA_ROWS;kind++) {
        shown[kind]=selection(kind);
        void *item=ew.list_item(list,QUALITY_ROW+kind);
        if(item && ew.cast(item,ew.item_class))row_value(item,kind);
    }
    void *subpage=find(encoding_ew.page_class);
    if(subpage && subpage==choice_page)
        encoding_ew.refresh(subpage);
}
