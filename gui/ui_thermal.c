/* AC204 thermal load, not a prediction of time remaining. All file I/O is
 * done by the existing status worker, never on the EW rendering thread. */
#define _GNU_SOURCE
#include "ui_internal.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* dji_sys temperature groups, dji.json b1cc0287…: scale raw values to
 * tenths of a degree, then compare against each group's first warning or
 * exception. camera-0/1 are SoC blocks, NOT the image sensor. */
static const struct {
    const char *path;
    int divisor, limit;
} channels[] = {
    {"/dev/thermal/ntc/temp0",     10, 630},
    {"/dev/thermal/ddr/temp0",    100, 850},
    {"/dev/thermal/battery/temp0",  1, 750},
    {"/dev/thermal/tsens/temp0",  100, 950},
    {"/dev/thermal/tsens/temp1",  100, 950},
    {"/dev/thermal/tsens/temp2",  100, 950},
    {"/dev/thermal/tsens/temp3",  100, 950},
};

/* 25 C = cool reference. 100% is the first configured boundary, not
 * shutdown. No writable thermal descriptors or temperature requests. */
static int heat_percent(int tenths,int limit) {
    if(tenths<=250)return 0;
    if(tenths>=limit)return 100;
    return (tenths-250)*100/(limit-250);
}

static int channel_load(const char *text,int divisor,int limit) {
    char *end;
    errno=0;
    long n=strtol(text,&end,10);
    if(errno || end==text || (*end && strcmp(end,"\n")) || n < -300L*divisor || n > 1500L*divisor)return -1;
    return heat_percent((int)n/divisor,limit);
}

static uint32_t heat_seconds(void) {
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME,&ts);
#else
    clock_gettime(CLOCK_MONOTONIC,&ts);
#endif
    return (uint32_t)ts.tv_sec;
}

