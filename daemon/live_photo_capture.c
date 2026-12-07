/* Observe the original still viewfinder. No pad is added to the camera graph. */
#define _GNU_SOURCE
#include "live_photo_capture.h"
#include "heif_native_capture.h"
#include "photo_burst_capture.h"
#include "live_photo_codec.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define STOCK "/usr/lib/libgst_frwk_base.so"
#define PHOTO_DISPLAY_CALLER 0xaf2c
#define START_GENERAL_KIB 850000U
#define LOW_GENERAL_KIB 685000U
#define STOP_GENERAL_KIB 620000U
#define SHUTTER_GAP_MIN_NS UINT64_C(150000000)
#define SHUTTER_GAP_MAX_NS UINT64_C(900000000)
#define DEFAULT_FRAME_NS UINT64_C(33333333)

static pthread_mutex_t control=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t trigger_lock=PTHREAD_MUTEX_INITIALIZER;
static struct ml_live_codec *encoder;
static struct ml_live_cache cache;
static struct ml_live_plan clip;
static struct ml_live_au previous={0};
static unsigned char pending_au[ML_LIVE_CACHE_MAX_AU_BYTES];
static FILE *spool;
static size_t spool_bytes;
static uint64_t removed_shutter_ns;
static void *prototype;
static void (*unref_sample)(void *);
static uint64_t still_pts,wall_ns;
static int request;
static _Atomic int streaming;
static _Atomic uint64_t last_sample_pts,last_sample_clock;
static _Atomic unsigned general_kib;
static _Atomic int enabled;
static int warmed;

