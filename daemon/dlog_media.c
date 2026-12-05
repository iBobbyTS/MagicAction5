/* Use independent output buffers while holding native input in the pad callback. */
#define _GNU_SOURCE
#include "dlog_transform.h"
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

extern uint16_t dlog_hlg_knots[257];

struct meta {
    unsigned flags;
    void *info;
    void *buffer;
    unsigned video_flags;
    int format;
    int id;
    unsigned width,height,planes;
    size_t offset[4];
    int stride[4];
};
struct probe { unsigned type; unsigned long id; void *data; };
_Static_assert(offsetof(struct meta, offset)==48 && offsetof(struct meta, stride)==80,"Unexpected video meta layout");
_Static_assert(offsetof(struct probe, data)==16,"Unexpected pad probe layout");

enum { PAD_PROBE_BUFFER=1u << 4, PROBE_DROP=0, PROBE_OK=1, COPY_FLAGS=1, COPY_TIMES=2 };
struct pool_acquire { int format; uint64_t start,stop; unsigned flags; void *reserved[4]; };
struct api {
    unsigned long (*add_probe)(void *,unsigned,int (*)(void *,struct probe *,void *),void *,void (*)(void *));
    void *(*get_buffer)(struct probe *);
    void *(*get_pad)(void *,const char *);
    void (*object_unref)(void *);
    void (*buffer_unref)(void *);
    struct meta *(*get_meta)(void *);
    void *(*peek_memory)(void *,unsigned);
    unsigned (*n_memory)(void *);
    size_t (*memory_size)(void *,size_t *,size_t *);
    int (*is_fd_memory)(void *);
    int (*get_fd)(void *);
    int (*acquire)(void *,void **,struct pool_acquire *);
    int (*copy_into)(void *,void *,unsigned,size_t,size_t);
};
struct context {
    struct api api;
    struct dlog_transform *transform;
    void *pool;
    unsigned width,height,converted;
    int (*set_active)(void *,int);
};
struct frame_map {
    int fd;
    uint8_t *base;
    size_t size;
    unsigned intent;
    int synced;
    struct dlog_p010_frame frame;
};
static int dma_sync(int fd,unsigned flags) {
    uint64_t request=flags;
    return ioctl(fd,0x40086200UL,&request)==0;
}
static int close_map(struct frame_map *view) {
    int ok=!view->synced || dma_sync(view->fd,view->intent|4u);
    if(view->base && munmap(view->base,view->size)!=0)ok=0;
    return ok;
}
static int open_map(struct context *ctx,void *buffer,unsigned intent,struct frame_map *view) {
    struct api *a=&ctx->api;
    struct meta *v=a->get_meta(buffer);
    if(!v || v->buffer!=buffer || v->format!=62 || v->planes!=2 || v->width!=ctx->width || v->height!=ctx->height ||
       v->offset[0] || !v->offset[1] || v->stride[0]<=0 || v->stride[1]<=0 || a->n_memory(buffer)!=1)return 0;
    void *mem=a->peek_memory(buffer,0);
    if(!mem || !a->is_fd_memory(mem))return 0;
    size_t offset=0,capacity=0,used=a->memory_size(mem,&offset,&capacity);
    int fd=a->get_fd(mem);struct stat st;
    if(fd<3 || offset || v->offset[1]>=used || used>capacity || capacity>64u*1024u*1024u ||
       fstat(fd,&st) || st.st_size!=(off_t)capacity)return 0;
    struct pollfd ready={fd,intent==1 ? POLLIN : POLLOUT,0};
    if(poll(&ready,1,0)!=1 || !(ready.revents&ready.events) || (ready.revents&(POLLERR|POLLHUP|POLLNVAL)))return 0;
    int prot=PROT_READ | (intent==2 ? PROT_WRITE : 0);
    uint8_t *base=mmap(NULL,used,prot,MAP_SHARED,fd,0);
    if(base==MAP_FAILED)return 0;
    *view=(struct frame_map){fd,base,used,intent,0,{v->width,v->height,
        {base,v->offset[1],(size_t)v->stride[0]}, {base+v->offset[1],used-v->offset[1],(size_t)v->stride[1]}}};
    view->synced=dma_sync(fd,intent);
    return view->synced;
}
struct band { struct context *ctx; struct dlog_p010_frame *input,*output; unsigned begin,end; int ok; };
static void *run_band(void *arg) {
    struct band *b=arg;
    b->ok=dlog_transform_band(b->ctx->transform,b->input,b->output,b->begin,b->end);
    return NULL;
}
static int convert(struct context *ctx,struct dlog_p010_frame *input,struct dlog_p010_frame *output){
    pthread_t threads[3];struct band bands[4];unsigned launched=0;
    for(unsigned i=0;i<4;i++){
        bands[i]=(struct band){ctx,input,output,2*((ctx->height/2)*i/4),2*((ctx->height/2)*(i+1)/4),0};
        if(i==3){run_band(&bands[i]);break;}
        if(pthread_create(&threads[i],NULL,run_band,&bands[i]))break;
        launched++;
    }
    int ok=launched==3;
    for(unsigned i=0;i<launched;i++) {int rc=pthread_join(threads[i],NULL);ok=ok && !rc && bands[i].ok;}
    return ok && bands[3].ok;
}
static int observe_pad(void *pad,struct probe *info,void *arg) {
    (void)pad;struct context *ctx=arg;struct api *a=&ctx->api;
    extern int dlog_arm_enabled(void);
    extern _Atomic int dlog_live_profile_selected;
    if(!atomic_load(&dlog_live_profile_selected) || !dlog_arm_enabled())return PROBE_OK;
    void *in=a->get_buffer(info),*out=NULL;
    struct meta *m=in?a->get_meta(in):NULL;
    if(!m || m->format!=62 || m->width!=ctx->width || m->height!=ctx->height)return PROBE_OK;
    struct timespec begin,end;clock_gettime(CLOCK_MONOTONIC,&begin);
    struct frame_map seen={0},dest={0};
    struct pool_acquire nonblocking={.flags=2};
    int ok=in && info->data==in && a->acquire(ctx->pool,&out,&nonblocking)==0 && out &&
        open_map(ctx,in,1,&seen) && open_map(ctx,out,2,&dest) && convert(ctx,&seen.frame,&dest.frame);
    int output_closed=close_map(&dest),input_closed=close_map(&seen);
    if(ok && output_closed && input_closed && a->copy_into(out,in,COPY_FLAGS|COPY_TIMES,0,(size_t)-1)) {
        info->data=out;
        a->buffer_unref(in);
        ctx->converted++;
        if(ctx->converted<=2) {
            clock_gettime(CLOCK_MONOTONIC,&end);
            double ms=(end.tv_sec-begin.tv_sec)*1000.0+(end.tv_nsec-begin.tv_nsec)/1e6;
            fprintf(stderr,"magiclapse-dlog: main P010 frame %u transformed in %.2f ms\n",ctx->converted,ms);
        }
        return PROBE_OK;
    }
    if(out)a->buffer_unref(out);
    fputs("D-Log pad probe refused an unsuitable running buffer\n",stderr);
    return PROBE_DROP;
}
static void destroy(void *arg){
    struct context *ctx=arg;
    if(ctx){
        if(ctx->set_active){
            extern _Atomic int dlog_main_probe_ready;
            atomic_store(&dlog_main_probe_ready,0);
            ctx->set_active(ctx->pool,0);
            ctx->api.object_unref(ctx->pool);
        }
        dlog_transform_destroy(ctx->transform);free(ctx);
    }
}
int dlog_install_pad(void *source,void *pool,unsigned width,unsigned height,int (*deactivate)(void *,int)) {
    if(!source || !pool || width!=1920 || height!=1080)return 0;
    struct context *c=calloc(1,sizeof(*c));if(!c)return 0;
#define Gst "/usr/lib/libgstreamer-1.0.so.0"
#define Video "/usr/lib/libgstvideo-1.0.so.0"
#define Alloc "/usr/lib/libgstallocators-1.0.so.0"
#define LOAD(field,symbol,library) do { \
    void *obj=dlopen(library,RTLD_LAZY|RTLD_NOLOAD|RTLD_LOCAL); \
    if(!obj)goto unavailable; \
    *(void **)(&c->api.field)=dlsym(obj,#symbol);dlclose(obj); \
    if(!c->api.field)goto unavailable; \
} while(0)
    LOAD(add_probe,gst_pad_add_probe,Gst);LOAD(get_buffer,gst_pad_probe_info_get_buffer,Gst);
    LOAD(get_pad,gst_element_get_static_pad,Gst);LOAD(object_unref,gst_object_unref,Gst);
    LOAD(buffer_unref,gst_buffer_unref,Gst);LOAD(get_meta,gst_buffer_get_video_meta,Video);
    LOAD(peek_memory,gst_buffer_peek_memory,Gst);LOAD(n_memory,gst_buffer_n_memory,Gst);
    LOAD(memory_size,gst_memory_get_sizes,Gst);LOAD(is_fd_memory,gst_is_fd_memory,Alloc);
    LOAD(get_fd,gst_fd_memory_get_fd,Alloc);LOAD(acquire,gst_buffer_pool_acquire_buffer,Gst);
    LOAD(copy_into,gst_buffer_copy_into,Gst);
#undef LOAD
    c->width=width;c->height=height;c->pool=pool;c->transform=dlog_transform_create(dlog_hlg_knots);if(!c->transform)goto unavailable;
    void *pad=c->api.get_pad(source,"src");if(!pad)goto unavailable;
    c->set_active=deactivate;
    unsigned long id=c->api.add_probe(pad,PAD_PROBE_BUFFER,observe_pad,c,destroy);c->api.object_unref(pad);
    if(id)return 1;
    return 0;
 unavailable:
    destroy(c);return 0;
}

