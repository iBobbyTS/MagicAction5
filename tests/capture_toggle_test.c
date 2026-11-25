/* Exercise the real parameter and shutter callbacks with EW rendering stubs. */
#include "../gui/ui.c"
#include <assert.h>

MlStatus ml_status;
char ml_ui_debug[65536];
_Atomic int ml_ui_debug_ready;
const int ml_intervals[]={5,10,20};
const int ml_interval_count=3;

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
    } else {
        assert(0 && "unknown test case");
    }
    puts(argv[1]);
}
