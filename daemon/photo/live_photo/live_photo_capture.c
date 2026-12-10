/* Observe the original still viewfinder. No pad is added to the camera graph. */
#define _GNU_SOURCE
#include "live_photo_capture.h"
#include "../photo_interval_preview.h"
#include "../heic/heif_burst.h"
#include "../heic/heif_native_capture.h"
#include "../bracket/photo_burst_capture.h"
#include "live_photo_codec.h"
#include "live_photo_retry.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STOCK "/usr/lib/libgst_frwk_base.so"
#define CAMERA_SERVER "/usr/lib/libdcam_camera_service_server.so"
#define PHOTO_DISPLAY_CALLER 0xaf2c
#define PHOTO_PROFILE 5
#define START_GENERAL_KIB 825000U
#define LOW_GENERAL_KIB 685000U
#define STOP_GENERAL_KIB 620000U
#define SHUTTER_GAP_MIN_NS UINT64_C(130000000)
#define SHUTTER_GAP_TOTAL_NS UINT64_C(2500000000)
#define SHUTTER_WAIT_NS UINT64_C(2800000000)
#define SHUTTER_GAP_AFTER_NS UINT64_C(450000000)
#define SHUTTER_GAP_BEFORE_NS UINT64_C(100000000)

static pthread_mutex_t control=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t trigger_lock=PTHREAD_MUTEX_INITIALIZER;
static struct ml_live_codec *encoder;
static struct ml_live_cache cache;
static struct ml_live_plan clip;
static struct ml_live_au previous={0};
static unsigned char pending_au[ML_LIVE_CACHE_MAX_AU_BYTES];
static FILE *spool;
static int clip_heic;
static uint64_t clip_wall_ns;
static int wait_for_keyframe;
static size_t spool_bytes;
static uint64_t shutter_gap_ns;
static uint64_t omitted_ns;
static unsigned shutter_gaps;
static void *prototype;
static void (*unref_sample)(void *);
static int starting_sample;
static _Atomic unsigned preview_pauses;
static uint64_t still_pts,wall_ns;
enum clip_request { NO_CLIP, JPEG_CLIP, HEIC_CLIP };
static enum clip_request request;
static _Atomic int streaming;
static _Atomic uint64_t last_sample_pts,last_sample_clock;
static _Atomic uint64_t shutter_wait_until;
static _Atomic unsigned general_kib;
static _Atomic int photo_profile;
enum { BURST_UNKNOWN, BURST_SINGLE, BURST_MULTIPLE };
static _Atomic int burst_selection;
static pthread_mutex_t burst_selection_lock=PTHREAD_MUTEX_INITIALIZER;
static _Atomic int enabled;
static _Atomic int warmed;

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
    unlink(ML_LIVE_WARM);
    unlink(ML_LIVE_FAILED);
    unlink(ML_LIVE_HEIC_FAILURE);
    unlink(ML_LIVE_BURST);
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

static void shot_failure(uint64_t wall, const char *reason)
{
    if (!wall || access(ML_HEIF_NATIVE_STAMP, F_OK))
        return;
    const char staged[] = ML_LIVE_HEIC_FAILURE ".tmp";
    int fd = open(staged, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    int written = dprintf(fd, "%llu %s\n", (unsigned long long)wall, reason);
    if (!close(fd) && written > 0)
        rename(staged, ML_LIVE_HEIC_FAILURE);
    unlink(staged);
}

static void spool_close(const char *failure) {
    if(!spool)return;
    int ok=fflush(spool)==0;
    if(fclose(spool))ok=0;
    spool=NULL;
    atomic_store(&shutter_wait_until,0);
    const char *destination=clip_heic?ML_LIVE_HEIC_READY:ML_LIVE_READY;
    int owned=!clip_heic || access(ML_HEIF_NATIVE_STAMP,F_OK)==0;
    int published=!failure && ok && owned && link(ML_LIVE_PART,destination)==0;
    if (!published && owned && clip_heic)
        shot_failure(clip_wall_ns, failure ? failure : "publish");
    trace("spool closed result=%s published=%d bytes=%zu\n",
          failure ? failure : "complete",published,spool_bytes);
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
            spool_close("packet-write");
            return;
        }
    }
    if(unit->pts_ns>=clip.clip_end_ns) {
        spool_close(NULL);
        return;
    }
    previous=*unit;
}

