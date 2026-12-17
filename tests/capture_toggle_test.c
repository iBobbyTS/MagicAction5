/* Exercise the real parameter and shutter callbacks with EW rendering stubs. */
#include "../gui/ui.c"
#include "../gui/ui_encoding.c"
#include "../gui/ui_thermal.c"
#include "../gui/ui_interval_settings.c"
static int stub_open_interval_settings(void *panel);
#define open_interval_settings stub_open_interval_settings
#include "../gui/ui_interval.c"
#undef open_interval_settings
#include "../gui/ui_photo_format.c"
#include "../gui/ui_video_color.c"
#include <assert.h>
#include <sys/wait.h>

MlStatus ml_status;
char ml_ui_debug[65536];
_Atomic int ml_ui_debug_ready;
const int ml_intervals[]={5,10,20};
const int ml_interval_count=3;
void ml_wake_command_worker(void) {}
void ml_request_enable(int enabled) {atomic_store(&ml_status.enable_request,enabled);}
void ml_request_bracket_enable(int enabled) {atomic_store(&ml_status.bracket_enable_request,enabled);}
void ml_request_live_enable(int enabled) {atomic_store(&ml_status.live_enable_request,enabled);}
void ml_request_photo_hdr(int enabled) {atomic_store(&ml_status.photo_hdr_request,enabled);}
void ml_request_photo_format(int format) {atomic_store(&ml_status.photo_format_request,format);}
void ml_request_fps_mode(int integer) {atomic_store(&ml_status.fps_mode_request,integer);}
void ml_request_video_color(int selection) {atomic_store(&ml_status.video_color_request,selection);}
void ml_sync_log_preview(int carrier) {(void)carrier;}
int ml_log_preview_mode(void) {return 0;}
static int stub_hdr_offer,stub_hdr_selection=0,stub_hdr_accept=1;
static int hdr_enable_calls,hdr_disable_calls;
int ml_log_preview_hdr_available(void) {return stub_hdr_offer;}
int ml_log_preview_selection(void) {return stub_hdr_selection;}
int ml_log_preview_select_hdr(int enabled) {
    if(!enabled) {hdr_disable_calls++;return 1;}
    hdr_enable_calls++;
    return stub_hdr_accept;
}

static int native_presses;
static char label[32];
static uint32_t label_color;
static void native_press(void *self,void *sender) {
    (void)self;(void)sender;
    native_presses++;
}
static void *stub_string(const char *text,int32_t len) {
    (void)len;
    snprintf(label,sizeof(label),"%s",text);
    return label;
}
static void stub_text(void *object,void *text) {(void)object;(void)text;}
static void stub_color(void *object,uint32_t color) {(void)object;label_color=color;}

static struct {
    _Alignas(8) unsigned char object[0x2500]; /* Embed the real panel ABI in the test fixture. */
    void *type;
    char text[32];
} views[64];
static int objects_created,badge_removals;
static void *stub_object(void *type,void *autoobject) {
    (void)autoobject;
    assert(objects_created<(int)(sizeof(views)/sizeof(views[0])));
    views[objects_created].type=type;
    return views[objects_created++].object;
}
static void stub_lock(void *object) {(void)object;}
static void stub_bounds(void *object,AcRect rect) {
    memcpy((char *)object+VIEW_BOUNDS,&rect,sizeof(rect));
}
static void stub_add(void *parent,void *object,int32_t pos) {
    (void)pos;
    assert(!pointer_at(object,VIEW_PARENT));
    memcpy((char *)object+VIEW_PARENT,&parent,sizeof(parent));
}
static void stub_remove(void *parent,void *object) {
    assert(pointer_at(object,VIEW_PARENT)==parent);
    void *none=NULL;
    memcpy((char *)object+VIEW_PARENT,&none,sizeof(none));
    badge_removals++;
}
static uint8_t normal_photo;
static int stub_open_interval_settings(void *panel) {return panel && interval_settings_editable();}
static uint8_t stub_normal_photo(void *self) {(void)self;return normal_photo;}

static int stub_color_value(void *model,int index) {
    const int values[]={1,6,3,5};
    assert(model==video_color_list.model && index>=0 && index<4);
    return values[index];
}

static uint32_t stub_color_ticks(void) {return 100;}

static int loaded_color_index;
static void stub_load_color_row(void *self,void *sender) {
    (void)sender;
    loaded_color_index=int_at(self,SMART_LOADING_INDEX);
}
static void *stub_color_cast(void *object,void *type) {
    (void)type;
    return object;
}

static const char *rendered_color_row;
static void set_rendered_color(void *title,void *text) {
    (void)title;
    rendered_color_row=text;
}

static void *stable_color_string(const char *text,int32_t length) {
    (void)length;
    return (void *)text;
}

static void *share_color_string(void *text) {return text;}

static void native_color_row_cache(void *self,void *sender) {
    (void)sender;
    void *row=pointer_at(self,SMART_ROW);
    int index=int_at(self,SMART_LOADING_INDEX)-int_at(self,SMART_PADDING)/2;
    const char *stock[]={ "Normal 8bit", "Normal 10bit", "HLG", "D-Log M 10bit" };
    const char *text=index>=0 && index<4?stock[index]:NULL;
    const char *cache=pointer_at(row,ITEM_CACHED_TITLE);
    /* OnLoadItem updates the label only if the item's cached text differs. */
    if(text==cache || (text && cache && !strcmp(text,cache)))return;
    memcpy((char *)row+ITEM_CACHED_TITLE,&text,sizeof(text));
    ew.shadow_string((char *)row+ITEM_TITLE,(void *)text);
}

static void test_dlog_row_recycling(void) {
    unsigned char list[SMART_PADDING+sizeof(int)]={0};
    unsigned char row[ITEM_CACHED_TITLE+sizeof(void *)]={0};
    void *row_object=row;
    memcpy(list+SMART_ROW,&row_object,sizeof(row_object));
    video_color_list.list=list;
    video_color_list.stock_count=4;
    video_color_list.custom_count=2;
    color_ew.load=native_color_row_cache;
    color_ew.share_string=share_color_string;
    ew.cast=stub_color_cast;
    ew.new_string=stable_color_string;
    ew.shadow_string=set_rendered_color;

    const int rows[]={5,4,3,4,3,5,3,5,6};
    const char *titles[]={"C-Log2","D-Log","D-Log M 10bit","D-Log",
                          "D-Log M 10bit","C-Log2","D-Log M 10bit","C-Log2",NULL};
    for(int padding=3;padding<=5;padding+=2) {
        memcpy(list+SMART_PADDING,&padding,sizeof(padding));
        for(size_t i=0;i<sizeof(rows)/sizeof(rows[0]);i++) {
            int loading=rows[i]+padding/2;
            memcpy(list+SMART_LOADING_INDEX,&loading,sizeof(loading));
            video_color_load_row(list,NULL);
            assert(int_at(list,SMART_LOADING_INDEX)==loading);
            assert(titles[i]?rendered_color_row && !strcmp(rendered_color_row,titles[i]):!rendered_color_row);
        }
    }
}

static int carrier_index,native_color_refreshes,color_scroll_offset;
static int current_stock_color_index(void *model) {
    assert(model==video_color_list.model);
    return carrier_index;
}

static void record_color_scroll(void *list,int offset) {
    assert(list==(char *)video_color_list.list+SMART_CORE_LIST);
    color_scroll_offset=offset;
}

static void stock_color_refresh(void *list,void *sender) {
    native_color_refreshes++;
    if(sender==(char *)list+SMART_OPTION_OBSERVER && ((unsigned char *)list)[SMART_FORWARD_OPTION])return;
    memcpy((char *)list+SMART_SELECTED,&carrier_index,sizeof(carrier_index));
    record_color_scroll((char *)list+SMART_CORE_LIST,-73*carrier_index);
}

static void test_dlog_carrier_refresh(void) {
    unsigned char list[SMART_FORWARD_OPTION+1]={0};
    int row_height=73;
    memcpy(list+SMART_ROW_HEIGHT,&row_height,sizeof(row_height));
    video_color_list.list=list;
    video_color_list.model=&video_color_list;
    video_color_list.stock_count=4;
    video_color_list.custom_count=2;
    color_ew.index=current_stock_color_index;
    color_ew.value=stub_color_value;
    color_ew.scroll=record_color_scroll;
    color_ew.option_changed=stock_color_refresh;
    carrier_index=3;
    atomic_store(&ml_status.video_color_active,ML_COLOR_DLOG);
    video_color_scroll_to(3);

    /* The wheel is at D-Log M. Its native apply timer has yet to send any request. */
    assert(!video_color_list.pending);
    video_color_stock_option_changed(list,NULL);
    assert(int_at(list,SMART_SELECTED)==3 && color_scroll_offset==-219);

    video_color_scroll_to(5);
    video_color_stock_option_changed(list,NULL);
    assert(int_at(list,SMART_SELECTED)==5 && color_scroll_offset==-365);

    int refreshes=native_color_refreshes;
    list[SMART_FORWARD_OPTION]=1;
    video_color_stock_option_changed(list,list+SMART_OPTION_OBSERVER);
    assert(native_color_refreshes==refreshes+1 && color_scroll_offset==-365);

    list[SMART_FORWARD_OPTION]=0;
    carrier_index=2;  /* A real stock model change still updates the wheel. */
    video_color_stock_option_changed(list,NULL);
    assert(int_at(list,SMART_SELECTED)==2 && color_scroll_offset==-146);
    atomic_store(&ml_status.video_color_active,ML_COLOR_STOCK);
    carrier_index=3;
    video_color_stock_option_changed(list,NULL);
    assert(int_at(list,SMART_SELECTED)==3 && color_scroll_offset==-219);
}

static int video_confirm_calls,video_timer_stops;
static int expected_confirm_request,expected_timer_stops;

static void stop_color_timer(void *timer) {
    assert(timer==&video_timer_stops);
    video_timer_stops++;
}