_Atomic int dlog_main_probe_ready;

static void *symbol(const char *lib,const char *name){
    void *object=dlopen(lib,RTLD_LAZY|RTLD_LOCAL|RTLD_NODELETE);
    void *result=object?dlsym(object,name):NULL;
    if(object)dlclose(object);
    return result;
}

static void configure_main_source(void *pipeline) {
    extern int dlog_arm_enabled(void);
    if(!dlog_arm_enabled())return;
    void *(*get_by_name)(void *,const char *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_bin_get_by_name");
    void (*unref)(void *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_object_unref");
    void *(*new_caps)(const char *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_caps_from_string");
    void (*unref_caps)(void *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_caps_unref");
    void *(*new_pool)(const char *)=symbol("/usr/lib/libgstqtivideobase.so","gst_image_buffer_pool_new");
    void *(*config)(void *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_buffer_pool_get_config");
    void (*params)(void *,void *,unsigned,unsigned,unsigned)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_buffer_pool_config_set_params");
    void (*add_opt)(void *,const char *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_buffer_pool_config_add_option");
    int (*set_config)(void *,void *)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_buffer_pool_set_config");
    int (*active)(void *,int)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_buffer_pool_set_active");
    if(!get_by_name || !unref || !new_caps || !unref_caps || !new_pool || !config || !params || !add_opt || !set_config || !active)return;
    void *source=get_by_name(pipeline,"main_yuv_src");if(!source)return;
    void *caps=new_caps("video/x-raw(memory:GBM),format=P010_10LE,width=1920,height=1080,framerate=30000/1001,colorimetry=2:3:0:0,compression=none");
    void *pool=caps?new_pool("GstBufferPoolTypeGbmMemory"):NULL;
    void *settings=pool?config(pool):NULL;
    if(settings){
        params(settings,caps,1920*1080*3,1,6);
        add_opt(settings,"GstBufferPoolOptionVideoMeta");
        if(set_config(pool,settings) && active(pool,1)){
            if(dlog_install_pad(source,pool,1920,1080,active)) {
                atomic_store(&dlog_main_probe_ready,1);
                pool=NULL;
                fputs("magiclapse-dlog: armed recorder processing attached\n",stderr);
            }else active(pool,0);
        }
    }
    if(pool)unref(pool);
    if(caps)unref_caps(caps);
    unref(source);
}

void *gst_parse_launch(const char *description,void **error) {
    void *(*stock)(const char *,void **)=symbol("/usr/lib/libgstreamer-1.0.so.0","gst_parse_launch");
    if(!stock)return NULL;
    void *pipeline=stock(description,error);
    static const char prefix[]="appsrc name=main_yuv_src ! queue name=main_enc_in_queue ! djicamc2venc name=main_encoder";
    if(pipeline && description && !strncmp(description,prefix,sizeof(prefix)-1))configure_main_source(pipeline);
    return pipeline;
}

extern int dlog_arm_enabled(void);
extern _Atomic int dlog_live_profile_selected;
extern _Atomic int dlog_main_probe_ready;

int duss_remux_init(void *handle,const void *parameters) {
    void *module=dlopen("/usr/lib/libduml_async_remux.so",RTLD_LAZY|RTLD_NOLOAD|RTLD_LOCAL);
    int (*stock)(void *,const void *)=module?dlsym(module,"duss_remux_init"):NULL;
    if(!stock){if(module)dlclose(module);return -1003;}
    const void *input=parameters;
    uint8_t *modified=NULL;
    Dl_info call={0};
    static const uint32_t hlg[]={9,16,9};
    static const uint32_t resolution[]={1920,1080};
    static const uint32_t dlog[]={2,2,1};
    if(parameters && dlog_arm_enabled() && atomic_load(&dlog_live_profile_selected) && atomic_load(&dlog_main_probe_ready) &&
       dladdr(__builtin_extract_return_addr(__builtin_return_address(0)),&call) &&
       call.dli_fname && !strcmp(call.dli_fname+(call.dli_fname[0]=='/'),"usr/lib/libdcam_mp4_stream_async_writer.so") &&
       (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0))-(uintptr_t)call.dli_fbase==0x44cc &&
       !memcmp((const uint8_t *)parameters+0x40,resolution,sizeof(resolution)) &&
       !memcmp((const uint8_t *)parameters+0x64,hlg,sizeof(hlg))) {
        /* platform_remux_info_init copies the entire parameter block synchronously. */
        modified=malloc(0x12cf0);
        if(!modified){dlclose(module);return -1003;}
        memcpy(modified,parameters,0x12cf0);
        memcpy(modified+0x64,dlog,sizeof(dlog));
        input=modified;
        fputs("magiclapse-dlog: main MP4 untagged primaries and transfer, 709 limited packing\n",stderr);
    }
    int result=stock(handle,input);free(modified);dlclose(module);return result;
}