static void open_clip(uint64_t incoming_pts) {
    if(pthread_mutex_trylock(&trigger_lock))return;
    if(!request || spool || access(ML_LIVE_READY,F_OK)==0 || access(ML_LIVE_HEIC_READY,F_OK)==0) {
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
            if(request==HEIC_CLIP)shot_failure(wall,"preroll-lost");
            request=NO_CLIP;
            pthread_mutex_unlock(&trigger_lock);
            return;
        }
        anchor=first->pts_ns;
    }
    if(ml_live_cache_plan(&cache,anchor,&clip)) {
        if(clock_ns(CLOCK_MONOTONIC)>=atomic_load(&shutter_wait_until)) {
            if(request==HEIC_CLIP)shot_failure(wall,"preroll-timeout");
            request=NO_CLIP;
        }
        pthread_mutex_unlock(&trigger_lock);
        return;
    }
    clip_heic=request==HEIC_CLIP;
    request=NO_CLIP;
    pthread_mutex_unlock(&trigger_lock);
    int fd=open(ML_LIVE_PART,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {
        if(clip_heic)shot_failure(wall,"spool-open");
        return;
    }
    spool=fdopen(fd,"wb");
    if(!spool){
        close(fd);
        unlink(ML_LIVE_PART);
        if(clip_heic)shot_failure(wall,"spool-open");
        return;
    }
    clip_wall_ns=wall;
    wait_for_keyframe=0;
    shutter_gap_ns=0;
    omitted_ns=0;
    shutter_gaps=0;
    struct ml_live_header header={
        .marker="MLLIVE1",.decode_start_ns=clip.decode_start_ns,.clip_start_ns=clip.clip_start_ns,
        .clip_end_ns=clip.clip_end_ns,.still_time_ns=clip.still_time_ns,.capture_wall_ns=wall,
    };
    spool_bytes=sizeof(header);
    if(fwrite(&header,sizeof(header),1,spool)!=1) {
        spool_close("header-write");
        return;
    }
    size_t end=clip.first+clip.count;
    trace("spool opened frames=%zu still=%llu\n",clip.count,(unsigned long long)clip.still_time_ns);
    for(size_t i=clip.first;spool && i<end;i++)record_unit(ml_live_cache_at(&cache,i));
    if(spool && previous.data) {
        memcpy(pending_au,previous.data,previous.size);
        previous.data=pending_au;
    }
}