static void native_color_confirm(void *page,void *sender) {
    (void)sender;
    assert(page==video_color_list.page);
    assert(atomic_load(&ml_status.video_color_request)==expected_confirm_request);
    assert(video_timer_stops==expected_timer_stops);
    video_confirm_calls++;
}

static void test_dlog_fast_confirm(void) {
    unsigned char page[COLOR_PENDING_INDEX+sizeof(int)]={0};
    unsigned char list[SMART_SELECTED+sizeof(int)]={0};
    void *timer=&video_timer_stops;
    memcpy(page+COLOR_APPLY_TIMER+CORE_TIMER_HANDLE,&timer,sizeof(timer));
    video_color_list.page=page;
    video_color_list.list=list;
    video_color_list.model=&video_color_list;
    video_color_list.stock_count=4;
    video_color_list.custom_count=2;
    color_ew.index=current_stock_color_index;
    color_ew.value=stub_color_value;
    color_ew.confirm=native_color_confirm;
    color_ew.reset_timer=stop_color_timer;
    ew.ticks=stub_color_ticks;
    carrier_index=3;
    atomic_store(&ml_status.video_color_ready,1);
    atomic_store(&ml_status.clog2_ready,1);
    atomic_store(&ml_status.video_color_active,ML_COLOR_DLOG);
    int selected=5;
    memcpy(list+SMART_SELECTED,&selected,sizeof(selected));
    expected_confirm_request=ML_COLOR_CLOG2;
    expected_timer_stops=1;
    video_color_confirm_row(page,NULL);
    assert(video_color_list.pending==ML_COLOR_CLOG2);

    /* The worker already sent this choice. Confirm must not enqueue it again. */
    atomic_store(&ml_status.video_color_request,0);
    expected_confirm_request=0;
    expected_timer_stops=2;
    video_color_confirm_row(page,NULL);

    video_color_list.pending=0;
    atomic_store(&ml_status.video_color_active,ML_COLOR_CLOG2);
    expected_timer_stops=3;
    video_color_confirm_row(page,NULL);

    atomic_store(&ml_status.video_color_active,ML_COLOR_STOCK);
    selected=3;
    memcpy(list+SMART_SELECTED,&selected,sizeof(selected));
    video_color_confirm_row(page,NULL);
    assert(video_confirm_calls==4);
}

static void test_dlog_selection(void) {
    unsigned char page[COLOR_PENDING_INDEX+sizeof(int)]={0};
    unsigned char list[SMART_PADDING+sizeof(int)]={0};
    unsigned char row[ITEM_CACHED_TITLE+sizeof(void *)]={0};
    video_color_list.page=page;
    video_color_list.list=list;
    video_color_list.model=&video_color_list;
    video_color_list.stock_count=4;
    video_color_list.custom_count=2;
    color_ew.apply=native_press;
    color_ew.value=stub_color_value;
    color_ew.load=stub_load_color_row;
    color_ew.share_string=share_color_string;
    ew.ticks=stub_color_ticks;
    ew.cast=stub_color_cast;
    ew.shadow_string=stub_text;
    void *row_object=row;
    memcpy(list+SMART_ROW,&row_object,sizeof(row_object));
    for(int padding=3;padding<=5;padding+=2) {
        memcpy(list+SMART_PADDING,&padding,sizeof(padding));
        for(int custom=0;custom<2;custom++) {
            int loading=4+padding/2+custom;
            memcpy(list+SMART_LOADING_INDEX,&loading,sizeof(loading));
            video_color_load_row(list,NULL);
            assert(loaded_color_index==3+padding/2 && int_at(list,SMART_LOADING_INDEX)==loading);
            assert(!strcmp(label,custom?"C-Log2":"D-Log"));
        }
    }
    int index=3;
    memcpy(page+COLOR_PENDING_INDEX,&index,sizeof(index));
    video_color_apply_row(page,NULL);
    assert(native_presses==1 && !atomic_load(&ml_status.video_color_request));

    index=4;
    memcpy(page+COLOR_PENDING_INDEX,&index,sizeof(index));
    video_color_apply_row(page,NULL);
    assert(!atomic_load(&ml_status.video_color_request));
    atomic_store(&ml_status.video_color_ready,1);
    video_color_apply_row(page,NULL);
    assert(native_presses==1 && atomic_load(&ml_status.video_color_request)==ML_COLOR_DLOG);

    atomic_store(&ml_status.video_color_active,ML_COLOR_DLOG);
    assert(video_color_is_selected(3)==ML_COLOR_DLOG && !video_color_is_selected(2));
    index=5;
    memcpy(page+COLOR_PENDING_INDEX,&index,sizeof(index));
    video_color_apply_row(page,NULL);
    assert(atomic_load(&ml_status.video_color_request)==ML_COLOR_DLOG);
    atomic_store(&ml_status.clog2_ready,1);
    video_color_apply_row(page,NULL);
    assert(atomic_load(&ml_status.video_color_request)==ML_COLOR_CLOG2);
    atomic_store(&ml_status.video_color_active,ML_COLOR_CLOG2);
    assert(video_color_is_selected(3)==ML_COLOR_CLOG2 && !video_color_is_selected(2));
    index=3;
    memcpy(page+COLOR_PENDING_INDEX,&index,sizeof(index));
    video_color_apply_row(page,NULL);
    assert(native_presses==1 && atomic_load(&ml_status.video_color_request)==-62);
    index=2;
    memcpy(page+COLOR_PENDING_INDEX,&index,sizeof(index));
    video_color_apply_row(page,NULL);
    assert(native_presses==1 && atomic_load(&ml_status.video_color_request)==-61);
}

static int preview_scroll_offset;
static int native_choice_calls;
static void native_choice(void *page,void *list) {
    assert(page==preview_choice.page && list==preview_choice.list);
    assert(int_at(list,SMART_SELECTED)<2);
    native_choice_calls++;
}
static void record_preview_scroll(void *list,int offset) {
    assert(list==(char *)preview_choice.list+SMART_CORE_LIST);
    preview_scroll_offset=offset;
}

static void test_preview_choices(void) {
    unsigned char list[SMART_ROLLING+1]={0};
    unsigned char row[ITEM_CACHED_TITLE+sizeof(void *)]={0};
    void *row_object=row;
    int padding=3,height=73;
    memcpy(list+SMART_ROW,&row_object,sizeof(row_object));
    memcpy(list+SMART_PADDING,&padding,sizeof(padding));
    memcpy(list+SMART_ROW_HEIGHT,&height,sizeof(height));
    preview_choice.list=list;
    preview_choice.model=&preview_choice;
    preview_choice.stock_count=2;
    preview_choice.last_effective=-1;
    color_ew.load=stub_load_color_row;
    color_ew.share_string=share_color_string;
    color_ew.scroll=record_preview_scroll;
    ew.cast=stub_color_cast;
    ew.new_string=stable_color_string;
    ew.shadow_string=set_rendered_color;

    for(int row_index=0;row_index<=2;row_index++) {
        int loading=row_index+padding/2;
        memcpy(list+SMART_LOADING_INDEX,&loading,sizeof(loading));
        rendered_color_row=NULL;
        preview_choice_load_row(list,NULL);
        assert(int_at(list,SMART_LOADING_INDEX)==loading);
        assert(loaded_color_index==(row_index==0?loading:2));
        if(row_index==0)assert(!rendered_color_row);
        else assert(!strcmp(rendered_color_row,row_index==1?"SDR":"HDR"));
    }

    int actual=0;
    memcpy(list+SMART_SELECTED,&actual,sizeof(actual));
    preview_choice.page=&preview_choice;
    preview_choice.native_change=(AcSlot){preview_choice.page,native_choice};
    stub_hdr_selection=0;stub_hdr_offer=1;stub_hdr_accept=1;
    preview_choice_sync();
    assert(int_at(list,SMART_SELECTED)==0 && preview_choice.last_effective==0);

    actual=2;
    memcpy(list+SMART_SELECTED,&actual,sizeof(actual));
    preview_choice_changed(preview_choice.page,list);
    assert(hdr_enable_calls==1 && native_choice_calls==0);
    stub_hdr_selection=2;
    preview_choice_sync();
    assert(preview_scroll_offset==-146);

    /* The stock observer redraws its old row after both tap and slide. */
    actual=1;
    memcpy(list+SMART_SELECTED,&actual,sizeof(actual));
    preview_choice_sync();
    assert(int_at(list,SMART_SELECTED)==2 && hdr_disable_calls==0);
    list[SMART_ROLLING]=1;
    memcpy(list+SMART_SELECTED,&actual,sizeof(actual));
    preview_choice_sync();
    assert(int_at(list,SMART_SELECTED)==1);
    list[SMART_ROLLING]=0;
    preview_choice_changed(preview_choice.page,list);
    assert(hdr_disable_calls==1 && native_choice_calls==1);
    stub_hdr_selection=0;
    preview_choice_sync();
    assert(int_at(list,SMART_SELECTED)==0);
    memset(&preview_choice,0,sizeof(preview_choice));
}

static struct {int size,opacity,offset,layouts;uint32_t color,alignment;} ev_style;
static void stub_ev_size(void *object,int32_t value) {assert(object==capture_badge);ev_style.size=value;}
static void stub_ev_opacity(void *object,int32_t value) {assert(object==capture_badge);ev_style.opacity=value;}
static void stub_ev_offset(void *object,int32_t value) {
    assert(object==capture_badge && bounds_of(object).x2>bounds_of(object).x1);
    ev_style.offset=value;
    ev_style.layouts++;
}
static void stub_ev_color(void *object,uint32_t value) {assert(object==capture_badge);ev_style.color=value;}
static void stub_ev_align(void *object,uint32_t value) {assert(object==capture_badge);ev_style.alignment=value;}
static void stub_ev_string(void *object,void *value) {assert(object==capture_badge && value==label);}
static void use_ev_text_stubs(void) {
    ew.shadow_text_class=&ew.shadow_text_class;
    ew.shadow_size=stub_ev_size;ew.group_opacity=stub_ev_opacity;ew.shadow_offset=stub_ev_offset;
    ew.shadow_color=stub_ev_color;ew.shadow_align=stub_ev_align;ew.shadow_string=stub_ev_string;
}
static void assert_native_ev_style(void) {
    assert(views[objects_created-1].type==ew.shadow_text_class);
    assert(ev_style.size==32 && ev_style.opacity==204 && ev_style.offset==2);
    assert(ev_style.color==0xffffffff && ev_style.alignment==0x14);
}

