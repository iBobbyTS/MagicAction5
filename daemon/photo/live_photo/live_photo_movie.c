/* Pass an already encoded HEVC stream to the existing seekable QuickTime muxer. */
#define _GNU_SOURCE
#include "live_photo_movie.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { GST_STATE_NULL=1, GST_STATE_PLAYING=4, GST_MESSAGE_EOS=1, GST_MESSAGE_ERROR=2 };
enum { GST_PTS_OFFSET=0x48, GST_DTS_OFFSET=0x50, GST_DURATION_OFFSET=0x58 };
#define MUX_QUEUE_LIMIT (1024U*1024U)

struct ml_live_movie {
    void *pipeline;
    void *src;
    void *sink;
    void *bus;
    int (*set_state)(void *,int);
    int (*get_state)(void *,int *,int *,uint64_t);
    void (*unref)(void *);
    void *(*new_buffer)(void *,size_t,void *);
    size_t (*fill)(void *,size_t,const void *,size_t);
    void (*buffer_unref)(void *);
    int (*push)(void *,void *);
    uint64_t (*level)(void *);
    int (*eos)(void *);
    void *(*poll)(void *,uint64_t,unsigned);
    void (*message_unref)(void *);
};

struct ml_live_movie *ml_live_movie_open(const char *path) {
    struct ml_live_movie *movie=calloc(1,sizeof(*movie));
    if(!movie)return NULL;
    void *(*parse)(const char *,void **);
    void *(*find)(void *,const char *);
    void *(*bus)(void *);
    void (*set)(void *,const char *,...);
    void (*free_error)(void *);
#define LOAD(dst,symbol) do { *(void **)(&dst)=dlsym(RTLD_DEFAULT,symbol); if(!(dst))goto fail; } while(0)
    LOAD(parse,"gst_parse_launch");
    LOAD(find,"gst_bin_get_by_name");
    LOAD(bus,"gst_element_get_bus");
    LOAD(set,"g_object_set");
    LOAD(free_error,"g_error_free");
    LOAD(movie->set_state,"gst_element_set_state");
    LOAD(movie->get_state,"gst_element_get_state");
    LOAD(movie->unref,"gst_object_unref");
    LOAD(movie->new_buffer,"gst_buffer_new_allocate");
    LOAD(movie->fill,"gst_buffer_fill");
    LOAD(movie->buffer_unref,"gst_buffer_unref");
    LOAD(movie->push,"gst_app_src_push_buffer");
    LOAD(movie->level,"gst_app_src_get_current_level_bytes");
    LOAD(movie->eos,"gst_app_src_end_of_stream");
    LOAD(movie->poll,"gst_bus_timed_pop_filtered");
    LOAD(movie->message_unref,"gst_message_unref");
#undef LOAD
    void *error=NULL;
    movie->pipeline=parse(
        "appsrc name=source format=time block=false max-bytes=1048576 "
        "caps=\"video/x-h265,stream-format=(string)byte-stream,alignment=(string)au\" "
        "! h265parse ! video/x-h265,stream-format=hvc1,alignment=au "
        "! qtmux ! filesink name=target sync=false async=false",&error);
    if(error) {
        free_error(error);
        goto fail;
    }
    if(!movie->pipeline)goto fail;
    movie->src=find(movie->pipeline,"source");
    movie->sink=find(movie->pipeline,"target");
    movie->bus=bus(movie->pipeline);
    if(!movie->src || !movie->sink || !movie->bus)goto fail;
    set(movie->sink,"location",path,NULL);
    if(!movie->set_state(movie->pipeline,GST_STATE_PLAYING))goto fail;
    return movie;

fail:
    ml_live_movie_close(movie,0);
    errno=ENOTSUP;
    return NULL;
}

int ml_live_movie_append(struct ml_live_movie *movie,const struct ml_live_au *unit,
                         uint64_t pts_ns,uint64_t duration_ns) {
    if(unit->size>MUX_QUEUE_LIMIT) {
        errno=ENOBUFS;
        return -1;
    }
    const struct timespec pause={.tv_nsec=2000000};
    for(unsigned i=0;movie->level(movie->src)>MUX_QUEUE_LIMIT-unit->size;i++) {
        if(i>=300) {
            errno=ENOBUFS;
            return -1;
        }
        nanosleep(&pause,NULL);
    }
    void *buffer=movie->new_buffer(NULL,unit->size,NULL);
    if(!buffer)return -1;
    if(movie->fill(buffer,0,unit->data,unit->size)!=unit->size) {
        movie->buffer_unref(buffer);
        errno=EIO;
        return -1;
    }
    memcpy((unsigned char *)buffer+GST_PTS_OFFSET,&pts_ns,sizeof(pts_ns));
    memcpy((unsigned char *)buffer+GST_DTS_OFFSET,&pts_ns,sizeof(pts_ns));
    memcpy((unsigned char *)buffer+GST_DURATION_OFFSET,&duration_ns,sizeof(duration_ns));
    if(movie->push(movie->src,buffer)==0)return 0;
    errno=EIO;
    return -1;
}

int ml_live_movie_close(struct ml_live_movie *movie,int finish) {
    if(!movie)return 0;
    int result=0;
    if(finish) {
        if(movie->eos(movie->src)!=0)result=-1;
        else {
            void *message=movie->poll(movie->bus,UINT64_C(4000000000),
                                      GST_MESSAGE_EOS|GST_MESSAGE_ERROR);
            if(!message)result=-1;
            else {
                /* GstMessageType immediately follows the GstMiniObject header. */
                unsigned kind;
                memcpy(&kind,(unsigned char *)message+0x40,sizeof(kind));
                result=kind==GST_MESSAGE_EOS?0:-1;
                movie->message_unref(message);
            }
        }
    }
    if(movie->pipeline) {
        int state=0;
        if(!movie->set_state(movie->pipeline,GST_STATE_NULL) ||
           !movie->get_state(movie->pipeline,&state,NULL,UINT64_C(1000000000)) ||
           state!=GST_STATE_NULL)result=-1;
        if(movie->bus)movie->unref(movie->bus);
        if(movie->sink)movie->unref(movie->sink);
        if(movie->src)movie->unref(movie->src);
        movie->unref(movie->pipeline);
    }
    free(movie);
    if(result)errno=EIO;
    return result;
}
