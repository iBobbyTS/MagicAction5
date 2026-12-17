/* Only the AC204 stock movie writer. Do not infer Log from the carrier's
 * BT.709 tags: a stock D-Log M recording has exactly the same tags. */
#define _GNU_SOURCE
#include "video_color_state.h"
#include "proxy_restore.h"
#include "../../../gui/sha256.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define REMUX "/usr/lib/libduml_async_remux.so"
#define AVFORMAT "/usr/lib/libavformat.so"
#define AVUTIL "/usr/lib/libavutil.so"
#define EXPORT __attribute__((visibility("default"),noinline))
#define CALLER __builtin_extract_return_addr(__builtin_return_address(0))

static struct {
    int (*header)(void *,void *);
    int (*frame)(void *,void *);
    int (*finish)(void *);
    int (*dict)(void *,const char *,const char *,int);
    const void *(*dict_get)(void *,const char *,const void *,int);
    uintptr_t base;
} mux;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static _Atomic(void *) recording;

static int matches(const char *path,const char *sha) {
    char actual[65];
    return !ac_sha256_file(path,actual) && !strcmp(actual,sha);
}

static void bind_mux(void) {
    mux.header=dlsym(RTLD_NEXT,"avformat_write_header");
    mux.frame=dlsym(RTLD_NEXT,"av_write_frame");
    mux.finish=dlsym(RTLD_NEXT,"av_write_trailer");
    mux.dict=dlsym(RTLD_NEXT,"av_dict_set");
    mux.dict_get=dlsym(RTLD_NEXT,"av_dict_get");
    Dl_info image;
    if(mux.header && mux.frame && mux.finish && mux.dict && mux.dict_get &&
       dladdr(dlsym(RTLD_DEFAULT,"mp4_metadata_dict_init"),&image) &&
       image.dli_fname && !strcmp(image.dli_fname,REMUX) &&
       matches(REMUX,"3667e88aaca785d36ea4c0425cce7e2dc205e17270aea91cea7432f1ef62c166") &&
       matches(AVFORMAT,"2f029cf71ea7f0fdba873588f40468e7baeb110febea57724b7ccc24b003c711") &&
       matches(AVUTIL,"49d8f215b6d6ed3b91d180fc16cac275fda1af5b7d356d2d49f665963f5aa5de"))
        mux.base=(uintptr_t)image.dli_fbase;
}
static void *pointer(const void *p,size_t off) {
    void *v;
    memcpy(&v,(const char *)p+off,sizeof(v));
    return v;
}
static uint32_t word(const void *p,size_t off) {
    uint32_t v;
    memcpy(&v,(const char *)p+off,sizeof(v));
    return v;
}
/* AC204's 3840x2160 Main10 carrier (60 and 60000/1001) emits a
 * length-prefixed VPS/SPS/PPS at the beginning of every sync sample. The
 * muxer derives hvcC from the first sample. No scan of video/slice bytes.
 * RBSP bits 235..250 are primaries/transfer. The three emulation-prevention
 * bytes precede these fields. Changing 1/1 to 2/2 changes just two bytes;
 * matrix_coefficients=1 and video_full_range_flag=0 remain untouched. */
static uint8_t *log_vui(uint8_t *data,size_t size) {
    static const uint8_t sps[]={
        0x42,1,1,0x22,0x20,0,0,3,0,0xb0,0,0,3,0,0,3,
        0,0x9c,0xa0,1,0xe0,0x20,2,0x20,0x7c,0x4b,0x65,0xae,0xe4,0xc9,0x2e,0xa6,
        0xa0,0x20,0x20,0x20,0x5d,0xa1,0x42,0x50,
    };
    static const uint8_t vps_head[]={0,0,0,23,0x40,1};
    static const uint8_t sps_length[]={0,0,0,sizeof(sps)};
    static const uint8_t pps_head[]={0,0,0,12,0x44,1};
    if(!data || size<87 || memcmp(data,vps_head,sizeof(vps_head)) ||
       memcmp(data+27,sps_length,sizeof(sps_length)) || memcmp(data+31,sps,sizeof(sps)) ||
       memcmp(data+71,pps_head,sizeof(pps_head)))return NULL;
    return data+31+33;
}

/* This AVPacket is borrowed until the asynchronous writer releases it.
 * Never redirect it to a short-lived copy. Check the actual mapping before
 * changing the two signalling bytes, not just the nominal sample type. */