static void test_capture_badge(void) {
    char liveview[VIEW_BOUNDS+sizeof(AcRect)]={0};
    AcRect bounds={0,0,712,400};
    memcpy(liveview+VIEW_BOUNDS,&bounds,sizeof(bounds));
    ew.new_object=stub_object;
    ew.lock=ew.unlock=stub_lock;
    ew.bounds=stub_bounds;
    ew.add=stub_add;
    ew.remove=stub_remove;
    use_ev_text_stubs();
    int32_t changed=0;
    atomic_store(&ml_status.shoot_interval,10);
    update_capture_badge(liveview,&changed);
    assert(!capture_badge && !changed);
    atomic_store(&ml_status.enable_cfg,1);
    update_capture_badge(liveview,&changed);
    assert(!capture_badge && !changed); /* Unavailable native mode must be hidden. */
    ew.is_normal_photo=stub_normal_photo;
    update_capture_badge(liveview,&changed);
    assert(!capture_badge && !changed); /* Enabled while starting outside photo mode. */
    normal_photo=1;
    update_capture_badge(liveview,&changed);
    assert(capture_badge && changed && !strcmp(label,"间隔：10 秒"));
    assert(objects_created==1); /* Just the stock text component, no rectangle. */
    assert_native_ev_style();
    void *original_badge=capture_badge;
    AcRect rect=bounds_of(capture_badge);
    assert(rect.x2==704 && rect.y1==130 && rect.y2==174);
    changed=0;
    update_capture_badge(liveview,&changed);
    assert(!changed && ev_style.layouts==1);
    stub_bounds(liveview,(AcRect){0,0,680,400});
    update_capture_badge(liveview,&changed);
    assert(changed && bounds_of(capture_badge).x2==672 && ev_style.layouts==2);
    changed=0;
    atomic_store(&ml_status.shoot_interval,60);
    update_capture_badge(liveview,&changed);
    assert(changed && !strcmp(label,"间隔：1 分"));
    atomic_store(&ml_status.shoot_running,1);
    atomic_store(&ml_status.shoot_interval,120);
    atomic_store(&ml_status.shoot_next_us,now_us()+94500000);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"95s/2 分"));
    atomic_store(&ml_status.shoot_interval,240);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"95s/4 分"));
    atomic_store(&ml_status.shoot_interval,10);
    long last_second=now_us()+750000;
    atomic_store(&ml_status.shoot_next_us,last_second);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"1s/10 秒"));
    /* A save can span multiple polls; an expired deadline must not show 0 or 1. */
    long previous_shot=now_us()-3250000;
    atomic_store(&ml_status.shoot_next_us,previous_shot);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"拍摄中/10 秒"));
    atomic_store(&ml_status.shoot_next_us,previous_shot);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"拍摄中/10 秒"));
    /* Resume the existing 10-second schedule after a little over 3 seconds. */
    atomic_store(&ml_status.shoot_next_us,previous_shot+10000000);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"7s/10 秒"));
    char next_liveview[VIEW_BOUNDS+sizeof(AcRect)]={0};
    memcpy(next_liveview+VIEW_BOUNDS,&bounds,sizeof(bounds));
    update_capture_badge(next_liveview,NULL);
    assert(badge_removals==1 && pointer_at(original_badge,VIEW_PARENT)==next_liveview);
    assert(capture_badge==original_badge);
    update_capture_badge(NULL,NULL);
    assert(badge_removals==2 && !pointer_at(original_badge,VIEW_PARENT));
    atomic_store(&ml_status.shoot_next_us,0);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"拍摄中/10 秒"));
    atomic_store(&ml_status.shoot_interval,60);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"拍摄中/1 分"));
    atomic_store(&ml_status.shoot_running,0);
    update_capture_badge(liveview,NULL);
    assert(!strcmp(label,"间隔：1 分"));
    atomic_store(&ml_status.enable_cfg,0);
    update_capture_badge(liveview,NULL);
    assert(!pointer_at(original_badge,VIEW_PARENT) && badge_removals==3);
    atomic_store(&ml_status.enable_cfg,1);
    update_capture_badge(liveview,NULL);
    assert(capture_badge==original_badge);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==1);
    /* Switching modes can reuse the same native liveview object. */
    normal_photo=0;
    changed=0;
    update_capture_badge(liveview,&changed);
    assert(changed && !pointer_at(original_badge,VIEW_PARENT));
    assert(atomic_load(&ml_status.enable_cfg)==1);
    normal_photo=1;
    update_capture_badge(liveview,NULL);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==1);
    assert(!strcmp(label,"间隔：1 分"));
    atomic_store(&ml_status.shoot_running,1);
    normal_photo=0;
    update_capture_badge(liveview,NULL);
    assert(!pointer_at(original_badge,VIEW_PARENT) && atomic_load(&ml_status.shoot_running)==1);
    normal_photo=1;
    update_capture_badge(liveview,NULL);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==1);
    assert(!strcmp(label,"拍摄中/1 分"));
}

static int view_index(void *object) {
    for(int i=0;i<objects_created;i++)if(views[i].object==object)return i;
    assert(0 && "unknown EW view");
    return -1;
}
static void *fixture_pannel;
static AcSlot observer;
static int range_count, range_updates, retarget_calls;
static void *stub_cast(void *object,void *type) {
    if(!object || !type)return NULL;
    void *actual;
    if(fixture_pannel && object==param_part(fixture_pannel,PARAM_OUTLINE))actual=ew.outline_class;
    else if(fixture_pannel && object==param_part(fixture_pannel,PARAM_TAIL))actual=ew.param_tail_class;
    else {
        for(int i=0;i<objects_created;i++)if(views[i].type==ew.dtbtn_class) {
            char *b=(char *)views[i].object;
            if(object==b+0x1d0)return type==param_ew.round_class?object:NULL;
            if(object==b+0x5a8 || object==b+0xaa0)return type==ew.adv_text_class?object:NULL;
        }
        actual=views[view_index(object)].type;
    }
    return actual==type || (type==ew.group_class && (actual==ew.pannel_class || actual==ew.liveview_class
              || actual==ew.front_page_class || actual==ew.front_param_icon_class))?object:NULL;
}
static void *stub_next(void *parent,void *child,uint32_t filter) {
    (void)filter;
    for(int i=child?view_index(child)+1:0;i<objects_created;i++)
        if(pointer_at(views[i].object,VIEW_PARENT)==parent)return views[i].object;
    return NULL;
}
static void stub_panel_bounds(void *object,AcRect rect) {
    memcpy((char *)object+VIEW_BOUNDS,&rect,sizeof(rect));
}
static void set_ptr(void *object,size_t offset,void *value) {
    memcpy((char *)object+offset,&value,sizeof(value));
}
static void set_int(void *object,size_t offset,int32_t value) {
    memcpy((char *)object+offset,&value,sizeof(value));
}
static void stub_insert_behind(void *parent,void *view,void *tail) {
    assert(!pointer_at(view,VIEW_PARENT) && pointer_at(tail,VIEW_PARENT)==parent);
    void *behind=pointer_at(tail,VIEW_BEHIND);
    assert(behind);
    set_ptr(behind,VIEW_FRONT,view);
    set_ptr(view,VIEW_BEHIND,behind);
    set_ptr(view,VIEW_FRONT,tail);
    set_ptr(tail,VIEW_BEHIND,view);
    set_ptr(view,VIEW_PARENT,parent);
}
static void stub_panel_remove(void *parent,void *view) {
    assert(pointer_at(view,VIEW_PARENT)==parent);
    void *front=pointer_at(view,VIEW_FRONT),*behind=pointer_at(view,VIEW_BEHIND);
    assert(front && behind);
    set_ptr(front,VIEW_BEHIND,behind);
    set_ptr(behind,VIEW_FRONT,front);
    set_ptr(view,VIEW_BEHIND,NULL);
    set_ptr(view,VIEW_FRONT,NULL);
    set_ptr(view,VIEW_PARENT,NULL);
}
static void stub_embedded(void *v,int32_t yes) {
    set_int(v,VIEW_FLAGS,FLAG_VISIBLE|(yes?FLAG_EMBEDDED:0));
}
static void stub_panel_text(void *object,void *text) {
    snprintf(views[view_index(object)].text,sizeof(views[0].text),"%s",(char *)text);
}
static void stub_touch_point(void *object,AcPoint point) {(void)object;(void)point;}
static void stub_touch_retarget(void *object,int32_t offset) {
    assert(views[view_index(object)].type==ew.touch_class && offset==20);
    ++retarget_calls;
}
static void stub_native_outline_changed(void *p,void *outline) {
    assert(p==fixture_pannel && outline==param_part(p,PARAM_OUTLINE));
    ++range_updates;
    range_count=int_at(p,PARAM_NATIVE_COUNT);
}
static void stub_attach_observer(AcSlot slot,void *outline,int32_t enable) {
    assert(!observer.method && outline==param_part(fixture_pannel,PARAM_OUTLINE) && !enable);
    observer=slot;
}
static void stub_detach_observer(AcSlot slot,void *outline) {
    assert(slot.object==observer.object && slot.method==observer.method);
    assert(outline==param_part(fixture_pannel,PARAM_OUTLINE));
    observer=(AcSlot){0};
}
/* Firmware-derived offsets, independent of the plugin's bindings. This fixture
   delivers callbacks; hit testing and scroll movement remain native. */