#ifdef ML_LIVE_TRACE
static void trace(const char *format,...) {
    int fd=open(ML_LIVE_RECORD_DIR "/live.trace",O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return;
    va_list args;
    va_start(args,format);
    vdprintf(fd,format,args);
    va_end(args);
    close(fd);
}
#else
#define trace(...) ((void)0)
#endif

__attribute__((constructor))
static void publish_loaded(void) {
    char executable[128];
    ssize_t length=readlink("/proc/self/exe",executable,sizeof(executable)-1);
    if(length<1)return;
    executable[length]=0;
    /* The stock service runs helper programs with the inherited preload. */
    if(strcmp(executable,"/usr/bin/dji_camera3"))return;
    unlink(ML_LIVE_ACTIVE);
    int fd=open(ML_LIVE_PID,O_WRONLY|O_TRUNC|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return;
    dprintf(fd,"%ld\n",(long)getpid());
    close(fd);
}

static uint64_t clock_ns(clockid_t clock_id) {
    struct timespec now;
    if(clock_gettime(clock_id,&now))return 0;
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
}

static unsigned memory(void) {
    unsigned normal=0;
    FILE *f=fopen("/proc/meminfo","r");
    if(!f)return 0;
    char buf[128];
    while(fgets(buf,sizeof(buf),f)) {
        if(sscanf(buf,"MemAvailable: %u kB",&normal)==1)break;
    }
    fclose(f);
    return normal;
}

static int camera_temp(void) {
    int temperature=0;
    FILE *f=fopen("/sys/class/thermal/thermal_zone60/temp","r");
    if(f) {
        if(fscanf(f,"%d",&temperature)!=1)temperature=0;
        fclose(f);
    }
    return temperature;
}

static void spool_close(int success) {
    if(!spool)return;
    int ok=fflush(spool)==0;
    if(fclose(spool))ok=0;
    spool=NULL;
    int published=success && ok && link(ML_LIVE_PART,ML_LIVE_READY)==0;
    trace("spool closed success=%d published=%d bytes=%zu\n",success,published,spool_bytes);
    (void)published;
    unlink(ML_LIVE_PART);
    memset(&clip,0,sizeof(clip));
    memset(&previous,0,sizeof(previous));
}

static int spool_unit(const struct ml_live_au *unit,uint64_t end) {
    struct ml_live_packet packet={
        .pts_ns=unit->pts_ns,.duration_ns=end-unit->pts_ns,
        .flags=unit->flags,.size=(uint32_t)unit->size,
    };
    if(end<=unit->pts_ns || unit->size>ML_LIVE_CACHE_MAX_AU_BYTES
       || spool_bytes+sizeof(packet)+unit->size>ML_LIVE_SPOOL_LIMIT)
        return -1;
    if(fwrite(&packet,sizeof(packet),1,spool)!=1 ||
       fwrite(unit->data,1,unit->size,spool)!=unit->size)return -1;
    spool_bytes+=sizeof(packet)+unit->size;
    return 0;
}

static void record_unit(const struct ml_live_au *unit) {
    if(previous.data && previous.pts_ns<clip.clip_end_ns) {
        uint64_t end=unit->pts_ns<clip.clip_end_ns?unit->pts_ns:clip.clip_end_ns;
        /* The borrowed AU is written before modifying its owning cache. */
        if(spool_unit(&previous,end)) {
            spool_close(0);
            return;
        }
    }
    if(unit->pts_ns>=clip.clip_end_ns) {
        spool_close(1);
        return;
    }
    previous=*unit;
}

static void open_clip(uint64_t incoming_pts) {
    if(pthread_mutex_trylock(&trigger_lock))return;
    if(!request || spool || access(ML_LIVE_READY,F_OK)==0) {
        pthread_mutex_unlock(&trigger_lock);
        return;
    }
    const struct ml_live_au *last=cache.count?ml_live_cache_at(&cache,cache.count-1):NULL;
    if(!last || incoming_pts<still_pts) {
        pthread_mutex_unlock(&trigger_lock);
        return;
    }
    uint64_t anchor=still_pts, wall=wall_ns;
    const struct ml_live_au *first=ml_live_cache_at(&cache,0);
    if(first->pts_ns>anchor) {
        /* No retained frame predates the shutter. Start with the first
         * decodable post-shutter frame and use the whole window for post-roll. */
        if(first->pts_ns-anchor>ML_LIVE_CACHE_MAX_GAP_NS) {
            request=0;
            pthread_mutex_unlock(&trigger_lock);
            return;
        }
        anchor=first->pts_ns;
    }
    request=0;
    pthread_mutex_unlock(&trigger_lock);
    if(ml_live_cache_plan(&cache,anchor,&clip)) {
        trace("plan failed anchor=%llu cache=%zu\n",(unsigned long long)anchor,cache.count);
        return;
    }
    int fd=open(ML_LIVE_PART,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {
        trace("spool open failed\n");
        return;
    }
    spool=fdopen(fd,"wb");
    if(!spool){close(fd);unlink(ML_LIVE_PART);return;}
    removed_shutter_ns=0;
    struct ml_live_header header={
        .marker="MLLIVE1",.decode_start_ns=clip.decode_start_ns,.clip_start_ns=clip.clip_start_ns,
        .clip_end_ns=clip.clip_end_ns,.still_time_ns=clip.still_time_ns,.capture_wall_ns=wall,
    };
    spool_bytes=sizeof(header);
    if(fwrite(&header,sizeof(header),1,spool)!=1) {
        spool_close(0);
        return;
    }
    size_t end=clip.first+clip.count;
    trace("spool opened frames=%zu still=%llu\n",clip.count,(unsigned long long)clip.still_time_ns);
    for(size_t i=clip.first;spool && i<end;i++)record_unit(ml_live_cache_at(&cache,i));
}

static void on_unit(void *unused,const uint8_t *bytes,size_t size,uint64_t pts,
                    uint64_t duration,unsigned flags) {
    (void)unused;
    if(!atomic_load(&enabled) || atomic_load(&general_kib)<STOP_GENERAL_KIB) {
        spool_close(0);
        return;
    }
    if(!spool && !(flags&ML_LIVE_AU_DISCONTINUITY))
        open_clip(pts);
    if(spool) {
        uint64_t adjusted=pts>=removed_shutter_ns?pts-removed_shutter_ns:0;
        uint64_t gap=adjusted>previous.pts_ns?adjusted-previous.pts_ns:0;
        uint64_t anchor=clip.clip_start_ns+clip.still_time_ns;
        int around_shutter=previous.pts_ns<=anchor+UINT64_C(120000000) && adjusted>=anchor;
        int shutter_gap=previous.data && !removed_shutter_ns && around_shutter &&
                        gap>=SHUTTER_GAP_MIN_NS && gap<=SHUTTER_GAP_MAX_NS;
        if(flags&ML_LIVE_AU_DISCONTINUITY ||
           (previous.data && (!gap || (gap>ML_LIVE_CACHE_MAX_GAP_NS && !shutter_gap)))) {
            trace("encoder discontinuity flags=%u gap=%llu\n",flags,
                  (unsigned long long)(pts-previous.pts_ns));
            spool_close(0);
        } else {
            if(shutter_gap) {
                uint64_t cadence=previous.duration_ns;
                if(!cadence || cadence>UINT64_C(100000000))cadence=DEFAULT_FRAME_NS;
                uint64_t resume=previous.pts_ns+cadence;
                if(resume<anchor)resume=anchor;
                if(resume<adjusted) {
                    removed_shutter_ns=adjusted-resume;
                    adjusted=resume;
                    trace("removed stock shutter pause ns=%llu\n",(unsigned long long)removed_shutter_ns);
                }
            }
            /* Continue gathering real post-roll until the edited timeline has
             * three seconds. The ring and spool limits stay the same. */
            struct ml_live_au sample={(uint8_t *)bytes,size,adjusted,duration,flags};
            record_unit(&sample);
            /* Keep one coded AU for its duration, which is set by the next
             * sensor timestamp. The codec releases its borrowed bytes here. */
            if(spool && previous.data==bytes) {
                if(size>sizeof(pending_au))spool_close(0);
                else {
                    memcpy(pending_au,bytes,size);
                    previous.data=pending_au;
                }
            }
        }
    }
    /* A frame cached during open_clip may still be referenced for the next
     * duration calculation, so only evict after consuming that reference. */
    size_t limit=atomic_load(&general_kib)<LOW_GENERAL_KIB?
                 ML_LIVE_CACHE_MAX_BYTES/2:ML_LIVE_CACHE_MAX_BYTES;
    ml_live_cache_set_limit(&cache,limit);
    if(ml_live_cache_push(&cache,bytes,size,pts,duration,flags)>0) {
        if(!warmed) {
            struct ml_live_plan plan;
            if(!ml_live_cache_plan(&cache,pts,&plan) && plan.still_time_ns==ML_LIVE_CACHE_PREROLL_NS) {
                int fd=open(ML_LIVE_WARM,O_WRONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
                if(fd>=0){close(fd);warmed=1;}
            }
        }
        if(!spool)open_clip(pts);
    }
}

static void *supervise(void *unused) {
    (void)unused;
    const struct timespec pause={.tv_nsec=100000000};
    struct ml_live_codec *current=NULL;
    int failed=0;
    for(;;) {
        int armed=access(ML_LIVE_ENABLE,R_OK)==0;
        if(!armed)failed=0;
        unsigned normal=armed || current?memory():0;
        atomic_store(&general_kib,normal);
        int temperature=armed || current?camera_temp():0;
        int allow=armed && !failed && temperature>0 && temperature<62000 && normal>=STOP_GENERAL_KIB;
        /* This path borrows existing GBM surfaces. The witnessed stock HEVC
         * encoder uses the system DMA-BUF heap instead of adding a CMA stream. */
        atomic_store(&enabled,allow && (current || normal>=START_GENERAL_KIB));
        pthread_mutex_lock(&control);
        void *sample=prototype;
        prototype=NULL;
        int stopped=current && (ml_live_codec_failed(current) || !allow ||
            clock_ns(CLOCK_MONOTONIC)-atomic_load(&last_sample_clock)>UINT64_C(1500000000));
        if(stopped)encoder=NULL;
        pthread_mutex_unlock(&control);
        if(stopped) {
            if(ml_live_codec_failed(current))failed=1;
            trace("encoder stop error=%d allow=%d mem=%u\n",
                  ml_live_codec_failed(current),allow,normal);
            ml_live_codec_close(current);
            spool_close(0);
            ml_live_cache_clear(&cache);
            unlink(ML_LIVE_WARM);
            unlink(ML_LIVE_ACTIVE);
            warmed=0;
            atomic_store(&streaming,0);
            pthread_mutex_lock(&trigger_lock);
            request=0;
            pthread_mutex_unlock(&trigger_lock);
            current=NULL;
        }
        if(sample) {
            if(!current && atomic_load(&enabled)) {
                int active=open(ML_LIVE_ACTIVE,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
                if(active>=0) {
                    close(active);
                    /* The disable path removes the request before checking this
                     * marker, so it cannot miss a late encoder startup. */
                    if(access(ML_LIVE_ENABLE,R_OK)==0) {
                        ml_live_cache_init(&cache,ML_LIVE_CACHE_MAX_BYTES);
                        current=ml_live_codec_open(sample,on_unit,NULL);
                        if(!current)failed=1;
                    }
                    if(!current)unlink(ML_LIVE_ACTIVE);
                }
                pthread_mutex_lock(&control);
                encoder=current;
                pthread_mutex_unlock(&control);
                atomic_store(&streaming,current!=NULL);
            }
            unref_sample(sample);
        }
        nanosleep(&pause,NULL);
    }
    return NULL;
}

static pthread_once_t supervisor_once=PTHREAD_ONCE_INIT;
static _Atomic int supervisor_started;
static void start_supervisor(void) {
    pthread_t thread;
    if(!pthread_create(&thread,NULL,supervise,NULL)) {
        pthread_detach(thread);
        atomic_store(&supervisor_started,1);
    }
}

__attribute__((visibility("default"),noinline))
uint64_t gst_frwk_display_push_sample(void *sample) {
    typedef uint64_t (*display_fn)(void *);
    static _Atomic(display_fn) original;
    display_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"gst_frwk_display_push_sample");
        if(!stock || stock==gst_frwk_display_push_sample)return 0;
        atomic_store(&original,stock);
    }
    uint64_t result=stock(sample);
    Dl_info info={0};
    void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(!sample || !dladdr(caller,&info) || !info.dli_fname || strcmp(info.dli_fname,STOCK) ||
       (uintptr_t)caller-(uintptr_t)info.dli_fbase!=PHOTO_DISPLAY_CALLER)return result;
    if(!atomic_load(&supervisor_started) && access(ML_LIVE_ENABLE,R_OK)==0)
        pthread_once(&supervisor_once,start_supervisor);
    if(!atomic_load(&enabled) || pthread_mutex_trylock(&control))return result;
    if(encoder) {
        uint64_t pts,source;
        if(!ml_live_codec_sample_timing(sample,&pts,&source)) {
            atomic_store(&last_sample_pts,pts);
            atomic_store(&last_sample_clock,clock_ns(CLOCK_MONOTONIC));
            (void)ml_live_codec_submit(encoder,sample);
        }
    } else if(!prototype) {
        void *(*ref_sample)(void *)=dlsym(RTLD_DEFAULT,"gst_sample_ref");
        if(!unref_sample)unref_sample=dlsym(RTLD_DEFAULT,"gst_sample_unref");
        if(ref_sample && unref_sample) {
            prototype=ref_sample(sample);
            atomic_store(&last_sample_clock,clock_ns(CLOCK_MONOTONIC));
        }
    }
    pthread_mutex_unlock(&control);
    return result;
}

static int request_heif(const void *params) {
    if (access(ML_HEIF_NATIVE_ENABLE, F_OK))
        return 0;
    /* The first shot owns the photo graph through file close and HEIC encoding. */
    if (access(ML_HEIF_NATIVE_STAMP, F_OK) == 0)
        return -EBUSY;
    if (!params || *((const unsigned char *)params + 0x14) != 1 ||
        access(ML_HEIF_NATIVE_SLOT, F_OK))
        return 0;
    int stamp = open(ML_HEIF_NATIVE_STAMP, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (stamp < 0)
        return errno == EEXIST ? -EBUSY : 0;
    close(stamp);
    if (link(ML_HEIF_NATIVE_SLOT, ML_HEIF_NATIVE_REQUEST)) {
        unlink(ML_HEIF_NATIVE_STAMP);
        return 0;
    }
    return 1;
}

__attribute__((visibility("default")))
int gst_frwk_cap_start_capture(void *handle,const void *params) {
    typedef int (*start_fn)(void *,const void *);
    static _Atomic(start_fn) original;
    start_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"gst_frwk_cap_start_capture");
        if(!stock || stock==gst_frwk_cap_start_capture)return -1001;
        atomic_store(&original,stock);
    }
    uint64_t scene=atomic_load(&last_sample_pts), capture_wall=clock_ns(CLOCK_REALTIME);
    int heif = request_heif(params);
    if (heif < 0)
        return heif;
    ml_photo_burst_begin(params);
    int result=stock(handle,params);
    ml_photo_burst_end();
    if (heif && result) {
        unlink(ML_HEIF_NATIVE_REQUEST);
        unlink(ML_HEIF_NATIVE_STAMP);
    }
    if(params && atomic_load(&enabled))
        trace("capture rc=%d count=%u stream=%d pts=%llu\n",result,
              *((const unsigned char *)params+0x14),atomic_load(&streaming),(unsigned long long)scene);
    if(!result && params && *((const unsigned char *)params+0x14)==1 &&
       scene && atomic_load(&enabled) && atomic_load(&streaming) &&
       !pthread_mutex_trylock(&trigger_lock)) {
        if(!request && access(ML_LIVE_READY,F_OK)!=0 && access(ML_LIVE_PART,F_OK)!=0) {
            still_pts=scene;
            wall_ns=capture_wall;
            request=1;
        }
        pthread_mutex_unlock(&trigger_lock);
    }
    return result;
}