static void on_unit(void *unused,const uint8_t *bytes,size_t size,uint64_t pts,
                    uint64_t duration,unsigned flags) {
    (void)unused;
    if(!atomic_load(&enabled) || atomic_load(&general_kib)<STOP_GENERAL_KIB) {
        spool_close("encoder-paused");
        return;
    }
    if(!spool && !(flags&ML_LIVE_AU_DISCONTINUITY))
        open_clip(pts);
    if(spool) {
        uint64_t adjusted=pts>=omitted_ns?pts-omitted_ns:0;
        uint64_t gap=adjusted>previous.pts_ns?adjusted-previous.pts_ns:0;
        uint64_t anchor=clip.clip_start_ns+clip.still_time_ns;
        int around_shutter=adjusted+SHUTTER_GAP_BEFORE_NS>=anchor &&
            (previous.pts_ns<=anchor+SHUTTER_GAP_AFTER_NS ||
             (clip_heic && clock_ns(CLOCK_MONOTONIC)<atomic_load(&shutter_wait_until)));
        int discontinuous=previous.data && gap>=SHUTTER_GAP_MIN_NS &&
            (adjusted<clip.clip_end_ns || clip.clip_end_ns-previous.pts_ns>=SHUTTER_GAP_MIN_NS);
        if(flags&ML_LIVE_AU_DISCONTINUITY)
            wait_for_keyframe=1;
        int gap_allowed=around_shutter && shutter_gaps<2 && gap<=SHUTTER_GAP_TOTAL_NS-shutter_gap_ns;
        if((wait_for_keyframe && !gap_allowed) ||
           (previous.data && (!gap || (discontinuous && !gap_allowed)))) {
            trace("encoder discontinuity flags=%u gap=%llu\n",flags,
                  (unsigned long long)(pts-previous.pts_ns));
            spool_close("encoder-discontinuity");
        } else if(!wait_for_keyframe || (flags&ML_LIVE_AU_KEYFRAME)) {
            if(discontinuous || wait_for_keyframe) {
                ++shutter_gaps;
                shutter_gap_ns+=gap;
                uint64_t cadence=previous.duration_ns;
                if(!cadence || cadence>UINT64_C(100000000))cadence=UINT64_C(33333333);
                uint64_t resume=previous.pts_ns+cadence;
                if(adjusted>=anchor && resume<anchor)resume=anchor;
                if(resume<adjusted) {
                    omitted_ns+=adjusted-resume;
                    trace("removed stock shutter pause ns=%llu\n",(unsigned long long)(adjusted-resume));
                    adjusted=resume;
                }
            }
            wait_for_keyframe=0;
            struct ml_live_au sample={(uint8_t *)bytes,size,adjusted,duration,flags};
            record_unit(&sample);
            /* Keep one coded AU for its duration, which is set by the next
             * sensor timestamp. The codec releases its borrowed bytes here. */
            if(spool && previous.data==bytes) {
                if(size>sizeof(pending_au))spool_close("packet-size");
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
    unsigned generation=cache.generation;
    int cached=ml_live_cache_push(&cache,bytes,size,pts,duration,flags);
    if(generation!=cache.generation) {
        unlink(ML_LIVE_WARM);
        atomic_store(&warmed,0);
    }
    if(cached>0) {
        if(!atomic_load(&warmed)) {
            struct ml_live_plan plan;
            if(!ml_live_cache_plan(&cache,pts,&plan) && plan.still_time_ns==ML_LIVE_CACHE_PREROLL_NS) {
                int fd=open(ML_LIVE_WARM,O_WRONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
                if(fd>=0){close(fd);atomic_store(&warmed,1);}
            }
        }
        if(!spool)open_clip(pts);
    }
}

static void encoder_failed(struct ml_live_retry *retry, int error)
{
    atomic_store(&enabled,0);
    ml_live_retry_failed(retry, error ? error : EIO, clock_ns(CLOCK_MONOTONIC));
    if (retry->error && access(ML_LIVE_ENABLE, R_OK) == 0) {
        int fd = open(ML_LIVE_FAILED, O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            dprintf(fd, "%d\n", retry->error);
            close(fd);
        }
    }
}

static void *supervise(void *unused) {
    (void)unused;
    const struct timespec pause={.tv_nsec=100000000};
    struct ml_live_codec *current=NULL;
    struct ml_live_retry retry={0};
    ino_t request_inode=0;
    for(;;) {
        struct stat request_stat;
        int armed=!lstat(ML_LIVE_ENABLE,&request_stat) && S_ISREG(request_stat.st_mode);
        ino_t inode=armed?request_stat.st_ino:0;
        int new_session=inode!=request_inode;
        if(new_session) {
            request_inode=inode;
            retry=(struct ml_live_retry){0};
            unlink(ML_LIVE_FAILED);
        }
        if(current && atomic_load(&warmed))
            retry=(struct ml_live_retry){0};
        unsigned normal=armed || current?memory():0;
        atomic_store(&general_kib,normal);
        int temperature=armed || current?camera_temp():0;
        int paused=atomic_load(&preview_pauses)!=0 || access(ML_LIVE_HEIC_ENCODING,F_OK)==0;
        int allow=armed && atomic_load(&photo_profile) &&
            atomic_load(&burst_selection)==BURST_SINGLE && !paused && !retry.error &&
            temperature>0 && temperature<62000 && normal>=STOP_GENERAL_KIB;
        /* This path borrows existing GBM surfaces. The witnessed stock HEVC
         * encoder uses the system DMA-BUF heap instead of adding a CMA stream. */
        uint64_t now=clock_ns(CLOCK_MONOTONIC);
        int heic_ready=current || access(ML_HEIF_NATIVE_ENABLE,F_OK)!=0 ||
                       access(ML_HEIF_NATIVE_SLOT,F_OK)==0;
        atomic_store(&enabled,allow && heic_ready &&
                     (current || (normal>=START_GENERAL_KIB && now>=retry.after)));
        pthread_mutex_lock(&control);
        void *sample=prototype;
        prototype=NULL;
        starting_sample=sample!=NULL;
        int error=current?ml_live_codec_failed(current):0;
        uint64_t last_sample=atomic_load(&last_sample_clock);
        int stopped=current && (new_session || error || !allow ||
            (last_sample<now && now-last_sample>UINT64_C(1500000000) &&
             now>=atomic_load(&shutter_wait_until)));
        if(stopped)encoder=NULL;
        pthread_mutex_unlock(&control);
        if(stopped) {
            if(error && allow && !new_session)encoder_failed(&retry,error);
            trace("encoder stop error=%d allow=%d mem=%u\n",
                  error,allow,normal);
            ml_live_codec_close(current);
            spool_close(error ? "encoder-error" : "encoder-stopped");
            atomic_store(&shutter_wait_until,0);
            ml_live_cache_clear(&cache);
            unlink(ML_LIVE_WARM);
            unlink(ML_LIVE_ACTIVE);
            atomic_store(&warmed,0);
            atomic_store(&streaming,0);
            pthread_mutex_lock(&trigger_lock);
            if(request==HEIC_CLIP)shot_failure(wall_ns,"encoder-stopped-before-clip");
            request=NO_CLIP;
            pthread_mutex_unlock(&trigger_lock);
            current=NULL;
        }
        if(sample) {
            if(!current && atomic_load(&enabled) && !atomic_load(&preview_pauses)) {
                int active=open(ML_LIVE_ACTIVE,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
                if(active>=0) {
                    close(active);
                    /* The disable path removes the request before checking this
                     * marker, so it cannot miss a late encoder startup. */
                    if(atomic_load(&burst_selection)==BURST_SINGLE &&
                       access(ML_LIVE_ENABLE,R_OK)==0 && access(ML_LIVE_HEIC_ENCODING,F_OK)!=0) {
                        ml_live_cache_init(&cache,ML_LIVE_CACHE_MAX_BYTES);
                        current=ml_live_codec_open(sample,on_unit,NULL);
                        if(!current)encoder_failed(&retry,errno);
                    }
                    if(!current)unlink(ML_LIVE_ACTIVE);
                }
                pthread_mutex_lock(&control);
                encoder=current;
                pthread_mutex_unlock(&control);
                atomic_store(&streaming,current!=NULL);
            }
            unref_sample(sample);
            pthread_mutex_lock(&control);
            starting_sample=0;
            pthread_mutex_unlock(&control);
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
    ml_photo_burst_note_preview(sample);
    if(!atomic_load(&photo_profile))return result;
    if(!atomic_load(&supervisor_started) && access(ML_LIVE_ENABLE,R_OK)==0)
        pthread_once(&supervisor_once,start_supervisor);
    if(!atomic_load(&enabled) || pthread_mutex_trylock(&control))return result;
    if(atomic_load(&preview_pauses)) {
        pthread_mutex_unlock(&control);
        return result;
    }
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

static int wait_for_live_references(void)
{
    const struct timespec pause={.tv_nsec=25000000};
    for (unsigned attempt=0; attempt<120; ++attempt) {
        pthread_mutex_lock(&control);
        int borrowed=encoder || prototype || starting_sample;
        pthread_mutex_unlock(&control);
        if (!borrowed && access(ML_LIVE_ACTIVE,F_OK)!=0)
            return 0;
        nanosleep(&pause,NULL);
    }
    return -EBUSY;
}

static int pause_live_preview(void)
{
    pthread_mutex_lock(&control);
    atomic_fetch_add(&preview_pauses,1);
    atomic_store(&enabled,0);
    pthread_mutex_unlock(&control);
    return wait_for_live_references();
}

static int settings_call(const void *caller,const void *stock,const char *module,
                         uintptr_t caller_offset,uintptr_t stock_offset)
{
    Dl_info info={0},target={0};
    return dladdr(caller,&info) && info.dli_fname && !strcmp(info.dli_fname,module) &&
           (uintptr_t)caller-(uintptr_t)info.dli_fbase==caller_offset &&
           dladdr(stock,&target) && target.dli_fbase==info.dli_fbase &&
           (uintptr_t)stock-(uintptr_t)target.dli_fbase==stock_offset;
}

/* The packed stock setting is uint32_t duration followed by uint8_t count. */
static void publish_burst_selection(const void *params,int initial_only)
{
    uint32_t duration;
    memcpy(&duration,params,sizeof(duration));
    unsigned count=((const unsigned char *)params)[sizeof(duration)];
    int selection=duration==0 && count==1?BURST_SINGLE:BURST_MULTIPLE;
    pthread_mutex_lock(&burst_selection_lock);
    int previous=atomic_load(&burst_selection);
    if(!initial_only || previous==BURST_UNKNOWN) {
        atomic_store(&burst_selection,selection);
        if(selection!=BURST_SINGLE)atomic_store(&enabled,0);
        const char temporary[]=ML_LIVE_BURST ".tmp";
        int fd=open(temporary,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
        if(fd>=0) {
            char value=selection==BURST_MULTIPLE?'1':'0';
            int written=write(fd,&value,1)==1;
            if(!close(fd) && written)(void)rename(temporary,ML_LIVE_BURST);
            unlink(temporary);
        }
    }
    pthread_mutex_unlock(&burst_selection_lock);
}

typedef int (*burst_get_fn)(void *,void *);
typedef int (*burst_notify_fn)(void *,const void *);

__attribute__((visibility("default"),noinline))
int cam_event_handler_get_burst_param(void *camera,void *params)
{
    static _Atomic(burst_get_fn) original;
    burst_get_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"cam_event_handler_get_burst_param");
        if(!stock || stock==cam_event_handler_get_burst_param)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    int result=stock(camera,params);
    if(!result && camera && params && atomic_load(&burst_selection)==BURST_UNKNOWN &&
       settings_call(caller,(const void *)stock,CAMERA_SERVER,0x16c5b8,0xdaf90))
        publish_burst_selection(params,1);
    return result;
}

__attribute__((visibility("default"),noinline))
int camera_on_burst_param_changed(void *camera,const void *params)
{
    static _Atomic(burst_notify_fn) original;
    burst_notify_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"camera_on_burst_param_changed");
        if(!stock || stock==camera_on_burst_param_changed)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(camera && params && settings_call(caller,(const void *)stock,CAMERA_SERVER,0x11d610,0x1c74b0))
        publish_burst_selection(params,0);
    return stock(camera,params);
}

/* Still and Timelapse share the stock display callback. Use the confirmed
 * top-mode notification to allow pre-roll only in ordinary Photo. */
__attribute__((visibility("default"),noinline))
int camera_on_mode_profile_changed(void *camera,int profile)
{
    typedef int (*profile_fn)(void *,int);
    static _Atomic(profile_fn) original;
    profile_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"camera_on_mode_profile_changed");
        if(!stock || stock==camera_on_mode_profile_changed)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(camera && settings_call(caller,(const void *)stock,CAMERA_SERVER,0x11368c,0x1be370))
        atomic_store(&photo_profile,profile==PHOTO_PROFILE);
    return stock(camera,profile);
}

/* Release borrowed frames before the native mode handler starts switching
 * graphs. The confirmed top-mode notification controls when pre-roll resumes. */
__attribute__((visibility("default"),noinline))
int cam_event_handler_set_mode_profile(void *camera,int profile)
{
    typedef int (*profile_fn)(void *,int);
    static _Atomic(profile_fn) original;
    profile_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"cam_event_handler_set_mode_profile");
        if(!stock || stock==cam_event_handler_set_mode_profile)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(!camera || !settings_call(caller,(const void *)stock,CAMERA_SERVER,0x150850,0x9b840))
        return stock(camera,profile);
    int result=pause_live_preview();
    if(!result)result=ml_interval_audio_sync(0);
    if(!result)result=ml_interval_preview_resume();
    if(!result)result=stock(camera,profile);
    atomic_fetch_sub(&preview_pauses,1);
    return result;
}

/* The native rear/front photo format picker reaches this Binder call. */
__attribute__((visibility("default"),noinline))
int cam_event_handler_set_picture_format(void *camera,const void *format)
{
    typedef int (*format_fn)(void *,const void *);
    static _Atomic(format_fn) original;
    format_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"cam_event_handler_set_picture_format");
        if(!stock || stock==cam_event_handler_set_picture_format)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(!camera || !format || !settings_call(caller,(const void *)stock,CAMERA_SERVER,0x150b40,0x9cbf0))
        return stock(camera,format);

    int result=pause_live_preview();
    if(!result)result=ml_interval_audio_sync(atomic_load(&photo_profile));
    if(!result)result=ml_interval_preview_resume();
    if(!result)result=stock(camera,format);
    if(!result && atomic_load(&photo_profile)) {
        result=ml_heif_refresh_preview(format);
        if(!result)result=ml_interval_preview_apply(format);
    }
    atomic_fetch_sub(&preview_pauses,1);
    return result;
}

static int heic_live_ready(void)
{
    return atomic_load(&warmed) && access(ML_LIVE_HEIC_ENCODING,F_OK)!=0 &&
           access(ML_LIVE_HEIC_READY,F_OK)!=0;
}

static int queue_live_clip(uint64_t scene, uint64_t wall, enum clip_request kind)
{
    if (request || access(ML_LIVE_READY,F_OK)==0 || access(ML_LIVE_PART,F_OK)==0)
        return 0;
    still_pts=scene;
    wall_ns=wall;
    request=kind;
    atomic_store(&shutter_wait_until,clock_ns(CLOCK_MONOTONIC)+SHUTTER_WAIT_NS);
    return 1;
}

__attribute__((visibility("default")))
int ml_live_photo_arm_direct(uint64_t wall)
{
    if (atomic_load(&burst_selection)!=BURST_SINGLE || access(ML_LIVE_ENABLE,R_OK))
        return 0;
    if (!wall || access(ML_HEIF_NATIVE_ENABLE,R_OK) || !heic_live_ready()
        || !atomic_load(&enabled) || !atomic_load(&streaming))
        return -EAGAIN;

    int result=-EAGAIN;
    pthread_mutex_lock(&trigger_lock);
    uint64_t scene=atomic_load(&last_sample_pts);
    if (scene && !request && access(ML_LIVE_HEIC_READY,F_OK)!=0
        && access(ML_LIVE_READY,F_OK)!=0 && access(ML_LIVE_PART,F_OK)!=0) {
        int receipt=ml_heif_direct_shutter_active()?
            open(ML_HEIF_NATIVE_STAMP,O_WRONLY|O_CLOEXEC|O_NOFOLLOW):-1;
        if (receipt>=0) {
            struct stat info;
            int recorded=!fstat(receipt,&info) && info.st_size==0 &&
                         write(receipt,&wall,sizeof(wall))==sizeof(wall);
            int closed=close(receipt)==0;
            if (recorded && closed && queue_live_clip(scene,wall,HEIC_CLIP))
                result=1;
        }
    }
    pthread_mutex_unlock(&trigger_lock);
    return result;
}

__attribute__((visibility("default")))
void ml_live_photo_cancel_direct(uint64_t wall)
{
    uint64_t recorded=0;
    pthread_mutex_lock(&trigger_lock);
    int receipt=open(ML_HEIF_NATIVE_STAMP,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (receipt>=0) {
        if (read(receipt,&recorded,sizeof(recorded))==sizeof(recorded) && recorded==wall) {
            if (request==HEIC_CLIP && wall_ns==wall)
                request=NO_CLIP;
        }
        close(receipt);
    }
    pthread_mutex_unlock(&trigger_lock);
}

/* Both the GUI and the capture client must reject a missing HEIC reservation
 * before dispatching any of the stock capture events. */
static int admit_heic_capture(void *camera,const void *caller,const void *stock,
                              uintptr_t caller_offset,uintptr_t stock_offset)
{
    if(!atomic_load(&photo_profile) ||
       !settings_call(caller,stock,CAMERA_SERVER,caller_offset,stock_offset))return 0;
    int selection=atomic_load(&burst_selection);
    if(selection==BURST_SINGLE && !access(ML_HEIF_NATIVE_ENABLE,R_OK) &&
       !access(ML_LIVE_ENABLE,R_OK) && !heic_live_ready())
        return -EAGAIN;
    int ready=ml_heif_shutter_ready();
    if(ready<=0)return ready;
    if(selection==BURST_MULTIPLE && wait_for_live_references())return -EAGAIN;
    return ml_heif_direct_burst_admit(camera,selection==BURST_MULTIPLE);
}

typedef int (*camera_start_fn)(void *);

__attribute__((visibility("default"),noinline))
int cam_event_handler_start_capture(void *camera)
{
    static _Atomic(camera_start_fn) original;
    camera_start_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"cam_event_handler_start_capture");
        if(!stock || stock==cam_event_handler_start_capture)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(settings_call(caller,(const void *)stock,CAMERA_SERVER,0x14b800,0x91df0)) {
        int resume=ml_interval_preview_resume();
        if(resume)return resume;
    }
    int ready=admit_heic_capture(camera,caller,(const void *)stock,0x14b800,0x91df0);
    return ready<0?ready:stock(camera);
}

__attribute__((visibility("default"),noinline))
int cam_event_handler_start_shooting(void *camera)
{
    static _Atomic(camera_start_fn) original;
    camera_start_fn stock=atomic_load(&original);
    if(!stock) {
        stock=dlsym(RTLD_NEXT,"cam_event_handler_start_shooting");
        if(!stock || stock==cam_event_handler_start_shooting)return -1001;
        atomic_store(&original,stock);
    }
    const void *caller=__builtin_extract_return_addr(__builtin_return_address(0));
    if(settings_call(caller,(const void *)stock,CAMERA_SERVER,0x14ca00,0x93160)) {
        int resume=ml_interval_preview_resume();
        if(resume)return resume;
    }
    int ready=admit_heic_capture(camera,caller,(const void *)stock,0x14ca00,0x93160);
    return ready<0?ready:stock(camera);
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
    int burst=ml_heif_burst_dispatch_begin(params);
    if(burst)return burst<0?burst:ml_heif_burst_dispatch_end(stock(handle,params));
    unsigned count=params?*((const unsigned char *)params+0x14):0;
    int single=count==1;
    if(count>1 && !access(ML_HEIF_NATIVE_ENABLE,F_OK))
        return -EAGAIN;
    int live_heic=single && atomic_load(&burst_selection)==BURST_SINGLE &&
        access(ML_HEIF_NATIVE_ENABLE,R_OK)==0 && access(ML_LIVE_ENABLE,R_OK)==0;
    if(live_heic && !heic_live_ready())
        return -EAGAIN;
    int heif = ml_heif_request_shutter(single);
    if (heif < 0)
        return heif;
    uint64_t scene=atomic_load(&last_sample_pts), capture_wall=clock_ns(CLOCK_REALTIME);
    if(live_heic) {
        int receipt=heif && scene && atomic_load(&streaming)?
            open(ML_HEIF_NATIVE_STAMP,O_WRONLY|O_CLOEXEC|O_NOFOLLOW):-1;
        int recorded=receipt>=0 && write(receipt,&capture_wall,sizeof(capture_wall))==sizeof(capture_wall);
        if(receipt>=0)close(receipt);
        if(!recorded) {
            if(heif) {
                unlink(ML_HEIF_NATIVE_REQUEST);
                unlink(ML_HEIF_NATIVE_STAMP);
            }
            return -EAGAIN;
        }
    }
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
    if(!result && single && scene && atomic_load(&burst_selection)==BURST_SINGLE &&
       atomic_load(&enabled) && atomic_load(&streaming) &&
       !(live_heic?pthread_mutex_lock(&trigger_lock):pthread_mutex_trylock(&trigger_lock))) {
        queue_live_clip(scene,capture_wall,live_heic?HEIC_CLIP:JPEG_CLIP);
        pthread_mutex_unlock(&trigger_lock);
    }
    return result;
}