static void send_touch(ParamCard card,size_t slot_offset,AcPoint hit,AcPoint current,
                       int inside,int deflected) {
    unsigned char *touch=card.touch;
    memcpy(touch+0xf0,&hit,sizeof(hit));
    memcpy(touch+0xf8,&current,sizeof(current));
    touch[0x11a]=inside;
    touch[0x11b]=deflected;
    AcSlot slot;
    memcpy(&slot,touch+slot_offset,sizeof(slot));
    if(slot.method) {
        assert(slot.object==card.view);
        slot.method(slot.object,card.touch);
    }
}

static const uint32_t stock_idle=0xcc242424,stock_pressed=0xcc515151;
static void stub_round_color(void *view,uint32_t color) {set_int(view,0x3bc,color);}
static void stub_round_radius(void *view,int32_t radius) {set_int(view,0x3b8,radius);}
static void stub_text_align(void *view,uint32_t align) {set_int(view,0x4e0,align);}
static void stub_text_size(void *view,int32_t size) {set_int(view,0x4e4,size);}
static void stub_text_color(void *view,uint32_t color) {set_int(view,0x4e8,color);}
static void stub_text_gap(void *view,int32_t gap) {set_int(view,0x4f0,gap);}
static void layout_stock_card(void *card,int w,int h,int font) {
    /* Use stock firmware offsets; the plugin must read values, not assume preset colors or dimensions. */
    char *b=card;
    void *background=b+0x1d0,*title=b+0x5a8,*value=b+0xaa0;
    set_ptr(background,0x30,card);set_ptr(title,0x30,card);set_ptr(value,0x30,card);
    stub_panel_bounds(card,(AcRect){0,0,w,h});
    stub_panel_bounds(background,(AcRect){0,0,w,h});
    stub_round_radius(background,12);
    stub_panel_bounds(title,(AcRect){8,14,w-8,h/2});
    stub_panel_bounds(value,(AcRect){8,h/2,w-8,h-14});
    stub_text_align(title,0x12);stub_text_align(value,0x12);
    stub_text_size(title,font);stub_text_size(value,font+2);
    stub_text_gap(title,3);stub_text_gap(value,4);
    stub_text_color(title,0x99ffffff);stub_text_color(value,0xffffffff);
}
static void check_card_style(ParamCard card,int w,int h,int font) {
    assert(views[view_index(card.background)].type==param_ew.round_class);
    assert(views[view_index(card.title)].type==ew.adv_text_class);
    assert(views[view_index(card.value)].type==ew.adv_text_class);
    AcRect bg=bounds_of(card.background),title=bounds_of(card.title),value=bounds_of(card.value);
    assert(bg.x2==w && bg.y2==h && int_at(card.background,0x3b8)==12);
    assert(title.y1==14 && title.x2==w-8 && value.y1==h/2 && value.y2==h-14);
    assert(int_at(card.title,0x4e0)==0x12 && int_at(card.value,0x4e0)==0x12);
    assert(int_at(card.title,0x4e4)==font && int_at(card.value,0x4e4)==font+2);
    assert(int_at(card.title,0x4f0)==3 && int_at(card.value,0x4f0)==4);
    assert((uint32_t)int_at(card.title,0x4e8)==0x99ffffff && (uint32_t)int_at(card.value,0x4e8)==0xffffffff);
}

static void *fixture_front_context;
static uint32_t stub_param_ticks(void) {static uint32_t ticks;return ticks+=50;}
static void scan_param(int32_t *changed) {
    if(front_display)ml_ui_tick(&fixture_front_context,changed);
    else inspect_param(changed);
}

static void test_param_first_scan(int front,int video) {
    front_display=front;
    ew.group_class=&ew.group_class;ew.pannel_class=&ew.pannel_class;ew.dtbtn_class=&ew.dtbtn_class;
    ew.outline_class=&ew.outline_class;ew.param_tail_class=&ew.param_tail_class;
    ew.rectangle_class=&ew.rectangle_class;ew.text_class=&ew.text_class;ew.touch_class=&ew.touch_class;
    ew.new_object=stub_object;ew.cast=stub_cast;ew.next_view=stub_next;
    ew.lock=ew.unlock=stub_lock;ew.bounds=stub_panel_bounds;ew.add=stub_add;
    ew.add_behind=stub_insert_behind;ew.remove=stub_panel_remove;ew.embedded=stub_embedded;
    ew.attach_observer=stub_attach_observer;ew.detach_observer=stub_detach_observer;
    ew.param_native_outline_changed=stub_native_outline_changed;
    ew.adv_text_class=&ew.adv_text_class;
    param_ew.round_class=&param_ew.round_class;
    param_ew.idle=&stock_idle;param_ew.pressed=&stock_pressed;
    param_ew.round_bounds=stub_panel_bounds;param_ew.round_radius=stub_round_radius;
    param_ew.round_color=stub_round_color;param_ew.text_string=stub_panel_text;
    param_ew.text_align=stub_text_align;param_ew.text_color=stub_text_color;
    param_ew.text_size=stub_text_size;param_ew.text_gap=stub_text_gap;
    param_ew.ready=1;
    ew.touch_retarget=stub_touch_retarget;
    for(int i=0;i<4;i++)ew.touch_point[i]=stub_touch_point;
    ew.app_class=&ew.app_class;ew.wrapper_class=&ew.wrapper_class;
    void *root=stub_object(front?ew.app_class:ew.group_class,NULL);
    if(front) {
        fixture_front_context=stub_object(ew.wrapper_class,NULL);
        set_ptr(fixture_front_context,0x4b0,root);
        stub_panel_bounds(root,(AcRect){0,0,342,342});
        ew.ticks=stub_param_ticks;
        /* A front tick must not run rear synthetic commands. */
        atomic_store(&ml_status.command,4);
    } else root_object=root;
    void *p=fixture_pannel=stub_object(ew.pannel_class,NULL);
    stub_add(root,p,0);
    void *outline=param_part(p,PARAM_OUTLINE),*tail=param_part(p,PARAM_TAIL);
    set_ptr(outline,VIEW_PARENT,p);
    set_ptr(tail,VIEW_PARENT,p);
    set_ptr(outline,VIEW_FRONT,tail);
    set_ptr(tail,VIEW_BEHIND,outline);
    set_int(outline,VIEW_FLAGS,FLAG_OUTLINE);
    set_int(p,VIEW_FLAGS,FLAG_VISIBLE);
    normal_photo=1;
    ew.is_normal_photo=stub_normal_photo;
    observer=(AcSlot){p,stub_native_outline_changed};
    int32_t changed=0;
    scan_param(&changed);
    assert(!param_pannel && !changed);
    void *native[3];
    for(int i=0;i<3;i++) {
        native[i]=stub_object(ew.dtbtn_class,NULL);
        set_ptr(p,PARAM_NATIVE_BTNS+i*sizeof(void *),native[i]);
        stub_insert_behind(p,native[i],tail);
        stub_embedded(native[i],1);
        layout_stock_card(native[i],160,108,34);
    }
    set_int(p,PARAM_NATIVE_COUNT,3);
    scan_param(&changed); /* No daemon config: do not show placeholder settings. */
    assert(!param_pannel && !changed);
    atomic_store(&ml_status.enable_cfg,1);
    atomic_store(&ml_status.shoot_interval,10);
    atomic_store(&ml_status.param_config_ready,1);
    interval_ew.ready=parameter_ew.ready=1;
    if(video) {
        ew.is_normal_video=stub_normal_photo;
        ew.is_normal_photo=NULL;
        atomic_store(&ml_status.fps_ready,1);
        scan_param(&changed);
        refresh_param_toggle(&changed);
        assert(param_pannel==p && changed && param_mounted_count==1);
        assert(param_cards_in_order(p) && pointer_at(native[2],VIEW_FRONT)==param_fps_card.view);
        assert(!strcmp(views[view_index(param_fps_card.title)].text,"帧率模式"));
        assert(!strcmp(views[view_index(param_fps_card.value)].text,"分数帧率"));
        AcPoint at={40,60};
        atomic_store(&ml_status.fps_mode_request,-1);
        send_touch(param_fps_card,0xb0,at,at,1,0);
        assert(atomic_load(&ml_status.fps_mode_request)==1);
        atomic_store(&ml_status.integer_fps,1);
        scan_param(&changed);
        refresh_param_toggle(&changed);
        assert(!strcmp(views[view_index(param_fps_card.value)].text,"整数帧率"));
        send_touch(param_fps_card,0xb0,at,at,1,0);
        assert(atomic_load(&ml_status.fps_mode_request)==0);
        return;
    }
    normal_photo=0;
    scan_param(&changed);
    assert(!param_pannel && !changed);

    normal_photo=1;
    set_ptr((char *)native[2]+0xaa0,0x30,NULL);
    scan_param(&changed);
    assert(!param_pannel && !changed && observer.method==stub_native_outline_changed);
    set_ptr((char *)native[2]+0xaa0,0x30,native[2]);
    scan_param(&changed);
    assert(param_pannel==p && changed && atomic_load(&ml_status.param_visible));
    assert(observer.method==param_outline_changed && range_count==4 && int_at(p,PARAM_NATIVE_COUNT)==3);
    assert(retarget_calls==1 && param_cards_in_order(p));
    assert(pointer_at(native[2],VIEW_FRONT)==param_interval_card.view);
    assert(int_at(param_interval_card.view,VIEW_FLAGS)&FLAG_EMBEDDED);
    check_card_style(param_interval_card,160,108,34);
    assert(!strcmp(views[view_index(param_interval_card.title)].text,"间隔拍摄"));
    assert(!strcmp(views[view_index(param_interval_card.value)].text,"10 秒"));

    /* Native coordinates may move freely; an unchanged panel scan must not reset them. */
    void *interval=param_interval_card.view;
    stub_panel_bounds(interval,(AcRect){356,284,516,392});
    changed=0;
    scan_param(&changed);
    assert(!changed && bounds_of(interval).y1==284 && range_updates==1);

    /* A stock button rebuild inserts before the same anchor again. Repair order, not objects. */
    for(int i=0;i<3;i++)stub_panel_remove(p,native[i]);
    for(int i=0;i<3;i++) {
        stub_insert_behind(p,native[i],tail);
        layout_stock_card(native[i],272,116,38);
    }
    assert(!param_cards_in_order(p));
    scan_param(&changed);
    assert(changed && retarget_calls==1 && param_cards_in_order(p));
    assert(pointer_at(native[2],VIEW_FRONT)==interval && param_interval_card.view==interval);
    assert(bounds_of(interval).y1==284 && bounds_of(interval).x2==628);
    assert(range_count==4 && range_updates==2 && int_at(p,PARAM_NATIVE_COUNT)==3);
    check_card_style(param_interval_card,272,116,38);
    assert(pointer_at(p,0x1f0+2*sizeof(void *))==native[2] && views[view_index(interval)].type==ew.group_class);

    /* A typography-only update must not move the grid or replace either card. */
    layout_stock_card(native[2],272,116,32);
    changed=0;
    scan_param(&changed);
    assert(changed && range_updates==2 && param_interval_card.view==interval);
    check_card_style(param_interval_card,272,116,32);

    AcPoint origin={40,60};
    ParamCard cards[]={param_interval_card};
    for(size_t i=0;i<sizeof(cards)/sizeof(*cards);i++) {
        ParamCard card=cards[i];
        send_touch(card,0xc0,origin,origin,1,0); /* Initial contact on the card. */
        assert(atomic_load(&ml_status.param_clicks)==0 && "touch-down must not activate the card");
        assert(int_at(card.touch,0x108)==0x0f && ((unsigned char *)card.touch)[0x118]==1);
        assert((uint32_t)int_at(card.background,0x3bc)==stock_pressed);
        send_touch(card,0x80,origin,origin,0,0);
        assert((uint32_t)int_at(card.background,0x3bc)==stock_idle);
        send_touch(card,0x90,origin,origin,1,0);
        assert((uint32_t)int_at(card.background,0x3bc)==stock_pressed);

        /* Native transfer can send a cancelled release while still inside the card. */
        send_touch(card,0xb0,origin,origin,1,1);
        assert((uint32_t)int_at(card.background,0x3bc)==stock_idle);
        send_touch(card,0xb0,origin,(AcPoint){40,40},1,0); /* Upward drag. */
        send_touch(card,0xb0,origin,(AcPoint){40,80},1,0); /* Downward drag. */
        send_touch(card,0xb0,origin,origin,0,0);           /* Release outside. */
        assert(atomic_load(&ml_status.param_clicks)==0);
        assert(atomic_load(&ml_status.enable_request)==-1 && atomic_load(&ml_status.interval_request)==0);
    }
    send_touch(param_interval_card,0xc0,origin,origin,1,0);
    send_touch(param_interval_card,0xb0,origin,(AcPoint){41,59},1,0);
    assert(atomic_load(&ml_status.param_clicks)==1);
    assert(!atomic_load(&ml_status.interval_settings_request) && atomic_load(&ml_status.enable_request)==-1);
    if(front) {
        assert(atomic_load(&ml_status.root_ready) && atomic_load(&ml_status.root_width)==342);
        assert(!format_button && raw_gate_fd<0 && !capture_badge);
        assert(shutter_page==&shutter_page && !atomic_load(&ml_status.shutter_hooked));
        assert(atomic_load(&ml_status.command)==4 && !gesture.active);
    }
    atomic_store(&ml_status.shoot_interval,17);
    refresh_param_toggle(NULL);
    assert(!strcmp(views[view_index(param_interval_card.value)].text,"17 秒"));
    atomic_store(&ml_status.enable_cfg,0);
    refresh_param_toggle(NULL);
    assert(!strcmp(views[view_index(param_interval_card.value)].text,"关"));
    atomic_store(&ml_status.shoot_running,1);
    send_touch(param_interval_card,0xb0,origin,origin,1,0);
    assert(atomic_load(&ml_status.param_clicks)==1);
    atomic_store(&ml_status.shoot_running,0);

    normal_photo=0; /* Mode flipped before the next scan: old handlers must not act. */
    send_touch(param_interval_card,0xb0,origin,origin,1,0);
    assert(atomic_load(&ml_status.param_clicks)==1);
    changed=0;
    scan_param(&changed);
    assert(changed && !param_pannel && !atomic_load(&ml_status.param_visible));
    assert(!pointer_at(interval,VIEW_PARENT));
    assert(observer.method==stub_native_outline_changed && range_count==3);
    assert(pointer_at(native[2],VIEW_FRONT)==tail);

    normal_photo=1;
    scan_param(NULL);
    assert(atomic_load(&ml_status.param_visible));
    if(front)fixture_front_context=NULL;
    else set_int(p,VIEW_FLAGS,0);
    scan_param(NULL);
    if(front)assert(!atomic_load(&ml_status.root_ready) && !atomic_load(&ml_status.photo_mode));
    assert(!param_pannel && !atomic_load(&ml_status.param_visible));
    assert(observer.method==stub_native_outline_changed && int_at(p,PARAM_NATIVE_COUNT)==3);
}

