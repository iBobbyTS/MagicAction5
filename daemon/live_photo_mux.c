/* Consume a bounded spool from the camera app in an independent mux process. */
#define _GNU_SOURCE
#include "live_photo_capture.h"
#include "live_photo_movie.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int mux(FILE *input,const char *path) {
    struct ml_live_header header;
    if(fread(&header,sizeof(header),1,input)!=1 || memcmp(header.marker,"MLLIVE1",8)
       || header.decode_start_ns>header.clip_start_ns ||
       header.clip_end_ns-header.clip_start_ns!=ML_LIVE_CACHE_CLIP_NS ||
       header.still_time_ns>=ML_LIVE_CACHE_CLIP_NS)return -1;
    struct ml_live_movie *movie=ml_live_movie_open(path);
    if(!movie)return -1;
    struct ml_live_packet packet;
    unsigned char *bytes=malloc(ML_LIVE_CACHE_MAX_AU_BYTES);
    if(!bytes){ml_live_movie_close(movie,0);return -1;}
    size_t used=sizeof(header);
    unsigned frames=0;
    uint64_t next=header.decode_start_ns;
    int ok=1;
    while(fread(&packet,sizeof(packet),1,input)==1) {
        if(!packet.size || packet.size>ML_LIVE_CACHE_MAX_AU_BYTES || packet.pts_ns!=next ||
           packet.pts_ns>=header.clip_end_ns || !packet.duration_ns ||
           packet.duration_ns>header.clip_end_ns-packet.pts_ns ||
           used+sizeof(packet)+packet.size>ML_LIVE_SPOOL_LIMIT ||
           (!frames && !(packet.flags&ML_LIVE_AU_KEYFRAME)) ||
           fread(bytes,1,packet.size,input)!=packet.size) {
            ok=0;
            break;
        }
        struct ml_live_au unit={bytes,packet.size,packet.pts_ns,packet.duration_ns,packet.flags};
        if(ml_live_movie_append(movie,&unit,packet.pts_ns-header.decode_start_ns,packet.duration_ns)) {
            ok=0;
            break;
        }
        next=packet.pts_ns+packet.duration_ns;
        used+=sizeof(packet)+packet.size;
        frames++;
    }
    free(bytes);
    ok=ok && feof(input) && frames && next==header.clip_end_ns && (size_t)ftell(input)==used;
    int closed=ml_live_movie_close(movie,ok);
    if(!ok || closed)return -1;
    printf("%llu %llu %llu\n",(unsigned long long)header.still_time_ns,
           (unsigned long long)(header.clip_start_ns-header.decode_start_ns),
           (unsigned long long)header.capture_wall_ns);
    return 0;
}

int main(int argc,char **argv) {
    if(argc!=3)return 2;
    int fd=open(argv[1],O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    struct stat st;
    if(fd<0)return 1;
    if(fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<=0 || st.st_size>ML_LIVE_SPOOL_LIMIT) {
        close(fd);
        return 1;
    }
    FILE *input=fdopen(fd,"rb");
    if(!input){close(fd);return 1;}
    void *core=dlopen("libgstreamer-1.0.so.0",RTLD_NOW|RTLD_GLOBAL);
    void *app=dlopen("libgstapp-1.0.so.0",RTLD_NOW|RTLD_GLOBAL);
    void (*init)(int *,char ***)=core?dlsym(core,"gst_init"):NULL;
    void *(*load)(const char *,void **)=core?dlsym(core,"gst_plugin_load_file"):NULL;
    void (*unref)(void *)=core?dlsym(core,"gst_object_unref"):NULL;
    if(!app || !init || !load || !unref){fclose(input);return 1;}
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0","",1);
    setenv("GST_PLUGIN_PATH_1_0","",1);
    setenv("GST_REGISTRY_UPDATE","no",1);
    init(NULL,NULL);
    const char *plugins[]={
        "/usr/lib/gstreamer-1.0/libgstcoreelements.so",
        "/usr/lib/gstreamer-1.0/libgstapp.so",
        "/usr/lib/gstreamer-1.0/libgstvideoparsersbad.so",
        "/usr/lib/gstreamer-1.0/libgstisomp4.so",
    };
    for(size_t i=0;i<sizeof(plugins)/sizeof(*plugins);i++) {
        void *plugin=load(plugins[i],NULL);
        if(!plugin){fclose(input);return 1;}
        unref(plugin);
    }
    int reserved=open(argv[2],O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC|O_WRONLY,0600);
    if(reserved<0){fclose(input);return 1;}
    close(reserved);
    int result=mux(input,argv[2]);
    fclose(input);
    if(result)unlink(argv[2]);
    return result?1:0;
}
