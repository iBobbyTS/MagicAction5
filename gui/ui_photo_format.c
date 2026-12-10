/* Native Photo format card and the RAW compactor lease. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Optional on top of the verified rear-GUI ABI; a missing symbol leaves stock Format intact. */
static struct {
    void *raw_label;
    void *(*variant_string)(void *);
    int32_t (*get_int)(void *),(*count)(void *),(*value)(void *,int32_t);
    void (*release)(void *,void *);
    void (*pressed)(void *,uint8_t);
    int ready;
} format_ew;
/* Photo PRO Format is a stock cycle, not a popup. Keep its option model and only
   interpose on the one confirmed release slot: JPEG → JPEG+RAW → RAW → JPEG.
   The third position is display/policy only; no unsupported enum reaches DJI. */
enum {
    PHOTO_FORMAT_OPTION=0xf68,
    FORMAT_TOUCH=0x1038, FORMAT_BLOCKED=0x1110, FORMAT_DISABLED=0x1153,
    FORMAT_BEHAVIOR=0x1218, FORMAT_UPDATE_VMT=0xf0, PHOTO_FORMAT_CMD=703,
    FORMAT_JPEG=2, FORMAT_JPEG_RAW=3
};
static const char *raw_gate_dir="/run/magicaction5-gui/raw-format";
static const char *raw_preference_path="/data/magicaction5/raw.selected";
static int raw_gate_fd=-1,raw_rear_lease=-1,format_shows_raw,raw_rear_was_native;
static void *format_button,*format_panel;
static void *overlay_text;
static const int photo_format_overlays[]={4,2,1,5,3};

static int pending_photo_format(void) {
    int shared=atomic_load(&ml_status.photo_format_target);
    return shared>=0?shared:atomic_load(&ml_status.photo_format_request);
}

static int plain_heif_carrier(int format) {
    /* HDR obtains one internal RAW even when the user only saves HEIC. */
    return format==FORMAT_JPEG || (format==FORMAT_JPEG_RAW &&
        (atomic_load(&ml_status.photo_hdr) || atomic_load(&ml_status.photo_hdr_request)==1));
}

static void paint_photo_format(int selected,int32_t *changed);

static void photo_format_update(void *button) {
    parameter_ew.update(button);
    if(button!=format_button)return;
    /* The stock observer invalidates the card on a carrier change. Repaint
       before returning to the renderer even if our next scan is not due. */
    int overlay=format_shows_raw;
    int pending=pending_photo_format();
    if(atomic_load(&ml_status.native_heif_ready) && pending>=0 && pending<5)
        overlay=photo_format_overlays[pending];
    if(overlay)paint_photo_format(overlay,NULL);
}

static void prepare_photo_format_update(void) {
    /* The front and rear executable fingerprints have already been verified.
       The two Embedded Wizard class tables use the same UpdateViewState slot. */
    long page_size=sysconf(_SC_PAGESIZE);
    if(!ew.dtbtn_class || page_size<=0)return;
    void (**slot)(void *)=(void (**)(void *))((char *)ew.dtbtn_class+FORMAT_UPDATE_VMT);
    if(*slot!=parameter_ew.update)return;
    uintptr_t address=(uintptr_t)slot;
    void *page=(void *)(address-address%(uintptr_t)page_size);
    if(mprotect(page,(size_t)page_size,PROT_READ|PROT_WRITE))return;
    *slot=photo_format_update;
    if(mprotect(page,(size_t)page_size,PROT_READ)) {
        *slot=parameter_ew.update;
        (void)mprotect(page,(size_t)page_size,PROT_READ);
    }
}