/* This test pins the audited stock owner, command ID and embedded release slot
   independently of the constants used by the plugin. Only native rendering is stubbed. */
static unsigned char fixture_metadata[0x1200];
static int stock_format=2;
static void *stock_format_button;
static void *stub_meta(void *object,void *type) {(void)object;(void)type;return fixture_metadata;}
static void *stub_variant(void *resource) {(void)resource;return "RAW";}
static int32_t stub_format_int(void *option) {assert(option==fixture_metadata+0xf68);return stock_format;}
static int32_t stub_option_count(void *option) {assert(option==fixture_metadata+0xf68);return 2;}
static int32_t stub_option_value(void *option,int32_t idx) {assert(option==fixture_metadata+0xf68);return 2+idx;}
static void stub_format_label(void *view,void *text) {set_ptr(view,0x4b8,text);}
static void stub_format_update(void *button) {stub_format_label((char *)button+0xaa0,stock_format==2?"JPEG":"JPEG+RAW");}
static void stub_set_pressed(void *button,uint8_t state) {(void)button;assert(state==0);}
static void stub_format_release(void *button,void *sender) {
    assert(button==stock_format_button && sender==(char *)button+0x1038);
    assert(raw_gate_fd<0 && "stock format must not change while clearing is selected");
    int dir=raw_directory();
    assert(dir>=0 && raw_file_state(dir,"selected")==0);
    close(dir);
    ++native_presses;
    stock_format=stock_format==2?3:2;
    stub_format_update(button);
}
static ParamCard make_format_fixture(void) {
    ew.dtbtn_class=&ew.dtbtn_class;
    ew.cast=stub_cast;ew.lock=ew.unlock=stub_lock;
    ew.is_normal_photo=stub_normal_photo;
    format_ew.ready=1;
    parameter_ew.ready=1;
    parameter_ew.auto_object=stub_meta;format_ew.variant_string=stub_variant;
    format_ew.get_int=stub_format_int;format_ew.count=stub_option_count;format_ew.value=stub_option_value;
    format_ew.release=stub_format_release;parameter_ew.update=stub_format_update;
    format_ew.pressed=stub_set_pressed;parameter_ew.label=stub_format_label;
    void *p=fixture_pannel=stub_object(&fixture_pannel,NULL);
    void *b=stock_format_button=stub_object(ew.dtbtn_class,NULL);
    void *unrelated=stub_object(ew.dtbtn_class,NULL);
    set_ptr(b,0x30,p);set_int(b,0x40,1);
    set_ptr(unrelated,0x30,p);set_int(unrelated,0x40,1);
    set_ptr(p,0x1f0,unrelated);set_ptr(p,0x1f8,b);set_int(p,0x2468,2);set_int(p,0x40,1);
    set_int(fixture_metadata+0xf68,0x60,703);
    set_ptr(b,0x170,fixture_metadata+0xf68);
    AcSlot release={b,stub_format_release};
    ParamCard native={.view=b,.touch=(char *)b+0x1038};
    memcpy((char *)native.touch+0xb0,&release,sizeof(release));
    stub_format_update(b);
    normal_photo=1;
    return native;
}

static int mock_compactor(void) {
    const char *dir=getenv("RAW_TEST_DIR");
    static char preference[256];
    assert(dir && strlen(dir)<200);
    raw_gate_dir=dir;
    snprintf(preference,sizeof(preference),"%s/preference",dir);
    raw_preference_path=preference;
    int view=raw_directory();
    assert(view>=0 && !raw_compactor_online(view));
    int compactor=open(dir,O_RDONLY|O_DIRECTORY);
    assert(compactor>=0 && flock(compactor,LOCK_EX|LOCK_NB)==0 && raw_compactor_online(view));
    close(view);
    return compactor;
}

