"""Fill a short shutter gap while retaining the original Live Photo clock."""
import ctypes as C
import os
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from live_photo_timeline import read_spool, shutter_gaps

P, I, U, Q, Z, B = C.c_void_p, C.c_int, C.c_uint, C.c_uint64, C.c_size_t, C.c_char_p
CORE = C.CDLL("libgstreamer-1.0.so.0", mode=os.RTLD_GLOBAL)
APP = C.CDLL("libgstapp-1.0.so.0", mode=os.RTLD_GLOBAL)
VIDEO = C.CDLL("libgstvideo-1.0.so.0", mode=os.RTLD_GLOBAL)
GLIB = C.CDLL("libgobject-2.0.so.0")
CADENCE = 33_333_333


def api(lib, name, args, result):
    f = getattr(lib, name)
    f.argtypes, f.restype = args, result
    return f


class Map(C.Structure):
    _fields_ = [("memory", P), ("flags", I), ("data", P), ("size", Z), ("maximum", Z),
                ("user", P * 4), ("reserved", P * 4)]


class Layout(C.Structure):
    _fields_ = [("meta_flags", U), ("info", P), ("buffer", P), ("flags", U), ("format", I),
                ("id", I), ("width", U), ("height", U), ("planes", U),
                ("offset", Z * 4), ("stride", I * 4)]


class Codec:
    def __init__(self, name):
        error = P()
        self.pipe = api(CORE,"gst_parse_launch",[B,C.POINTER(P)],P)(name.encode(),C.byref(error))
        if not self.pipe or error:
            raise RuntimeError(f"invalid GStreamer pipeline {name}")
        self.find = api(CORE,"gst_bin_get_by_name",[P,B],P)
        self.state = api(CORE,"gst_element_set_state",[P,I],I)
        self.unref = api(CORE,"gst_object_unref",[P],None)
        self.objects = []
        self.bus = self.own(api(CORE,"gst_element_get_bus",[P],P)(self.pipe))
        self.poll = api(CORE,"gst_bus_timed_pop_filtered",[P,Q,U],P)
        self.msg_unref = api(CORE,"gst_message_unref",[P],None)

    def own(self, p):
        if not p:
            raise RuntimeError("missing GStreamer object")
        self.objects.append(p)
        return p

    def get(self, name):
        return self.own(self.find(self.pipe, name.encode()))

    def start(self):
        if not self.state(self.pipe,4):
            raise RuntimeError("GStreamer start failed")

    def check(self, wait_ns=0, expected=None):
        message = self.poll(self.bus,wait_ns,3)
        if message:
            try:
                kind = U.from_address(message+0x40).value
                if kind != expected:
                    raise RuntimeError(f"GStreamer exited with message {kind}")
            finally:
                self.msg_unref(message)
        elif expected:
            raise RuntimeError("GStreamer EOS timed out")

    def close(self):
        self.state(self.pipe,1)
        for p in reversed(self.objects):
            self.unref(p)
        self.unref(self.pipe)