void prepare_photo_format(void) {
#define FORMAT_SYMBOL(field,name) do {void *p=dlsym(RTLD_DEFAULT,name); if(!p)return; memcpy(&format_ew.field,&p,sizeof(p));} while(0)
    FORMAT_SYMBOL(variant_string,"EwGetVariantOfString");
    FORMAT_SYMBOL(raw_label,"Stringssid_image_photo_format_raw");
    FORMAT_SYMBOL(get_int,"DjiDataBaseItem__GetInt");
    FORMAT_SYMBOL(count,"DjiDataBaseItem__GetOptionNum");
    FORMAT_SYMBOL(value,"DjiDataBaseItem__GetOptionInt");
    FORMAT_SYMBOL(release,"ImageSettingDynamicTextBtn_OnRelease");
    FORMAT_SYMBOL(pressed,"ImageSettingDynamicTextBtn_OnSetPressed");
#undef FORMAT_SYMBOL
    format_ew.ready=parameter_ew.ready;
    if(format_ew.ready)prepare_photo_format_update();
}
static void *photo_format_option(void) {
    if(!format_ew.ready)return NULL;
    void *metadata=parameter_ew.auto_object(parameter_ew.metadata_auto,parameter_ew.metadata_class);
    return metadata?(char *)metadata+PHOTO_FORMAT_OPTION:NULL;
}
static int supported_format(void *option) {
    return option && int_at(option,OPTION_COMMAND)==PHOTO_FORMAT_CMD && format_ew.count(option)==2
        && format_ew.value(option,0)==FORMAT_JPEG && format_ew.value(option,1)==FORMAT_JPEG_RAW;
}
/* The compactor still uses only the locked, empty selected inode.  UI writers
   serialize changes separately so either screen can revoke the other owner. */