static void test_raw_format_cycle(void) {
    int compactor=mock_compactor();
    ParamCard native=make_format_fixture();
    void *p=fixture_pannel,*b=native.view;
    char path[256];
    snprintf(path,sizeof(path),"%s/selected",raw_gate_dir);
    assert(access(path,F_OK)!=0);
    inspect_photo_format(p,1,NULL);
    assert(format_button==b && raw_gate_fd<0);
    AcPoint at={10,10};
    send_touch(native,0xb0,at,at,1,0);
    assert(stock_format==3 && native_presses==1 && raw_gate_fd<0 && access(path,F_OK)!=0);
    send_touch(native,0xb0,at,at,1,1);
    send_touch(native,0xb0,at,(AcPoint){10,30},1,0);
    assert(raw_gate_fd<0 && native_presses==1);
    set_int(b,0x1110,1);
    send_touch(native,0xb0,at,at,1,0);
    assert(raw_gate_fd<0 && native_presses==1);
    set_int(b,0x1110,0);
    send_touch(native,0xb0,at,at,1,0);
    assert(stock_format==3 && native_presses==1 && raw_gate_fd>=0);
    assert(!strcmp(pointer_at(b,0xaa0+0x4b8),"RAW"));
    int gate=open(path,O_RDONLY);
    assert(gate>=0 && flock(gate,LOCK_SH|LOCK_NB)!=0);
    /* Closing/reopening the panel must not change the user's selection. */
    inspect_photo_format(p,0,NULL);
    assert(!format_button && raw_gate_fd>=0);
    inspect_photo_format(p,1,NULL);
    assert(format_button==b && !strcmp(pointer_at(b,0xaa0+0x4b8),"RAW"));
    send_touch(native,0xb0,at,at,1,0);
    assert(stock_format==2 && native_presses==2 && raw_gate_fd<0 && access(path,F_OK)!=0);
    assert(flock(gate,LOCK_SH|LOCK_NB)==0);
    close(gate);
    assert(!strcmp(pointer_at(b,0xaa0+0x4b8),"JPEG"));
    send_touch(native,0xb0,at,at,1,0);
    send_touch(native,0xb0,at,at,1,0);
    assert(raw_gate_fd>=0 && stock_format==3);
    assert(raw_preference_saved());
    normal_photo=0;
    inspect_photo_format(p,0,NULL);
    assert(!format_button && raw_gate_fd<0 && access(path,F_OK)!=0);
    assert(!strcmp(pointer_at(b,0xaa0+0x4b8),"JPEG+RAW"));
    AcSlot release;
    memcpy(&release,(char *)native.touch+0xb0,sizeof(release));
    assert(release.method==stub_format_release);
    assert(raw_preference_saved());
    close(compactor);
    int dir=raw_directory();
    assert(dir>=0 && !raw_compactor_online(dir));
    close(dir);
    /* After the GUI restart, hold off until the native format and watcher are
       both ready. Restoring the lease must not require an open format card. */
    close(raw_rear_lease);raw_rear_lease=-1;
    normal_photo=1;
    inspect_photo_format(p,0,NULL);
    assert(raw_gate_fd<0 && raw_preference_saved());
    compactor=mock_compactor();
    stock_format=2;
    inspect_photo_format(p,0,NULL);
    assert(raw_gate_fd<0 && raw_preference_saved());
    stock_format=3;
    inspect_photo_format(p,0,NULL);
    assert(raw_gate_fd>=0 && !format_button);
    inspect_photo_format(p,1,NULL);
    assert(!strcmp(pointer_at(b,0xaa0+0x4b8),"RAW"));
    send_touch(native,0xb0,at,at,1,0);
    assert(!raw_preference_saved() && raw_gate_fd<0 && stock_format==2);
    close(compactor);
}

static void scan_format(void) {inspect_photo_format(fixture_pannel,1,NULL);}
static void tap_format(ParamCard card) {
    AcPoint at={20,20};
    send_touch(card,0xb0,at,at,1,0);
}
static const char *format_text(ParamCard card) {return pointer_at(card.view,0xaa0+0x4b8);}

static void test_native_photo_format_cycle(int front) {
    static const char *const labels[]={"JPEG","HEIC","RAW","JPEG+RAW","HEIC+RAW"};
    const int stock[]={2,2,3,3,3};
    const int heif[]={0,1,0,0,2};
    int compactor=mock_compactor();
    stock_format=2;
    front_display=front;
    ParamCard card=make_format_fixture();
    int dir=raw_directory();
    assert(dir>=0);
    int peer=front?raw_control_lock(dir,".rear-shared"):-1;
    assert(!front || peer>=0);
    atomic_store(&ml_status.native_heif_ready,1);
    atomic_store(&ml_status.param_config_ready,1);
    atomic_store(&ml_status.photo_format_target,-1);
    atomic_store(&ml_status.photo_format_request,-1);
    for(int selection=0;selection<5;selection++) {
        stock_format=stock[selection];
        stub_format_update(card.view);
        atomic_store(&ml_status.native_heif,heif[selection]);
        if(selection==2)assert(arm_raw_format(dir) && remember_raw_format());
        scan_format();
        assert(!strcmp(format_text(card),labels[selection]));
        atomic_store(&ml_status.photo_format_request,-1);
        tap_format(card);
        assert(atomic_load(&ml_status.photo_format_request)==(selection+1)%5);
        if(selection==1) {
            /* The RAW carrier arrives before the successful selection and
               before the shared lease can be installed on the rear display. */
            assert(!strcmp(format_text(card),"RAW"));
            stock_format=3;
            photo_format_update(card.view);
            assert(!strcmp(format_text(card),"RAW"));
            atomic_store(&ml_status.photo_format_target,2);
            atomic_store(&ml_status.photo_format_request,-1);
            photo_format_update(card.view);
            assert(!strcmp(format_text(card),"RAW"));
            void *unrelated=pointer_at(fixture_pannel,PARAM_NATIVE_BTNS);
            photo_format_update(unrelated);
            assert(!strcmp(pointer_at(unrelated,DTBTN_VALUE+ADV_TEXT_FORMAT_STRING),"JPEG+RAW"));
            atomic_store(&ml_status.photo_format_target,-1);
        }
        atomic_store(&ml_status.photo_format_request,-1);
        if(selection==2) {
            disarm_raw_format();
            assert(forget_raw_preference());
        }
    }
    atomic_store(&ml_status.native_heif_busy,1);
    atomic_store(&ml_status.photo_format_request,-1);
    tap_format(card);
    assert(atomic_load(&ml_status.photo_format_request)==-1 && !native_presses);
    if(peer>=0)close(peer);
    close(dir);
    close(compactor);
}

static void exchange_display(int request,int reply,char action) {
    char ack=0;
    assert(write(request,&action,1)==1 && read(reply,&ack,1)==1 && ack==action);
}

static void test_shared_raw(void) {
    stock_format=3;
    int compactor=mock_compactor();
    ParamCard card=make_format_fixture();
    int dir=raw_directory(), to_front[2],to_rear[2];
    assert(dir>=0 && pipe(to_front)==0 && pipe(to_rear)==0);
    pid_t pid=fork();
    assert(pid>=0);
    if(pid==0) {
        close(to_front[1]);close(to_rear[0]);close(compactor);
        front_display=1;
        char action;
        while(read(to_front[0],&action,1)==1) {
            if(action=='i') {
                scan_format();
                assert(!format_button && !strcmp(format_text(card),"JPEG+RAW"));
            } else if(action=='a') {
                scan_format();tap_format(card);
                assert(raw_gate_fd>=0 && stock_format==3 && !strcmp(format_text(card),"RAW"));
            } else if(action=='c') {
                /* Rear revoked; a tap on our still-drawn RAW cannot re-arm. */
                tap_format(card);
                assert(raw_gate_fd<0 && raw_file_state(dir,"selected")==0 && !format_shows_raw);
                assert(!strcmp(format_text(card),"JPEG+RAW") && !native_presses);
            } else if(action=='d') {
                scan_format();
                assert(raw_gate_fd<0 && !strcmp(format_text(card),"RAW"));
                AcPoint at={20,20};
                send_touch(card,0xb0,at,(AcPoint){20,42},1,0);
                assert(raw_file_state(dir,"selected")==1 && !native_presses);
                tap_format(card);
                assert(stock_format==2 && raw_file_state(dir,"selected")==0 && native_presses==1);
            } else if(action=='p') {
                /* Simulate the stock option notification before a fresh front RAW tap. */
                stock_format=3;stub_format_update(card.view);
                scan_format();tap_format(card);
                assert(raw_gate_fd>=0 && raw_file_state(dir,"selected")==1);
            } else if(action=='l') {
                scan_format();
                assert(!format_button && raw_gate_fd<0 && raw_file_state(dir,"selected")==0);
            } else assert(0 && "unknown peer action");
            assert(write(to_rear[1],&action,1)==1);
        }
        _exit(0);
    }
    close(to_front[0]);close(to_rear[1]);
    exchange_display(to_front[1],to_rear[0],'i');
    scan_format();
    assert(raw_rear_lease>=0);
    exchange_display(to_front[1],to_rear[0],'a');
    scan_format();
    assert(!strcmp(format_text(card),"RAW") && raw_gate_fd<0 && raw_preference_saved());
    int guard=raw_control_lock(dir,".ui-transition");
    assert(guard>=0);
    tap_format(card);  /* A competing transition must not call the native release. */
    assert(raw_file_state(dir,"selected")==1 && !native_presses);
    close(guard);
    tap_format(card);
    assert(raw_file_state(dir,"selected")==0 && stock_format==2 && native_presses==1 && !raw_preference_saved());
    exchange_display(to_front[1],to_rear[0],'c');
    tap_format(card);tap_format(card);
    assert(raw_gate_fd>=0 && stock_format==3);
    exchange_display(to_front[1],to_rear[0],'d');
    /* Before stock notification from front arrives, restore the native label and
       stop owning the inode. RAW must not survive on a cached display. */
    scan_format();
    assert(raw_gate_fd<0 && !format_shows_raw && !strcmp(format_text(card),"JPEG+RAW"));
    assert(!raw_preference_saved());
    exchange_display(to_front[1],to_rear[0],'p');
    close(raw_rear_lease);raw_rear_lease=-1;
    exchange_display(to_front[1],to_rear[0],'l');
    close(to_front[1]);close(to_rear[0]);
    int status=0;
    assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
    close(dir);close(compactor);
}