static int writable(const uint8_t *p) {
    FILE *maps=fopen("/proc/self/maps","re");
    if(!maps)return 0;
    int ok=0;
    char line[512];
    while(fgets(line,sizeof(line),maps)) {
        char *end;
        uintptr_t start=strtoull(line,&end,16);
        if(*end!='-' || start>(uintptr_t)p)continue;
        uintptr_t limit=strtoull(end+1,&end,16);
        if(limit>(uintptr_t)p+1 && !strncmp(end," rw",3)) {ok=1;break;}
    }
    fclose(maps);
    return ok;
}

static void *main_video(void *ctx) {
    if(!ctx || word(ctx,0x2c)<1 || word(ctx,0x2c)>9)return NULL;
    void *streams=pointer(ctx,0x30);
    void *video=streams?pointer(streams,0):NULL;
    void *codec=video?pointer(video,8):NULL;
    if(!codec || word(codec,0x3c)!=0x31637668 || word(codec,0xac)!=3840 ||
       word(codec,0xb0)!=2160 || word(codec,0x98) || word(codec,0xa0)!=60000 ||
       (word(codec,0x9c)!=1000 && word(codec,0x9c)!=1001))return NULL;
    return codec;
}

static _Atomic int pending_profile;
static pthread_mutex_t clip_lock=PTHREAD_MUTEX_INITIALIZER;
/* The proxy hook lives in the same library; host tests substitute it. */
static int restore_intended(int profile);
static int (*proxy_restored)(int)=ml_proxy_restore_intended;
/* One recording = one main file plus its optional proxy. Stock opens the
 * main context first. The menu profile is read when the files are opened;
 * it becomes the published profile only after the main ISP confirms it. */
static struct {
    void *main,*proxy;
    int armed,proven;
    char main_dbcm[8],proxy_dbcm[8];   /* stock udta marker, empty when absent */
    int proxy_intended;                /* the proxy hook planned to restore it */
} clip;

/* Signalling follows the two reference cameras (Pocket 4P D-Log, EOS R6 III):
 *  DJI D-Log    keeps BT.709 nclx/SPS and is identified by the DJI marker
 *               dbcm=2 (Action stock: HLG=1, D-Log M=3, normal has no key).
 *  Canon Log 2  writes primaries/transfer 2 (unspecified) with the BT.709
 *               matrix, as Canon does, and carries no DJI log marker.
 * Range stays what the encoder really produced (limited). */
static const char *profile_note(int profile) {
    return profile==ML_COLOR_DLOG?"DJI D-Log / D-Gamut":"Canon Log 2 / Cinema Gamut";
}
static const char *profile_dbcm(int profile) {
    return profile==ML_COLOR_DLOG?"2":NULL;
}
static int profile_codes(int profile,uint32_t out[2]) {
    if(profile!=ML_COLOR_CLOG2)return 0;
    out[0]=out[1]=2;
    return 1;
}
/* av_dict_get() takes the AVDictionary *; av_dict_set() takes the address
 * of that field inside the context. Passing the value itself corrupts memory. */
static void *dictionary(void *ctx) { return pointer(ctx,0x4a0); }
static void *dictionary_slot(void *ctx) { return (char *)ctx+0x4a0; }
static void set_note(void *ctx,const char *key,const char *value) {
    mux.dict(dictionary_slot(ctx),key,value,0);
}
static void set_dbcm(void *ctx,const char *value) {
    set_note(ctx,"dbcm",value);
}
/* Host tests substitute these two readers; the device uses the runtime files. */
static int main_isp_confirmed(int profile);
static int (*read_armed)(void)=ml_active_video_color;
static int (*isp_confirmed)(int)=main_isp_confirmed;

static void open_file(void *ctx,int main) {
    int profile=read_armed();
    pthread_mutex_lock(&clip_lock);
    char *saved=main?clip.main_dbcm:clip.proxy_dbcm;
    if(!main && (clip.proxy || !clip.main)) { pthread_mutex_unlock(&clip_lock); return; }
    if(main) { clip.main=ctx; clip.armed=profile; clip.proven=0; }
    else clip.proxy=ctx;
    const char **entry=(const char **)mux.dict_get(dictionary(ctx),"dbcm",NULL,0);
    saved[0]=0;
    if(entry && entry[1]) {
        strncpy(saved,entry[1],sizeof(clip.main_dbcm)-1);
        saved[sizeof(clip.main_dbcm)-1]=0;
    }
    pthread_mutex_unlock(&clip_lock);
    if(profile) {
        /* A proxy that will be restored to SDR carries no DJI log marker. */
        const char *marker=profile_dbcm(profile);
        if(!main && (clip.proxy_intended=proxy_restored(profile)))marker=NULL;
        set_dbcm(ctx,marker);
    }
}
static void restore_dbcm(void *ctx,const char *saved) {
    set_dbcm(ctx,saved[0]?saved:NULL);
}

