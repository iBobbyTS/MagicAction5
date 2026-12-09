/* Redirect the physical shutter action on the EW thread in the fingerprinted GUI. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <string.h>
#include <time.h>

typedef int32_t (*GetInt)(void *);
typedef void (*SetInt)(void *,int32_t);
typedef struct {void *object;GetInt get;SetInt set;} IntRef;
_Static_assert(sizeof(IntRef)==24,"EW reference ABI");

static void *record_owner;
static SetInt stock_shoot;
static uint64_t last_trigger;

static void shooting(void *camera,int32_t value) {
    if(camera!=record_owner || value!=1 || !atomic_load(&ml_status.bracket_enabled)
       || !atomic_load(&ml_status.param_config_ready) || !is_normal_photo()) {
        stock_shoot(camera,value);
        return;
    }
    if(atomic_load(&ml_status.bracket_running))return;
    /* Read the current native selection before claiming the shutter. The UI
     * status snapshot may still reflect the previous burst setting. */
    if(!ml_single_photo_selected()) {
        stock_shoot(camera,value);
        return;
    }
    struct timespec now;
    if(!clock_gettime(CLOCK_MONOTONIC,&now)) {
        uint64_t timestamp=(uint64_t)now.tv_sec*1000000+(uint64_t)now.tv_nsec/1000;
        if(last_trigger && timestamp-last_trigger<1500000)return;
        if(ml_trigger_bracket(timestamp)) {
            last_trigger=timestamp;
            return;
        }
    }
    stock_shoot(camera,value);
}

void ml_prepare_bracket(void) {
    static int checked;
    if(checked || !atomic_load(&ml_status.root_ready))return;
    checked=1;

    void *(*get_auto)(void *,void *)=dlsym(RTLD_DEFAULT,"EwGetAutoObject");
    void *camera_var=dlsym(RTLD_DEFAULT,"ArchwaygCamera");
    void *camera_class=dlsym(RTLD_DEFAULT,"__vmt_ArchwayCamera");
    void *record_var=dlsym(RTLD_DEFAULT,"DeviceRecordgRecord");
    void *record_class=dlsym(RTLD_DEFAULT,"__vmt_DeviceRecordRecord");
    GetInt getter=dlsym(RTLD_DEFAULT,"DeviceRecordRecord_OnGetAction");
    SetInt setter=dlsym(RTLD_DEFAULT,"DeviceRecordRecord_OnSetAction");
    if(!get_auto || !camera_var || !camera_class || !record_var || !record_class
       || !getter || !setter)return;
    void *camera=get_auto(camera_var,camera_class);
    void *record=get_auto(record_var,record_class);
    if(!camera || !record || !ew.cast(camera,camera_class) || !ew.cast(record,record_class))return;

    /* ArchwayCamera action at +0x48. Its base class stores the integer AcRef at +0x38. */
    unsigned char *outlet=(unsigned char *)camera+0x48+0x38;
    IntRef original;
    memcpy(&original,outlet,sizeof(original));
    if(original.object!=record || original.get!=getter || original.set!=setter)return;
    record_owner=record;
    stock_shoot=setter;
    SetInt hook=shooting;
    memcpy(outlet+offsetof(IntRef,set),&hook,sizeof(hook));
    atomic_store(&ml_status.bracket_hooked,1);
}