static void test_front_badge(void) {
    front_display=1;
    ew.group_class=&ew.group_class;ew.app_class=&ew.app_class;
    ew.liveview_class=&ew.liveview_class;ew.pannel_class=&ew.pannel_class;
    ew.front_page_class=&ew.front_page_class;ew.front_param_icon_class=&ew.front_param_icon_class;
    ew.cast=stub_cast;ew.next_view=stub_next;ew.ticks=stub_param_ticks;
    ew.is_normal_photo=stub_normal_photo;
    ew.new_object=stub_object;ew.lock=ew.unlock=stub_lock;ew.bounds=stub_panel_bounds;
    ew.add=stub_add;ew.remove=stub_remove;
    use_ev_text_stubs();
    void *root=fixture_front_context=stub_object(ew.app_class,NULL);
    void *liveview=stub_object(ew.liveview_class,NULL),*page=stub_object(ew.front_page_class,NULL);
    void *icon=stub_object(ew.front_param_icon_class,NULL);
    stub_panel_bounds(root,(AcRect){0,0,342,342});
    stub_panel_bounds(liveview,(AcRect){0,0,342,342});
    stub_panel_bounds(page,(AcRect){-12,-8,434,416});
    stub_panel_bounds(icon,(AcRect){382,188,430,236});
    set_int(liveview,VIEW_FLAGS,FLAG_VISIBLE);
    set_int(page,VIEW_FLAGS,FLAG_VISIBLE);
    stub_add(root,liveview,0);
    stub_add(liveview,page,0);
    normal_photo=1;
    atomic_store(&ml_status.enable_cfg,1);
    atomic_store(&ml_status.shoot_interval,20);
    scan_param(NULL);
    assert(!capture_badge);
    atomic_store(&ml_status.param_config_ready,1);
    scan_param(NULL);
    assert(!capture_badge_layer); /* Wait for the actual stock parameter icon. */
    stub_add(page,icon,0);
    scan_param(NULL);
    assert(capture_badge_layer==page && !strcmp(label,"间隔：20 秒"));
    AcRect badge=bounds_of(capture_badge);
    assert(objects_created==5); /* Root, layer, page, icon and one stock text. */
    assert_native_ev_style();
    assert(badge.x1==206 && badge.x2==430 && badge.y1==242 && badge.y2==286);
    void *original_badge=capture_badge;
    stub_panel_bounds(icon,(AcRect){124,70,172,118});
    int32_t changed=0;
    scan_param(&changed);
    badge=bounds_of(capture_badge);
    assert(changed && capture_badge==original_badge && capture_badge_layer==page && !badge_removals);
    assert(badge.x1==6 && badge.x2==172 && badge.y1==124 && badge.y2==168);
    assert(ev_style.layouts==2); /* Native foreground and shadow reflow at new width. */
    stub_panel_bounds(icon,(AcRect){124,360,172,408});
    scan_param(NULL);
    assert(!capture_badge_layer); /* No room below; don't overlap the button. */
    stub_panel_bounds(icon,(AcRect){124,70,172,118});
    scan_param(NULL);
    assert(capture_badge_layer==page);
    atomic_store(&ml_status.shoot_running,1);
    atomic_store(&ml_status.shoot_next_us,now_us()+18500000);
    scan_param(NULL);
    assert(!strcmp(label,"19s/20 秒"));
    atomic_store(&ml_status.shoot_next_us,now_us()-500000);
    scan_param(NULL);
    assert(!strcmp(label,"拍摄中/20 秒"));
    void *p=fixture_pannel=stub_object(ew.pannel_class,NULL);
    stub_add(root,p,0);
    set_int(p,VIEW_FLAGS,FLAG_VISIBLE);
    scan_param(NULL);
    assert(!capture_badge_layer && atomic_load(&ml_status.photo_mode));
    set_int(p,VIEW_FLAGS,0);
    scan_param(NULL);
    assert(capture_badge_layer==page);
    normal_photo=0;
    scan_param(NULL);
    assert(!capture_badge_layer);
    normal_photo=1;
    scan_param(NULL);
    assert(capture_badge_layer==page);
    fixture_front_context=NULL;
    scan_param(NULL);
    assert(!capture_badge_layer && !atomic_load(&ml_status.root_ready));
}

static _Alignas(8) unsigned char interval_test_page[0x3400],interval_test_menu[0x100];

static void *interval_menu_fixture(void *autoobject,void *type) {
    (void)autoobject;(void)type;
    return interval_test_menu;
}
static int interval_count_fixture(void *model) {assert(model==interval_test_menu);return 3;}
static int interval_value_fixture(void *model,int selected) {
    assert(model==interval_test_menu);
    assert(selected==1 || selected==2);
    return selected==2?20:1;
}
static void interval_confirm_fixture(void *page,void *sender) {
    (void)sender;
    assert(page==interval_test_page);
    assert(!strcmp(label,"20 秒") && "card must show the confirmed draft before returning");
    set_ptr(interval_test_menu,MENU_SUBPAGE,NULL);
    native_presses++;
}

static void test_interval_confirmation(void) {
    parameter_ew.auto_object=interval_menu_fixture;
    interval_ew.count=interval_count_fixture;
    interval_ew.value=interval_value_fixture;
    interval_ew.confirm=interval_confirm_fixture;
    ew.is_normal_photo=stub_normal_photo;
    normal_photo=1;
    atomic_store(&ml_status.param_config_ready,1);
    atomic_store(&ml_status.shoot_interval,10);
    param_interval_card.value=&label_color;
    refresh_param_interval(NULL);
    assert(!strcmp(label,"关"));
    set_ptr(interval_test_page,INTERVAL_LEFT_MODEL,interval_test_menu);
    set_ptr(interval_test_page,INTERVAL_RIGHT_MODEL,interval_test_menu);
    set_int(interval_test_page+INTERVAL_LEFT_WHEEL,INTERVAL_WHEEL_SELECTED,2);
    set_int(interval_test_page+INTERVAL_RIGHT_WHEEL,INTERVAL_WHEEL_SELECTED,1);
    interval_test_page[INTERVAL_SWITCH+INTERVAL_SWITCH_SELECTED]=1;
    /* Closing from stock navigation discards the staged row and switch. */
    interval_settings_confirm(interval_test_page,NULL);
    assert(!atomic_load(&ml_status.interval_settings_request) && !native_presses);
    set_ptr(interval_test_menu,MENU_SUBPAGE,interval_test_page);
    normal_photo=0;
    interval_settings_confirm(interval_test_page,NULL);
    assert(!atomic_load(&ml_status.interval_settings_request) && !native_presses);
    normal_photo=1;
    interval_settings_confirm(interval_test_page,NULL);
    assert(atomic_load(&ml_status.interval_settings_request)==83 && native_presses==1);
    assert(!atomic_load(&ml_status.enable_cfg) && atomic_load(&ml_status.shoot_interval)==10);

    /* Worker publishes the authoritative values before clearing the request. */
    atomic_store(&ml_status.shoot_interval,20);
    atomic_store(&ml_status.enable_cfg,1);
    atomic_store(&ml_status.interval_power_cfg,1);
    atomic_store(&ml_status.interval_settings_request,0);
    int32_t changed=0;
    refresh_param_interval(&changed);
    assert(!changed && !strcmp(label,"20 秒"));

    /* Rejection leaves the authoritative values unchanged. */
    atomic_store(&ml_status.interval_settings_request,82);
    refresh_param_interval(NULL);
    assert(!strcmp(label,"关"));
    atomic_store(&ml_status.interval_settings_request,0);
    refresh_param_interval(NULL);
    assert(!strcmp(label,"20 秒"));
}

static uint8_t initial_switch_opacity[2];
static int initial_switch_layouts;
static void *inherited_switch_model;

static void record_switch_opacity(void *view,int32_t opacity) {
    unsigned char *toggle=interval_test_page+INTERVAL_SWITCH;
    if(view==toggle+INTERVAL_SWITCH_LEFT_TEXT)initial_switch_opacity[0]=opacity;
    else {
        assert(view==toggle+INTERVAL_SWITCH_RIGHT_TEXT);
        initial_switch_opacity[1]=opacity;
    }
}

static void detach_switch_model(void *view,void *model) {
    assert(view==interval_test_page+INTERVAL_SWITCH && !model);
    inherited_switch_model=model;
}

static void detach_switch_observer(void *observer,EwIntRef outlet) {
    assert(observer==interval_test_page+INTERVAL_SWITCH+INTERVAL_SWITCH_OBSERVER);
    assert(!outlet.object && !outlet.get && !outlet.set);
}

static void check_initial_switch_layout(void *view) {
    unsigned char *toggle=view;
    int enabled=toggle[INTERVAL_SWITCH_SELECTED];
    assert(!inherited_switch_model);
    assert(initial_switch_opacity[0]==(enabled?153:255));
    assert(initial_switch_opacity[1]==(enabled?255:153));
    initial_switch_layouts++;
}

static void test_interval_reopen(void) {
    void *menu=interval_test_menu,*parent=interval_test_page;
    ew.cast=stub_color_cast;
    set_ptr(parent,VIEW_PARENT,menu);
    set_int(parent,VIEW_FLAGS,FLAG_VISIBLE);
    set_ptr(menu,MENU_SUBPAGE,parent);
    assert(interval_parent_current(menu,parent));
    set_ptr(menu,MENU_SUBPAGE,NULL);  /* Stock return reinstates the visible page. */
    assert(interval_parent_current(menu,parent));
    set_ptr(menu,MENU_SUBPAGE,menu);
    assert(!interval_parent_current(menu,parent));
    set_ptr(menu,MENU_SUBPAGE,NULL);
    set_int(parent,VIEW_FLAGS,0);
    assert(!interval_parent_current(menu,parent));

    interval_ew.text_opacity=record_switch_opacity;
    interval_ew.switch_layout=check_initial_switch_layout;
    interval_ew.switch_option=detach_switch_model;
    interval_ew.observer_outlet=detach_switch_observer;
    inherited_switch_model=parent;
    unsigned char *toggle=interval_test_page+INTERVAL_SWITCH;
    initialize_interval_switch(toggle,1);
    assert(toggle[INTERVAL_SWITCH_SELECTED]==1 && initial_switch_layouts==1);
    initialize_interval_switch(toggle,0);
    assert(toggle[INTERVAL_SWITCH_SELECTED]==0 && initial_switch_layouts==2);
}