/* One coherent time/value pair; discard stale samples after suspend. */
static _Atomic uint64_t heat_sample;
void ml_sample_heat(void) {
    uint32_t now=heat_seconds();
    uint64_t last=atomic_load(&heat_sample);
    if(last && (last>>32)==now)return;
    int peak=0,missing=0;
    for(size_t i=0;i<sizeof(channels)/sizeof(*channels);i++) {
        char text[24];
        int fd=open(channels[i].path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
        ssize_t n=fd<0?-1:read(fd,text,sizeof(text)-1);
        if(fd>=0)close(fd);
        if(n<=0 || n>=(ssize_t)sizeof(text)-1){missing=1;continue;}
        text[n]=0;
        int value=channel_load(text,channels[i].divisor,channels[i].limit);
        if(value<0)missing=1;
        if(value>peak)peak=value;
    }
    /* Never display an incomplete low reading as assurance of headroom. */
    if(missing && peak<100)peak=-1;
    atomic_store(&heat_sample,((uint64_t)now<<32)|(uint32_t)(peak+1));
}

static struct {
    void *round,*font,*line,*hardware,*hardware_class,*temperature,*temperature_class;
    void (*point1)(void *,AcPoint),(*point2)(void *,AcPoint);
    void (*line_width)(void *,int32_t),(*line_color)(void *,uint32_t);
    void (*bounds)(void *,AcRect);
    void (*radius)(void *,int32_t);
    void (*color)(void *,uint32_t);
    float (*sensor)(void *);
    int (*warning)(void *);
    int ready;
} heat_ew;

void prepare_thermal_gauge(void) {
#define BIND(field,name) do {void *p=dlsym(RTLD_DEFAULT,name);if(!p)return;memcpy(&heat_ew.field,&p,sizeof(p));} while(0)
    BIND(round,"__vmt_MenuRoundRectangleComponent");
    BIND(font,"FontsSize24Default");
    BIND(line,"__vmt_ViewsLine");
    BIND(point1,"CoreLineView_OnSetPoint1");
    BIND(point2,"CoreLineView_OnSetPoint2");
    BIND(line_width,"ViewsLine_OnSetWidth");
    BIND(line_color,"ViewsLine_OnSetColor");
    BIND(bounds,"MenuRoundRectangleComponent_OnSetBounds");
    BIND(radius,"MenuRoundRectangleComponent_OnSetRadius");
    BIND(color,"MenuRoundRectangleComponent_OnSetColor");
    BIND(hardware,"DeviceSystemgHardwareTemp");
    BIND(hardware_class,"__vmt_DeviceSystemHardwareTemp");
    BIND(sensor,"DeviceSystemHardwareTemp_OnGetCameraSensor");
    BIND(temperature,"DeviceSystemgTemperature");
    BIND(temperature_class,"__vmt_DeviceSystemTemperature");
    BIND(warning,"DeviceSystemTemperature_OnGetTemperLvl");
#undef BIND
    heat_ew.ready=parameter_ew.auto_object!=NULL;
}

static int displayed_heat(uint64_t sample,uint32_t now,int sensor,int warning) {
    if(warning==1 || warning==2)return 100;
    if(!sample || now-(uint32_t)(sample>>32)>3)return -1;
    int peak=(int)(uint32_t)sample-1;
    if(sensor>0 && sensor<=1500) {
        int value=heat_percent(sensor,770);
        if(value==100 || (peak>=0 && value>peak))peak=value;
    }
    return peak;
}

/* EW colours are ABGR. A short track below the battery leaves the recording
 * timer, indicator row and parameter controls free, including on the front. */
static struct {
    void *group,*host,*fill,*number,*stem,*bulb;
    int width,last;
    uint32_t sampled;
} gauge;

static void *heat_round(void *group,AcRect r,int radius,uint32_t color) {
    void *part=ew.new_object(heat_ew.round,NULL);
    if(!part)return NULL;
    ew.add(group,part,0);
    heat_ew.bounds(part,r);
    heat_ew.radius(part,radius);
    heat_ew.color(part,color);
    return part;
}

static int create_gauge(void) {
    int track=front_display?44:70;
    void *group=ew.new_object(ew.group_class,NULL);
    if(!group)return 0;
    ew.lock(group);
    gauge.width=track+91;
    ew.bounds(group,(AcRect){0,0,gauge.width,32});
    if(!heat_round(group,(AcRect){0,0,gauge.width,32},16,0xad151515) ||
       !heat_round(group,(AcRect){12,5,20,23},4,0xfff5f5f5) ||
       !heat_round(group,(AcRect){10,15,22,27},6,0xfff5f5f5) ||
       !heat_round(group,(AcRect){29,12,29+track,20},4,0xff575757))goto fail;
    gauge.stem=heat_round(group,(AcRect){14,9,18,22},2,0xffffffff);
    gauge.bulb=heat_round(group,(AcRect){12,17,20,25},4,0xffffffff);
    gauge.fill=heat_round(group,(AcRect){29,12,29+track,20},4,0xffffffff);
    /* AC204's subset font drops '%'. Draw the unit from EW primitives so
     * the reading cannot be mistaken for temperature in degrees. */
    int x=gauge.width-23;
    if(!heat_round(group,(AcRect){x,8,x+5,13},2,0xffffffff) ||
       !heat_round(group,(AcRect){x+8,19,x+13,24},2,0xffffffff))goto fail;
    void *slash=ew.new_object(heat_ew.line,NULL);
    if(!slash)goto fail;
    ew.add(group,slash,0);
    heat_ew.point1(slash,(AcPoint){x+12,8});
    heat_ew.point2(slash,(AcPoint){x+1,24});
    heat_ew.line_width(slash,2);
    heat_ew.line_color(slash,0xffffffff);
    gauge.number=ew.new_object(ew.text_class,NULL);
    if(!gauge.stem || !gauge.bulb || !gauge.fill || !gauge.number)goto fail;
    ew.add(group,gauge.number,0);
    ew.bounds(gauge.number,(AcRect){track+30,0,x-2,32});
    ew.text_font(gauge.number,ew.load_resource(heat_ew.font,ew.font_class));
    ew.text_alignment(gauge.number,0x14);
    ew.text_color(gauge.number,0xffffffff);
    gauge.group=group;
    gauge.last=-2;
    return 1;
fail:
    ew.unlock(group);
    return 0;
}

void update_thermal_gauge(void *liveview,int32_t *changed) {
    if(!heat_ew.ready)return;
    AcRect area=liveview?bounds_of(liveview):(AcRect){0};
    int width=area.x2-area.x1,height=area.y2-area.y1;
    if(!liveview || width<300 || height<240 || !(int_at(liveview,VIEW_FLAGS)&FLAG_VISIBLE))liveview=NULL;
    if(gauge.host && (liveview!=gauge.host || pointer_at(gauge.group,VIEW_PARENT)!=gauge.host)) {
        if(pointer_at(gauge.group,VIEW_PARENT)==gauge.host)ew.remove(gauge.host,gauge.group);
        ew.unlock(gauge.host);
        gauge.host=NULL;
        if(changed)*changed=1;
    }
    if(!liveview || (!gauge.group && !create_gauge()))return;
    int right=width-16;
    AcRect r={right-gauge.width,58,right,90};
    AcRect old=bounds_of(gauge.group);
    if(!gauge.host || memcmp(&r,&old,sizeof(r))) {
        ew.bounds(gauge.group,r);
        if(!gauge.host) {
            ew.lock(liveview);
            ew.add(liveview,gauge.group,0);
            gauge.host=liveview;
        }
        if(changed)*changed=1;
    }
    uint32_t now=heat_seconds();
    if(now==gauge.sampled && gauge.last!=-2)return;
    gauge.sampled=now;
    /* Only consume the native UI's cached values; do not enable debug mode
     * or issue hardware polls to the camera system. */
    void *hw=parameter_ew.auto_object(heat_ew.hardware,heat_ew.hardware_class);
    void *state=parameter_ew.auto_object(heat_ew.temperature,heat_ew.temperature_class);
    float celsius=hw?heat_ew.sensor(hw):0;
    int sensor=celsius>0 && celsius<=150?(int)(celsius*10+0.5f):0;
    int warning=state?heat_ew.warning(state):-1;
    int value=displayed_heat(atomic_load(&heat_sample),now,sensor,warning);
    atomic_store(&ml_status.thermal_sensor,sensor);
    atomic_store(&ml_status.thermal_warning,warning);
    atomic_store(&ml_status.thermal_load,value);
    if(value==gauge.last)return;
    gauge.last=value;
    uint32_t color=value<0?0xffaaaaaa:value>=90?0xff4941ff:value>=75?0xff32baff:0xff78e245;
    heat_ew.color(gauge.stem,color);
    heat_ew.color(gauge.bulb,color);
    heat_ew.color(gauge.fill,color);
    int pixels=(value*(gauge.width-91)+50)/100;
    ew.group_visible(gauge.fill,pixels>0);
    if(pixels>0) {
        heat_ew.bounds(gauge.fill,(AcRect){29,12,29+pixels,20});
        heat_ew.radius(gauge.fill,pixels<8?pixels/2:4);
    }
    char label[12]="--";
    if(value>=0)snprintf(label,sizeof(label),"%d",value);
    ew.text_string(gauge.number,string(label));
    if(changed)*changed=1;
}