def fill(spool, source, target, library):
    os.environ.update(GST_PLUGIN_SYSTEM_PATH_1_0="", GST_PLUGIN_PATH_1_0="",
                      GST_REGISTRY="/dev/null", GST_REGISTRY_UPDATE="no")
    api(CORE,"gst_init",[P,P],None)(None,None)
    for name in ("coreelements","app","isomp4","videoparsersbad","djicamc2vdec","djicamc2venc"):
        library_path=f"/usr/lib/gstreamer-1.0/libgst{name}.so".encode()
        plugin=api(CORE,"gst_plugin_load_file",[B,P],P)(library_path,None)
        if not plugin:
            raise RuntimeError(f"unavailable plugin {name}")
        api(CORE,"gst_object_unref",[P],None)(plugin)

    with open(source, "xb") as encoded:
        still, leading, _, pts = read_spool(spool, encoded)
    gaps = shutter_gaps(pts, leading + still)
    if not gaps:
        raise ValueError("no shutter gap to repair")

    setter = api(GLIB,"g_object_set",[P,B],None)
    src = Codec('filesrc name=media ! h265parse ! '
                'video/x-h265,stream-format=byte-stream,alignment=au ! djicamc2vdec ! '
                'video/x-raw,format=NV12 ! appsink name=decoded sync=false async=false '
                'max-buffers=2 enable-last-sample=false')
    setter(src.get("media"),b"location",C.c_char_p(os.fsencode(source)),P())
    reader = src.get("decoded")
    pull=api(APP,"gst_app_sink_try_pull_sample",[P,Q],P)
    sample_unref=api(CORE,"gst_sample_unref",[P],None)
    sample_buffer=api(CORE,"gst_sample_get_buffer",[P],P)
    sample_caps=api(CORE,"gst_sample_get_caps",[P],P)
    structure=api(CORE,"gst_caps_get_structure",[P,U],P)
    caps_int=api(CORE,"gst_structure_get_int",[P,B,C.POINTER(I)],I)
    meta=api(VIDEO,"gst_buffer_get_video_meta",[P],C.POINTER(Layout))
    video_format=api(VIDEO,"gst_video_format_from_string",[B],I)(b"NV12")
    add_meta=api(VIDEO,"gst_buffer_add_video_meta_full",[P,U,I,U,U,U,C.POINTER(Z),C.POINTER(I)],P)
    map_buffer=api(CORE,"gst_buffer_map",[P,C.POINTER(Map),I],I)
    unmap=api(CORE,"gst_buffer_unmap",[P,C.POINTER(Map)],None)
    allocate=api(CORE,"gst_buffer_new_allocate",[P,Z,P],P)
    buffer_fill=api(CORE,"gst_buffer_fill",[P,Z,P,Z],Z)
    buffer_unref=api(CORE,"gst_buffer_unref",[P],None)
    push=api(APP,"gst_app_src_push_buffer",[P,P],I)
    eos=api(APP,"gst_app_src_end_of_stream",[P],I)
    level=api(APP,"gst_app_src_get_current_level_buffers",[P],Q)
    lib=C.CDLL(library)
    fit=api(lib,"ml_motion_fit",[P,P,U,U],P)
    render=api(lib,"ml_motion_render",[P,P,P,U,P],None)
    free=api(lib,"ml_motion_free",[P],None)

    def memory():
        with open("/proc/meminfo") as f:
            return int(next(line for line in f if line.startswith("MemAvailable:")).split()[1])

    def read(surface,dest,width,height):
        buf=sample_buffer(surface)
        if not buf:
            raise RuntimeError("decoder delivered no data")
        mapped=Map()
        if not map_buffer(buf,C.byref(mapped),1):
            raise RuntimeError("NV12 map failed")
        try:
            layout=meta(buf)
            if layout:
                layout=layout.contents
                if (layout.width,layout.height,layout.planes)!=(width,height,2):
                    raise RuntimeError("unsupported NV12 layout")
                offset,stride=layout.offset,layout.stride
            else:
                if mapped.size != width * height * 3 // 2:
                    raise RuntimeError("decoder did not describe its NV12 stride")
                offset,stride=(0,width*height),(width,width)
            for plane,rows in enumerate((height,height//2)):
                if stride[plane]<width or offset[plane]+stride[plane]*(rows-1)+width>mapped.size:
                    raise RuntimeError("truncated NV12 output")
                base=C.addressof(dest)+(width*height if plane else 0)
                if stride[plane]==width:
                    C.memmove(base,mapped.data+offset[plane],width*rows)
                else:
                    for y in range(rows):
                        C.memmove(base+y*width,mapped.data+offset[plane]+y*stride[plane],width)
        finally:
            unmap(buf,C.byref(mapped))

    sink=None
    inserted=0
    minimum=memory()
    started=time.monotonic()
    try:
        src.start()
        for frame,(point,duration) in enumerate(pts):
            sample=pull(reader,1_500_000_000)
            if not sample:
                raise RuntimeError(f"decoder delivered {frame} of {len(pts)} frames")
            try:
                if not sink:
                    width,height=I(),I()
                    caps=structure(sample_caps(sample),0)
                    if not caps_int(caps,b"width",C.byref(width)) or not caps_int(caps,b"height",C.byref(height)):
                        raise RuntimeError("missing NV12 geometry")
                    w,h=width.value,height.value
                    if w<32 or h<32 or w>1280 or h>720 or (w|h)%4:
                        raise RuntimeError("unsupported NV12 geometry")
                    size=w*h*3//2
                    positions=(Z*4)(0,w*h,0,0)
                    strides=(I*4)(w,w,0,0)
                    previous,current,synthetic=[(C.c_uint8*size)() for _ in range(3)]
                    sink=Codec(f'appsrc name=frames format=time max-buffers=3 max-bytes=0 block=false '
                               f'caps="video/x-raw,format=NV12,width={w},height={h},framerate=30/1" '
                               '! djicamc2venc b-frames=0 control-rate=1 target-bitrate=6000000 '
                               'idr-interval=15 ! video/x-h265,alignment=au,stream-format=byte-stream '
                               '! h265parse ! video/x-h265,alignment=au,stream-format=hvc1 '
                               '! qtmux ! filesink name=movie sync=false async=false')
                    setter(sink.get("movie"),b"location",C.c_char_p(os.fsencode(target)),P())
                    writer=sink.get("frames")
                    sink.start()
                read(sample,current,w,h)
            finally:
                sample_unref(sample)

            def write(data,stamp,length):
                deadline=time.monotonic()+0.7
                while level(writer)>=3:
                    sink.check()
                    if time.monotonic()>deadline:
                        raise RuntimeError("codec backpressure exceeded")
                    time.sleep(0.001)
                buf=allocate(None,size,None)
                if not buf:
                    raise MemoryError("NV12 allocation failed")
                if not add_meta(buf,0,video_format,w,h,2,positions,strides) or buffer_fill(buf,0,data,size)!=size:
                    buffer_unref(buf)
                    raise RuntimeError("NV12 input copy failed")
                for at,value in ((0x48,stamp),(0x50,stamp),(0x58,length)):
                    Q.from_address(buf+at).value=value
                if push(writer,buf)!=0:
                    raise RuntimeError("encoder appsrc push failed")

            if frame-1 in gaps:
                before, visible_duration = pts[frame-1]
                largest=point-before
                segments=(largest+CADENCE//2)//CADENCE
                field=fit(previous,current,w,h)
                if not field:
                    raise RuntimeError("motion fit failed")
                try:
                    first_offset=min(largest//segments,visible_duration)
                    write(previous,before,first_offset)
                    for i in range(1,segments):
                        from_start=largest*i//segments
                        if from_start>=visible_duration:
                            break
                        length=min(visible_duration,largest*(i+1)//segments)-from_start
                        render(field,previous,current,(256*i+segments//2)//segments,synthetic)
                        write(synthetic,before+from_start,length)
                        inserted+=1
                finally:
                    free(field)
            if duration and frame not in gaps:
                write(current,point,duration)
            previous,current=current,previous
            if frame%4==0:
                minimum=min(minimum,memory())
                if minimum<750000 or int(Path("/sys/class/thermal/thermal_zone60/temp").read_text())>=62000:
                    raise RuntimeError(f"codec resource gate: {minimum} KiB")
                sink.check()
        extra = pull(reader, 150_000_000)
        if extra:
            sample_unref(extra)
            raise RuntimeError("decoder delivered more frames than the spool")
        if eos(writer)!=0:
            raise RuntimeError("encoder EOS failed")
        sink.check(3_000_000_000,expected=1)
        print(f"decoded={len(pts)} inserted={inserted} width={w} height={h} minimum_kib={minimum} elapsed={time.monotonic()-started:.3f}")
    finally:
        src.close()
        if sink:
            sink.close()


if __name__=="__main__":
    os.environ.setdefault("XDG_RUNTIME_DIR", "/run/user/root")
    fill(*sys.argv[1:])