static void stub_gauge_visible(void *part,int visible) {
    set_int(part,VIEW_FLAGS,visible?FLAG_VISIBLE:0);
}
static void stub_gauge_point(void *part,AcPoint point) {(void)part;assert(point.x>0 && point.y>0);}
static float stub_sensor(void *hw) {(void)hw;return 45.0f;}
static int stub_warning(void *hw) {(void)hw;return 0;}

static void test_thermal_gauge(void) {
    assert(channel_load("4200\n",10,630)==44);
    assert(channel_load("60000",100,950)==50);
    assert(channel_load("55000",100,850)==50);
    assert(channel_load("500",1,750)==50);
    assert(channel_load("6300",10,630)==100);
    assert(channel_load("-1000",10,630)==0);
    assert(channel_load("-40960",100,950)==-1);
    assert(channel_load("junk",100,950)==-1 && channel_load("4100?",10,630)==-1);
    uint64_t sample=(UINT64_C(100)<<32)|41;
    assert(displayed_heat(sample,102,0,0)==40);
    assert(displayed_heat(sample,102,510,0)==50);
    assert(displayed_heat(sample,102,0,1)==100);
    assert(displayed_heat(sample,102,0,2)==100);
    assert(displayed_heat(sample,105,0,0)==-1);
    assert(displayed_heat(UINT64_C(100)<<32,100,400,0)==-1);
    assert(displayed_heat(UINT64_C(100)<<32,100,790,0)==100);
    ew.group_class=&ew.group_class;ew.text_class=&ew.text_class;
    ew.lock=ew.unlock=stub_lock;ew.bounds=stub_bounds;ew.new_object=stub_object;
    ew.add=stub_add;ew.remove=stub_remove;ew.group_visible=stub_gauge_visible;
    ew.text_alignment=stub_text_align;ew.text_color=stub_text_color;
    ew.text_string=stub_text;ew.text_font=stub_text;ew.load_resource=stub_meta;
    heat_ew.bounds=stub_bounds;heat_ew.radius=stub_round_radius;heat_ew.color=stub_round_color;
    heat_ew.line=&heat_ew.line;heat_ew.point1=heat_ew.point2=stub_gauge_point;
    heat_ew.line_width=stub_text_size;heat_ew.line_color=stub_text_color;
    heat_ew.round=&heat_ew.round;heat_ew.sensor=stub_sensor;heat_ew.warning=stub_warning;
    parameter_ew.auto_object=stub_meta;heat_ew.ready=1;
    void *layer=stub_object(ew.group_class,NULL);
    stub_bounds(layer,(AcRect){0,0,712,400});
    set_int(layer,VIEW_FLAGS,FLAG_VISIBLE);
    atomic_store(&heat_sample,((uint64_t)heat_seconds()<<32)|51);
    int32_t changed=0;
    update_thermal_gauge(layer,&changed);
    assert(changed && gauge.host==layer && !strcmp(label,"50"));
    AcRect r=bounds_of(gauge.fill);
    assert(r.x2-r.x1==35);
    void *first=gauge.group;
    changed=0;
    update_thermal_gauge(layer,&changed);
    assert(!changed && gauge.group==first);
    stub_bounds(layer,(AcRect){0,0,400,712});
    update_thermal_gauge(layer,&changed);
    assert(changed && bounds_of(first).x2==384);
    set_int(layer,VIEW_FLAGS,0);
    update_thermal_gauge(layer,&changed);
    assert(!gauge.host && !pointer_at(first,VIEW_PARENT));
    update_thermal_gauge(NULL,NULL);
    assert(badge_removals==1);
}

static int received_index;
static void encoding_stock_load(void *page,void *list) {
    assert((char *)page+SETTINGS_LIST==list);
    received_index=int_at(list,LIST_INDEX);
}

static void test_encoding_menu(void) {
    _Alignas(8) unsigned char page[0x2900]={0};
    void *list=page+SETTINGS_LIST;
    ew.native_load=encoding_stock_load;
    settings=page;
    for(int count=29;count<=32;count+=3) {
        int total=count+EXTRA_ROWS,next=0;
        memcpy((char *)list+LIST_COUNT,&total,sizeof(total));
        for(int i=0;i<total;i++) {
            if(i>=QUALITY_ROW && i<QUALITY_ROW+EXTRA_ROWS) {assert(factory_index(i)==-1);continue;}
            received_index=-1;
            memcpy((char *)list+LIST_INDEX,&i,sizeof(i));
            load_settings(page,list);
            assert(received_index==next++);
            assert(int_at(list,LIST_INDEX)==i);
        }
        assert(next==count);
    }
    assert(!strcmp(encoding_label(0,4),"Max"));
    assert(!strcmp(encoding_label(0,3),"Extra High"));
    assert(!strcmp(encoding_label(1,0),"关"));
    assert(!strcmp(encoding_label(2,1),"开"));
    assert(!strcmp(encoding_label(3,0),"关"));
    assert(EXTRA_ROWS==4 && QUALITY_ROW+EXTRA_ROWS-1==RECORD+14);
    assert(!strcmp(encoding_label(EXTRA_ROWS,0),""));
}

int main(int argc,char **argv) {
    assert(argc==2);
    param_ew.text_string=stub_text;
    param_ew.text_color=stub_color;
    shutter_page=&shutter_page;
    ew.native_snapshot=native_press;
    ew.new_string=stub_string;
    ew.text_string=stub_text;
    ew.text_color=stub_color;
    atomic_store(&ml_status.enable_request,-1);
    atomic_store(&ml_status.photo_hdr_request,-1);

    if(!strcmp(argv[1],"thermal-gauge"))test_thermal_gauge();
    else if(!strcmp(argv[1],"encoding-menu"))test_encoding_menu();
    else if(!strcmp(argv[1],"raw-format"))test_raw_format_cycle();
    else if(!strcmp(argv[1],"photo-format"))test_native_photo_format_cycle(0);
    else if(!strcmp(argv[1],"front-photo-format"))test_native_photo_format_cycle(1);
    else if(!strcmp(argv[1],"dlog-selection")) {test_dlog_selection();test_preview_choices();}
    else if(!strcmp(argv[1],"dlog-row-recycling"))test_dlog_row_recycling();
    else if(!strcmp(argv[1],"dlog-carrier-refresh"))test_dlog_carrier_refresh();
    else if(!strcmp(argv[1],"dlog-fast-confirm"))test_dlog_fast_confirm();
    else if(!strcmp(argv[1],"shared-raw"))test_shared_raw();
    else if(!strcmp(argv[1],"front-badge"))test_front_badge();
    else if(!strcmp(argv[1],"interval-reopen"))test_interval_reopen();
    else if(!strcmp(argv[1],"live-start-status")) {
        param_pannel=&param_pannel;
        param_live_card.value=&label_color;
        atomic_store(&ml_status.live_enabled,1);
        refresh_param_toggle(NULL);
        assert(!strcmp(label,"准备中"));
        atomic_store(&ml_status.live_failed,1);
        refresh_param_toggle(NULL);
        assert(!strcmp(label,"失败"));
        atomic_store(&ml_status.live_failed,0);
        atomic_store(&ml_status.live_warm,1);
        refresh_param_toggle(NULL);
        assert(!strcmp(label,"开"));
        atomic_store(&ml_status.burst_blocked,1);
        refresh_param_toggle(NULL);
        assert(!strcmp(label,"不可用") && label_color==0xff9a9a9a);
        atomic_store(&ml_status.burst_blocked,0);
        refresh_param_toggle(NULL);
        assert(!strcmp(label,"开"));
    }
    else if(!strcmp(argv[1],"running-tap")) {
        atomic_store(&ml_status.param_config_ready,1);
        ew.is_normal_photo=stub_normal_photo;
        normal_photo=1;
        atomic_store(&ml_status.shoot_running,1);
        assert(!interval_settings_editable());
        atomic_store(&ml_status.shoot_running,0);
        atomic_store(&ml_status.shoot_busy,1);
        assert(!interval_settings_editable());
    } else if(!strcmp(argv[1],"shutter")) {
        ew.is_normal_photo=stub_normal_photo;
        normal_photo=1;
        /* Idle/off still passes through; running/off must stop. */
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==1 && atomic_load(&ml_status.start_request)==0);
        atomic_store(&ml_status.shoot_running,1);
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==1 && atomic_load(&ml_status.start_request)==ML_STOP);
        atomic_store(&ml_status.shoot_busy,0);
        atomic_store(&ml_status.start_request,0);
        atomic_store(&ml_status.shoot_running,0);
        atomic_store(&ml_status.enable_cfg,1);
        normal_photo=0;
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==2 && atomic_load(&ml_status.start_request)==0);
        normal_photo=1;
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==2 && atomic_load(&ml_status.start_request)==ML_START_SHUTTER);
    } else if(!strcmp(argv[1],"idle-tap")) {
        test_interval_confirmation();
    } else if(!strcmp(argv[1],"capture-badge")) {
        test_capture_badge();
    } else if(!strcmp(argv[1],"param-first-scan")) {
        test_param_first_scan(0,0);
    } else if(!strcmp(argv[1],"front-param")) {
        test_param_first_scan(1,0);
    } else if(!strcmp(argv[1],"fps-card")) {
        test_param_first_scan(0,1);
    } else if(!strcmp(argv[1],"front-fps-card")) {
        test_param_first_scan(1,1);
    } else {
        assert(0 && "unknown test case");
    }
    puts(argv[1]);
}