static int main_isp_confirmed(int profile) {
    uint64_t proof[2];
    int fd=open(ML_LOG_APPLIED,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return 0;
    ssize_t n=read(fd,proof,sizeof(proof));
    close(fd);
    return n==sizeof(proof) && ml_profile_confirmed(proof,profile,ml_color_clock_ms());
}

/* Decide once, at the first sync sample of the main file. A failed proof
 * returns both files to their stock marker before any moov is written. */
static void begin_clip(void *ctx,uint8_t *vui,int profile) {
    int ok=vui && isp_confirmed(profile);
    pthread_mutex_lock(&clip_lock);
    clip.proven=ok?profile:0;
    pthread_mutex_unlock(&clip_lock);
    if(!ok) {
        atomic_store(&recording,NULL);
        return;   /* close_file() puts both files back to stock at the trailer */
    }
    void *codec=main_video(ctx);
    uint32_t codes[2];
    if(codec && word(codec,0x1cc)==1 && word(codec,0x1d0)==1 && word(codec,0x1d4)==1 &&
       word(codec,0x1d8)==1 && profile_codes(profile,codes))
        memcpy((char *)codec+0x1cc,codes,sizeof(codes));
    set_note(ctx,"comment",profile_note(profile));
    set_note(ctx,"description",profile_note(profile));
}

static void close_file(void *ctx) {
    pthread_mutex_lock(&clip_lock);
    int armed=clip.armed,proven=clip.proven;
    if(ctx==clip.main) {
        if(armed && !proven)restore_dbcm(ctx,clip.main_dbcm);
        clip.main=NULL;
    } else if(ctx==clip.proxy) {
        if(armed && !proven)restore_dbcm(ctx,clip.proxy_dbcm);
        else if(proven==ML_COLOR_DLOG && clip.proxy_intended && !proxy_restored(proven))set_dbcm(ctx,"2");
        clip.proxy=NULL;
    }
    if(!clip.main && !clip.proxy) { clip.armed=clip.proven=clip.proxy_intended=0; }
    pthread_mutex_unlock(&clip_lock);
}

EXPORT int avformat_write_header(void *ctx,void *options) {
    pthread_once(&once,bind_mux);
    if(!mux.header)return -ENOSYS;
    if(mux.base && (uintptr_t)CALLER-mux.base==0x1bd88) {
        int main=main_video(ctx)!=NULL;
        open_file(ctx,main);
        int profile=read_armed();
        int result=mux.header(ctx,options);
        if(main && !result && profile) {
            atomic_store(&pending_profile,profile);
            atomic_store(&recording,ctx);
        }
        return result;
    }
    return mux.header(ctx,options);
}

/* Every sync sample starts with the same VPS/SPS/PPS; hvcC derives from the
 * first. Canon Log 2 is the only profile whose stock BT.709 codes must be
 * corrected in the stream. The AVPacket is borrowed until the asynchronous
 * writer releases it: never redirect it to a short-lived copy. */
static int proven_profile(void) {
    pthread_mutex_lock(&clip_lock);
    int profile=clip.proven;
    pthread_mutex_unlock(&clip_lock);
    return profile;
}

EXPORT int av_write_frame(void *ctx,void *packet) {
    pthread_once(&once,bind_mux);
    if(!mux.frame)return -ENOSYS;
    uintptr_t from=(uintptr_t)CALLER-mux.base;
    int keyframe=ctx && ctx==atomic_load(&recording) && packet &&
        (from==0x1d4c0 || from==0x1d698) && word(packet,0x38)==0 && (word(packet,0x3c)&1);
    uint8_t *vui=keyframe?log_vui(pointer(packet,0x18),word(packet,0x2c)):NULL;
    int first=keyframe?atomic_exchange(&pending_profile,0):0;
    if(first)begin_clip(ctx,vui,first);
    if(vui && proven_profile()==ML_COLOR_CLOG2 && writable(vui))vui[0]=vui[1]=0x40;
    return mux.frame(ctx,packet);
}

EXPORT int av_write_trailer(void *ctx) {
    pthread_once(&once,bind_mux);
    if(!mux.finish)return -ENOSYS;
    close_file(ctx);
    if(ctx && ctx==atomic_load(&recording))atomic_store(&recording,NULL);
    return mux.finish(ctx);
}