static int raw_directory(void) {
    int dir=open(raw_gate_dir,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir>=0) {
        struct stat st;
        if(!fstat(dir,&st) && st.st_uid==geteuid() && (st.st_mode&0777)==0700)return dir;
        close(dir);
    }
    return -1;
}
static int raw_marker_valid(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid==geteuid() && (st->st_mode&0777)==0600 && !st->st_size;
}
static int same_raw_file(int dir,const char *name,int fd) {
    struct stat st,current;
    return !fstat(fd,&st) && raw_marker_valid(&st)
        && !fstatat(dir,name,&current,AT_SYMLINK_NOFOLLOW)
        && st.st_dev==current.st_dev && st.st_ino==current.st_ino;
}
static int raw_preference_saved(void) {
    struct stat st;
    return !lstat(raw_preference_path,&st) && raw_marker_valid(&st);
}
static int remember_raw_format(void) {
    if(raw_preference_saved())return 1;
    int fd=open(raw_preference_path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return 0;
    int synced=fsync(fd)==0;
    close(fd);
    if(!synced)(void)unlink(raw_preference_path);
    return synced;
}
static int forget_raw_preference(void) {
    return !unlink(raw_preference_path) || errno==ENOENT;
}
static int raw_control_lock(int dir,const char *name) {
    int fd=openat(dir,name,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    if(fd>=0) {
        if(!flock(fd,LOCK_EX|LOCK_NB) && same_raw_file(dir,name,fd))return fd;
        close(fd);
    }
    return -1;
}
static int raw_file_state(int dir,const char *name) {
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return errno==ENOENT?0:-1;
    int locked=flock(fd,LOCK_SH|LOCK_NB);
    int busy=locked<0 && errno==EWOULDBLOCK;
    int state=same_raw_file(dir,name,fd)?(busy?1:(locked<0?-1:0)):-1;
    close(fd);
    return state;
}
static int raw_compactor_online(int dir) {
    /* Compactor holds the directory exclusively while the watch is registered. */
    /* Reopen: probing must not hold a shared lock on a caller-owned fd. */
    int fd=openat(dir,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    int ready=flock(fd,LOCK_SH|LOCK_NB)<0 && errno==EWOULDBLOCK;
    close(fd);
    return ready;
}
static int raw_peer_ready(int dir) {
    if(!front_display) {
        if(raw_rear_lease<0)raw_rear_lease=raw_control_lock(dir,".rear-shared");
        return 1; /* Rear continues to work with a stock or unmodified front. */
    }
    return raw_file_state(dir,".rear-shared")==1;
}
static void forget_raw_owner(void) {
    if(raw_gate_fd>=0)close(raw_gate_fd);
    raw_gate_fd=-1;
}
static int arm_raw_format(int dir) {
    char stage[256];
    int n=snprintf(stage,sizeof(stage),"%s/.selected.XXXXXX",raw_gate_dir);
    if(n<0 || (size_t)n>=sizeof(stage))return 0;
    int fd=mkstemp(stage);
    if(fd<0)return 0;
    if(fcntl(fd,F_SETFD,FD_CLOEXEC) || flock(fd,LOCK_EX|LOCK_NB)
       || renameat(AT_FDCWD,stage,dir,"selected")) {
        (void)unlink(stage);
        close(fd);
        return 0;
    }
    raw_gate_fd=fd;
    return 1;
}
void disarm_raw_format(void) {
    if(raw_gate_fd<0)return;
    int dir=raw_directory();
    if(dir>=0) {
        int guard=raw_control_lock(dir,".ui-transition");
        if(guard>=0) {
            if(same_raw_file(dir,"selected",raw_gate_fd))(void)unlinkat(dir,"selected",0);
            close(guard);
        }
        close(dir);
    }
    /* Even if unlink or the mutex fails, releasing the owner invalidates the gate. */
    forget_raw_owner();
}
static void paint_photo_format(int selected,int32_t *changed) {
    if(!format_button)return;
    if(selected) {
        void *view=(char *)format_button+DTBTN_VALUE;
        void *before=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        if(selected==format_shows_raw && overlay_text && before==overlay_text)return;
        static const char *labels[]={NULL,NULL,"HEIC","HEIC+RAW","JPEG","JPEG+RAW"};
        void *text=selected==1?format_ew.variant_string(format_ew.raw_label):string(labels[selected]);
        if(!text)return;
        parameter_ew.label(view,text);
        format_shows_raw=selected;
        overlay_text=pointer_at(view,ADV_TEXT_FORMAT_STRING);
        if(changed && before!=overlay_text)*changed=1;
    } else if(format_shows_raw) {
        parameter_ew.update(format_button);
        format_shows_raw=0;
        overlay_text=NULL;
        if(changed)*changed=1;
    }
}
static void photo_format_release(void *self,void *sender) {
    if(self!=format_button || !self)return;
    const char *button=self;
    void *option=photo_format_option();
    if(!is_normal_photo() || pointer_at(self,VIEW_PARENT)!=format_panel
       || pointer_at(self,DTBTN_CHOICE)!=option || !supported_format(option) || int_at(self,FORMAT_BEHAVIOR)) {
        disarm_raw_format();
        paint_photo_format(0,NULL);
        format_ew.release(self,sender);
        return;
    }
    if(sender!=button+FORMAT_TOUCH || !touch_tap(sender)
       || !(int_at(self,VIEW_FLAGS)&FLAG_VISIBLE) || !(int_at(format_panel,VIEW_FLAGS)&FLAG_VISIBLE)
       || int_at(self,FORMAT_BLOCKED) || button[FORMAT_DISABLED]
       || atomic_load(&ml_status.shoot_busy) || atomic_load(&ml_status.shoot_running)
       || atomic_load(&ml_status.bracket_enabled)) {
        format_ew.pressed(self,0);
        return;
    }
    int dir=raw_directory();
    if(dir<0) {
        disarm_raw_format();
        paint_photo_format(0,NULL);
        format_ew.release(self,sender);
        return;
    }
    int guard=raw_control_lock(dir,".ui-transition");
    int native_release=0;
    if(guard>=0) {
        int state=raw_file_state(dir,"selected"), format=format_ew.get_int(option);
        if(atomic_load(&ml_status.native_heif_ready) && atomic_load(&ml_status.param_config_ready)) {
            int current;
            int heif=atomic_load(&ml_status.native_heif);
            if(heif==1 && plain_heif_carrier(format)) current=1;
            else if(heif==2 && format==FORMAT_JPEG_RAW) current=4;
            else if(format==FORMAT_JPEG && state==0) current=0;
            else current=(state==1 || raw_preference_saved())?2:3;
            if(!atomic_load(&ml_status.native_heif_busy) && pending_photo_format()<0
               && atomic_load(&ml_status.photo_hdr_request)<0) {
                int next=(current+1)%5;
                ml_request_photo_format(next);
                paint_photo_format(photo_format_overlays[next],NULL);
            }
            close(guard);
            close(dir);
            format_ew.pressed(self,0);
            return;
        }
        if(raw_gate_fd>=0 && !same_raw_file(dir,"selected",raw_gate_fd))forget_raw_owner();
        if(state==1) {
            /* Revoke first, even when this screen didn't create the gate. */
            if(forget_raw_preference() && !unlinkat(dir,"selected",0)) {
                forget_raw_owner();
                paint_photo_format(0,NULL);
                native_release=(format==FORMAT_JPEG_RAW);
            }
        } else if(state==0 && !format_shows_raw) {
            if(format==FORMAT_JPEG_RAW && raw_peer_ready(dir) && raw_compactor_online(dir)
               && format_ew.variant_string(format_ew.raw_label) && arm_raw_format(dir)) {
                if(remember_raw_format())paint_photo_format(1,NULL);
                else {
                    (void)unlinkat(dir,"selected",0);
                    forget_raw_owner();
                }
            } else native_release=forget_raw_preference();
        } else if(state==0)paint_photo_format(0,NULL); /* A tap on a stale RAW label cannot re-arm. */
        if(native_release)format_ew.release(self,sender);
        close(guard);
    }
    close(dir);
    if(!native_release)format_ew.pressed(self,0);
}
void unhook_format_button(void) {
    if(!format_button)return;
    void *slot_address=(char *)format_button+FORMAT_TOUCH+TOUCH_RELEASE_SLOT;
    AcSlot slot;
    memcpy(&slot,slot_address,sizeof(slot));
    if(slot.object==format_button && slot.method==photo_format_release) {
        slot.method=format_ew.release;
        memcpy(slot_address,&slot,sizeof(slot));
    }
    paint_photo_format(0,NULL);
    ew.unlock(format_button);
    format_button=format_panel=NULL;
}
void inspect_photo_format(void *p,int visible,int32_t *changed) {
    if(!format_ew.ready)return;
    int photo=visible || is_normal_photo();
    void *option=photo?photo_format_option():NULL,*candidate=NULL;
    int supported=supported_format(option);
    int raw_native=supported && format_ew.get_int(option)==FORMAT_JPEG_RAW;
    int dir=-1, shared=0, selected=-1;
    int restore=!front_display && raw_native && raw_preference_saved();
    if(visible || raw_gate_fd>=0 || (!front_display && (raw_rear_lease<0 || raw_rear_was_native || restore))) {
        dir=raw_directory();
        if(dir>=0) {
            shared=raw_peer_ready(dir);
            if(raw_gate_fd>=0 && !same_raw_file(dir,"selected",raw_gate_fd))forget_raw_owner();
            if(shared)selected=raw_file_state(dir,"selected");
            /* The saved choice is separate from the compactor's live lease.
               The rear owns recovery, even when nobody opens the format card. */
            if(!front_display && (((!raw_native || !raw_preference_saved()) && selected==1) || (restore && selected==0))) {
                int guard=raw_control_lock(dir,".ui-transition");
                if(guard>=0) {
                    selected=raw_file_state(dir,"selected");
                    if((!raw_native || !raw_preference_saved()) && selected==1 && !unlinkat(dir,"selected",0)) {
                        forget_raw_owner();
                        selected=0;
                    } else if(restore && selected==0 && raw_preference_saved() && raw_compactor_online(dir)
                              && !atomic_load(&ml_status.shoot_busy) && !atomic_load(&ml_status.shoot_running)
                              && arm_raw_format(dir))selected=1;
                    close(guard);
                }
            }
            close(dir);
        }
    }
    if(!front_display && (raw_native || selected==0))raw_rear_was_native=raw_native;
    if(!visible && !format_button && raw_gate_fd<0)return;
    if(raw_gate_fd>=0 && (!shared || !raw_native)) {
        disarm_raw_format();
        selected=0;
    }
    if(visible && supported && (!front_display || shared)) {
        int fits=int_at(p,PARAM_NATIVE_COUNT);
        for(int i=0;i<fits && i<16;i++) {
            void *b=pointer_at(p,PARAM_NATIVE_BTNS+i*sizeof(void *));
            if(!b || !ew.cast(b,ew.dtbtn_class) || pointer_at(b,VIEW_PARENT)!=p
               || pointer_at(b,DTBTN_CHOICE)!=option || int_at(b,FORMAT_BEHAVIOR))continue;
            candidate=b;
            break;
        }
    }
    if(candidate!=format_button || (candidate && p!=format_panel))unhook_format_button();
    if(candidate && !format_button) {
        void *slot_address=(char *)candidate+FORMAT_TOUCH+TOUCH_RELEASE_SLOT;
        AcSlot slot;
        memcpy(&slot,slot_address,sizeof(slot));
        if(slot.object==candidate && slot.method==format_ew.release) {
            ew.lock(candidate);
            format_button=candidate;format_panel=p;
            slot.method=photo_format_release;
            memcpy(slot_address,&slot,sizeof(slot));
        }
    }
    int heif=atomic_load(&ml_status.native_heif);
    int overlay=selected==1 && raw_native;
    if(atomic_load(&ml_status.native_heif_ready) && supported) {
        if(heif==1 && plain_heif_carrier(format_ew.get_int(option)))overlay=2;
        if(heif==2 && raw_native)overlay=3;
        int pending=pending_photo_format();
        if(pending>=0 && pending<5)overlay=photo_format_overlays[pending];
    }
    paint_photo_format(overlay,changed);
}
