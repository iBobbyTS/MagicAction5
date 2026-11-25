/* Exercise the real parameter and shutter callbacks with EW rendering stubs. */
#include "../gui/ui.c"
#include <assert.h>

MlStatus ml_status;
char ml_ui_debug[65536];
_Atomic int ml_ui_debug_ready;
const int ml_intervals[]={5,10,20};
const int ml_interval_count=3;
void ml_request_enable(int enabled) {atomic_store(&ml_status.enable_request,enabled);}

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

static char badge_objects[6][VIEW_PARENT+sizeof(void *)];
static int objects_created,badge_removals;
static void *stub_object(void *type,void *autoobject) {
    (void)type;(void)autoobject;
    assert(objects_created<6);
    return &badge_objects[objects_created++];
}
static void stub_lock(void *object) {(void)object;}
static void stub_bounds(void *object,AcRect rect) {(void)object;(void)rect;}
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
static void *stub_resource(void *resource,void *type) {(void)type;return resource;}
static void stub_font(void *object,void *font) {(void)object;(void)font;}
static uint8_t normal_photo;
static uint8_t stub_normal_photo(void *self) {(void)self;return normal_photo;}

static void test_capture_badge(void) {
    char liveview[VIEW_BOUNDS+sizeof(AcRect)]={0};
    AcRect bounds={0,0,712,400};
    memcpy(liveview+VIEW_BOUNDS,&bounds,sizeof(bounds));
    ew.new_object=stub_object;
    ew.lock=ew.unlock=stub_lock;
    ew.bounds=stub_bounds;
    ew.add=stub_add;
    ew.remove=stub_remove;
    ew.rectangle_color=ew.text_alignment=stub_color;
    ew.load_resource=stub_resource;
    ew.text_font=stub_font;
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
    void *original_badge=capture_badge,*original_text=capture_badge_text;
    changed=0;
    update_capture_badge(liveview,&changed);
    assert(!changed);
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
    assert(capture_badge==original_badge && capture_badge_text==original_text);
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
    assert(capture_badge==original_badge && capture_badge_text==original_text);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==3);
    /* Switching modes can reuse the same native liveview object. */
    normal_photo=0;
    changed=0;
    update_capture_badge(liveview,&changed);
    assert(changed && !pointer_at(original_badge,VIEW_PARENT));
    assert(atomic_load(&ml_status.enable_cfg)==1);
    normal_photo=1;
    update_capture_badge(liveview,NULL);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==3);
    assert(!strcmp(label,"间隔：1 分"));
    atomic_store(&ml_status.shoot_running,1);
    normal_photo=0;
    update_capture_badge(liveview,NULL);
    assert(!pointer_at(original_badge,VIEW_PARENT) && atomic_load(&ml_status.shoot_running)==1);
    normal_photo=1;
    update_capture_badge(liveview,NULL);
    assert(pointer_at(original_badge,VIEW_PARENT)==liveview && objects_created==3);
    assert(!strcmp(label,"拍摄中/1 分"));
}

int main(int argc,char **argv) {
    assert(argc==2);
    param_btn=&param_btn;
    param_value_text=&param_value_text;
    shutter_page=&shutter_page;
    original_snapshot=(AcSlot){shutter_page,native_press};
    ew.new_string=stub_string;
    ew.text_string=stub_text;
    ew.text_color=stub_color;
    atomic_store(&ml_status.enable_request,-1);

    if(!strcmp(argv[1],"running-tap")) {
        atomic_store(&ml_status.enable_cfg,1);
        atomic_store(&ml_status.shoot_running,1);
        param_show_state(param_display_state());
        param_slot(param_btn,NULL);
        assert(!strcmp(label,"拍摄中"));
        assert(label_color==0xff9a9a9a);
        assert(atomic_load(&ml_status.enable_request)==-1);
        atomic_store(&ml_status.shoot_running,0);
        atomic_store(&ml_status.shoot_busy,1);
        param_slot(param_btn,NULL);
        assert(atomic_load(&ml_status.enable_request)==-1);
        atomic_store(&ml_status.shoot_busy,0);
        param_show_state(param_display_state());
        assert(!strcmp(label,"开"));
    } else if(!strcmp(argv[1],"shutter")) {
        /* Idle/off still passes through; running/off must stop. */
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==1 && atomic_load(&ml_status.start_request)==0);
        atomic_store(&ml_status.shoot_running,1);
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==1 && atomic_load(&ml_status.start_request)==2);
        atomic_store(&ml_status.shoot_busy,0);
        atomic_store(&ml_status.start_request,0);
        atomic_store(&ml_status.shoot_running,0);
        atomic_store(&ml_status.enable_cfg,1);
        snapshot_hook(shutter_page,NULL);
        assert(native_presses==1 && atomic_load(&ml_status.start_request)==1);
    } else if(!strcmp(argv[1],"idle-tap")) {
        param_show_state(param_display_state());
        assert(!strcmp(label,"关"));
        param_slot(param_btn,NULL);
        assert(atomic_load(&ml_status.enable_request)==1 && !strcmp(label,"关"));
        atomic_store(&ml_status.enable_cfg,1);
        param_show_state(param_display_state());
        assert(!strcmp(label,"开"));
        param_slot(param_btn,NULL);
        assert(atomic_load(&ml_status.enable_request)==0 && !strcmp(label,"开"));
        atomic_store(&ml_status.enable_cfg,0);
        param_show_state(param_display_state());
        assert(!strcmp(label,"关"));
    } else if(!strcmp(argv[1],"capture-badge")) {
        test_capture_badge();
    } else {
        assert(0 && "unknown test case");
    }
    puts(argv[1]);
}
