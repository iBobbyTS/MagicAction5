"""Encode still images with the camera's hardware HEVC encoder."""
import ctypes as C
import os
import signal
import stat
import struct
import sys
import time
from uuid import UUID

P, I, U, U64, Z, B = C.c_void_p, C.c_int, C.c_uint, C.c_uint64, C.c_size_t, C.c_char_p
ROOT = "/usr/lib/"
GRID_LAYOUT = {
    (3648, 2736): (4, 4),
    (4000, 2256): (5, 3),
    (7296, 4104): (8, 6),
    (7296, 5472): (8, 8),
    (8000, 4512): (8, 6),
}
MIN_ENCODING_KIB = 730_000
# Decoder setup, encoder state, the three GBM tiles and compressed output.
ENCODER_HEADROOM_KIB = 61_440
STRIPED_ENCODER_HEADROOM_KIB = 36_864
EXIF_READ_LIMIT = 1024**2
core = C.CDLL(ROOT+"libgstreamer-1.0.so.0", mode=os.RTLD_GLOBAL)
app = C.CDLL(ROOT+"libgstapp-1.0.so.0", mode=os.RTLD_GLOBAL)
video = C.CDLL(ROOT+"libgstvideo-1.0.so.0", mode=os.RTLD_GLOBAL)
qti = C.CDLL(ROOT+"libgstqtivideobase.so", mode=os.RTLD_GLOBAL)
glib = C.CDLL(ROOT+"libglib-2.0.so.0")
libc = C.CDLL(None)

def fn(name,args,result=I,library=core):
    f=getattr(library,name)
    f.argtypes=args
    f.restype=result
    return f

class Map(C.Structure):
    _fields_=[("memory",P),("flags",I),("data",P),("size",Z),("max",Z),("user",P*4),("abi",P*4)]

class Layout(C.Structure):
    _fields_=[("meta_flags",U),("info",P),("buffer",P),("flags",U),("format",I),
              ("id",I),("width",U),("height",U),("planes",U),("offsets",Z*4),("strides",I*4)]

class Tile(C.Structure):
    _fields_=[("data",P),("bytes",Z)]

def pointer_at(buf,offset):
    return (C.c_uint64).from_address(buf+offset)

def memory():
    with open("/proc/meminfo") as stream:
        return int(next(row.split()[1] for row in stream if row.startswith("MemAvailable:")))

def encode(planes,width,height,output,packer,tiff,rotation,next_stripe=None,*,chroma_order=None):
    cols,rows=GRID_LAYOUT[width,height]
    w,h=width//cols,height//rows
    fn("gst_init",[P,P],None)(None,None)
    for name in ("libgstcoreelements.so","libgstapp.so","libgstdjicamc2venc.so","libgstvideoparsersbad.so"):
        error=P()
        plugin=fn("gst_plugin_load_file",[B,C.POINTER(P)],P)((ROOT+"gstreamer-1.0/"+name).encode(),C.byref(error))
        assert plugin and not error.value, name
        fn("gst_object_unref",[P],None)(plugin)
    capstr=f"video/x-raw(memory:GBM),format=NV12,width={w},height={h},framerate=30/1,compression=none"
    launch=(f'appsrc name=in format=time is-live=true block=false caps="{capstr}" ! '
            'djicamc2venc b-frames=0 idr-interval=0 target-bitrate=24000000 ! '
            'video/x-h265,profile=main,stream-format=byte-stream,alignment=au ! '
            'h265parse config-interval=-1 ! video/x-h265,stream-format=byte-stream,alignment=au ! '
            'appsink name=out sync=false async=false enable-last-sample=false max-buffers=4')
    error=P()
    pipeline=fn("gst_parse_launch",[B,C.POINTER(P)],P)(launch.encode(),C.byref(error))
    assert pipeline and not error.value
    get=fn("gst_bin_get_by_name",[P,B],P)
    source_element,sink=get(pipeline,b"in"),get(pipeline,b"out")
    caps=fn("gst_caps_from_string",[B],P)(capstr.encode())
    pool=fn("gst_image_buffer_pool_new",[B],P,qti)(b"GstBufferPoolTypeGbmMemory")
    cfg=fn("gst_buffer_pool_get_config",[P],P)(pool)
    assert source_element and sink and caps and pool and cfg
    fn("gst_buffer_pool_config_set_params",[P,P,U,U,U],None)(cfg,caps,w*h*3//2,0,3)
    fn("gst_buffer_pool_config_add_option",[P,B],None)(cfg,b"GstBufferPoolOptionVideoMeta")
    assert fn("gst_buffer_pool_set_config",[P,P])(pool,cfg)
    set_active=fn("gst_buffer_pool_set_active",[P,I])
    state=fn("gst_element_set_state",[P,I])
    unref=fn("gst_object_unref",[P],None)
    packer_api=C.CDLL(packer,use_errno=True)
    interleave=fn("ml_heif_interleave_chroma",[P,P,P,Z],None,packer_api)
    swap = fn("swab", [P, P, C.c_ssize_t], None, libc) if chroma_order == "NV21" else None
    pull=fn("gst_app_sink_try_pull_sample",[P,U64],P,app)
    push=fn("gst_app_src_push_buffer",[P,P],I,app)
    encoded=[]
    submitted=0
    minimum=memory()
    def read(timeout):
        sample=pull(sink,timeout)
        if not sample:return False
        try:
            data=fn("gst_sample_get_buffer",[P],P)(sample)
            size=fn("gst_buffer_get_size",[P],Z)(data)
            assert 0<size<=1024**2
            pts=pointer_at(data,0x48).value
            assert abs(pts-len(encoded)*1000000000//30)<=1000,(pts,len(encoded))
            payload=(C.c_ubyte*size)()
            assert fn("gst_buffer_extract",[P,Z,P,Z],Z)(data,0,payload,size)==size
            encoded.append(payload)
            return True
        finally:
            fn("gst_sample_unref",[P],None)(sample)
    assert set_active(pool,1)
    try:
        assert state(pipeline,4)
        for y in range(rows):
            start_line=y*h
            if next_stripe is not None:
                next_stripe()
                start_line=0
            for x in range(cols):
                if submitted-len(encoded)>=3 and not read(1200000000):
                    raise RuntimeError("tile encoder did not return a queued frame")
                frame=P()
                assert fn("gst_buffer_pool_acquire_buffer",[P,C.POINTER(P),P])(pool,C.byref(frame),None)==0
                m=Map()
                try:
                    layout=fn("gst_buffer_get_video_meta",[P],C.POINTER(Layout),video)(frame).contents
                    assert (layout.width,layout.height,layout.planes)==(w,h,2)
                    assert fn("gst_buffer_map",[P,C.POINTER(Map),I])(frame,C.byref(m),2)
                    for line in range(h):
                        begin=(start_line+line)*width+x*w
                        at=layout.offsets[0]+line*layout.strides[0]
                        assert at+w<=m.size
                        C.memmove(m.data+at,planes[0]+begin,w)
                    for line in range(h//2):
                        at=layout.offsets[1]+line*layout.strides[1]
                        assert at+w<=m.size
                        if chroma_order:
                            begin=(start_line//2+line)*width+x*w
                            if swap is None:
                                C.memmove(m.data+at,planes[1]+begin,w)
                            else:
                                swap(planes[1]+begin,m.data+at,w)
                        else:
                            begin=(start_line//2+line)*(width//2)+x*w//2
                            interleave(m.data+at,planes[1]+begin,planes[2]+begin,w//2)
                    fn("gst_buffer_unmap",[P,C.POINTER(Map)],None)(frame,C.byref(m))
                    m.data=None
                    pts=submitted*1000000000//30
                    pointer_at(frame.value,0x48).value=pts
                    pointer_at(frame.value,0x50).value=pts
                    pointer_at(frame.value,0x58).value=33333333
                    value=frame
                    frame=P()
                    assert push(source_element,value)==0
                    submitted+=1
                finally:
                    if m.data:
                        fn("gst_buffer_unmap",[P,C.POINTER(Map)],None)(frame,C.byref(m))
                    if frame:
                        fn("gst_buffer_unref",[P],None)(frame)
                minimum=min(minimum,memory())
                assert minimum>=MIN_ENCODING_KIB,minimum
                read(70000000)
        assert fn("gst_app_src_end_of_stream",[P],I,app)(source_element)==0
        until=time.monotonic()+5
        while len(encoded)<submitted and time.monotonic()<until:
            read(150000000)
        assert len(encoded)==cols*rows,(len(encoded),submitted)
    finally:
        state(pipeline,1)
        set_active(pool,0)
        for obj in (source_element,sink,pool,pipeline):unref(obj)
        fn("gst_caps_unref",[P],None)(caps)
    print("hardware tiles",len(encoded),"coded_bytes",sum(len(x) for x in encoded),"min_kib",minimum,flush=True)
    tile_array=(Tile*len(encoded))(*[Tile(C.addressof(x),len(x)) for x in encoded])
    handle=fn("fopen",[B,B],P,libc)(os.fsencode(output),b"wbx")
    assert handle
    try:
        table=C.create_string_buffer(tiff) if tiff else None
        result=fn("ml_heif_write_grid_exif",[P,C.POINTER(Tile),U,U,U,U,U,P,P,Z],I,packer_api)(
            handle,tile_array,cols,rows,width,height,rotation,None,table,len(tiff))
        if result:raise OSError(C.get_errno(),"tile HEIF")
    finally:
        assert fn("fclose",[P],I,libc)(handle)==0


def normalize_exif_tiff(data):
    tiff = bytearray(data)
    if len(tiff) < 8 or tiff[:2] not in (b"II", b"MM"):
        raise ValueError("invalid Exif TIFF header")
    endian = "<" if tiff[:2] == b"II" else ">"
    magic, offset = struct.unpack_from(endian + "HI", tiff, 2)
    if magic != 42 or not 8 <= offset <= len(tiff) - 2:
        raise ValueError("invalid Exif directory")
    count, = struct.unpack_from(endian + "H", tiff, offset)
    end = offset + 2 + 12 * count
    if end + 4 > len(tiff):
        raise ValueError("invalid Exif directory")
    for entry in range(offset + 2, end, 12):
        tag, kind, n = struct.unpack_from(endian + "HHI", tiff, entry)
        if tag != 0x112:
            continue
        if kind != 3 or n != 1:
            raise ValueError("invalid Exif orientation")
        orientation, = struct.unpack_from(endian + "H", tiff, entry + 8)
        rotation = {1: 0, 3: 2, 6: 3, 8: 1}.get(orientation)
        if rotation is None:
            raise ValueError("unsupported mirrored Exif orientation")
        struct.pack_into(endian + "H", tiff, entry + 8, 1)
        return bytes(tiff), rotation
    return bytes(tiff), 0


def jpeg_exif(jpeg):
    if not jpeg.startswith(b"\xff\xd8"):
        raise ValueError("invalid JPEG header")
    pos=2
    while pos+4<=min(len(jpeg),EXIF_READ_LIMIT) and jpeg[pos]==255:
        marker=jpeg[pos+1]
        if marker==0xda:break
        length=struct.unpack_from(">H",jpeg,pos+2)[0]
        if length<2 or pos+length+2>len(jpeg):break
        if marker==0xe1 and jpeg[pos+4:pos+10]==b"Exif\0\0":
            return normalize_exif_tiff(jpeg[pos+10:pos+length+2])
        pos+=length+2
    return b"",0


def encode_semiplanar(stream, out, packer, width, height, chroma_order, exif=b"", rotation=0):
    """Read a packed NV12 or NV21 frame in one tile row at a time."""
    if (width, height) not in GRID_LAYOUT:
        raise ValueError("unsupported uncompressed still size")
    info = os.fstat(stream.fileno())
    luma = width * height
    if not stat.S_ISREG(info.st_mode) or info.st_size != luma * 3 // 2:
        raise ValueError("incorrect packed YUV size")
    _, rows = GRID_LAYOUT[width, height]
    stripe = luma // rows
    minimum = MIN_ENCODING_KIB + STRIPED_ENCODER_HEADROOM_KIB + (stripe * 3 // 2 + 1023) // 1024
    if memory() < minimum:
        raise RuntimeError(f"{chroma_order} HEIC needs {minimum} KiB before encoding")
    pixels = bytearray(stripe * 3 // 2)
    mapped = (C.c_ubyte * len(pixels)).from_buffer(pixels)
    base = C.addressof(mapped)
    planes = (P * 3)(base, base + stripe, None)
    luma_rows = memoryview(pixels)[:stripe]
    chroma_rows = memoryview(pixels)[stripe:]
    row = 0

    def read_stripe():
        nonlocal row
        stream.seek(row * stripe)
        if stream.readinto(luma_rows) != stripe:
            raise ValueError("truncated YUV luma")
        stream.seek(luma + row * (stripe // 2))
        if stream.readinto(chroma_rows) != stripe // 2:
            raise ValueError("truncated YUV chroma")
        row += 1

    encode(planes, width, height, out, packer, exif, rotation, read_stripe, chroma_order=chroma_order)


def encode_jpeg(stream,out,packer):
    size=os.fstat(stream.fileno()).st_size
    if not 0<size<=16*1024**2:raise ValueError("JPEG size outside still encoder limit")
    data=stream.read(size)
    if len(data)!=size or data[:2]!=b"\xff\xd8":raise ValueError("invalid JPEG")
    tiff,rotation=jpeg_exif(data)
    decoder=C.CDLL(ROOT+"libturbojpeg.so.0")
    instance=fn("tjInitDecompress",[],P,decoder)()
    destroy=fn("tjDestroy",[P],I,decoder)
    if not instance:raise RuntimeError("JPEG decoder unavailable")
    w,h,sub,colors=I(),I(),I(),I()
    try:
        hdr=fn("tjDecompressHeader3",[P,B,C.c_ulong]+[C.POINTER(I)]*4,I,decoder)
        if hdr(instance,data,size,C.byref(w),C.byref(h),C.byref(sub),C.byref(colors)):
            raise ValueError("JPEG header could not be decoded")
        width,height=w.value,h.value
        if (width,height) not in GRID_LAYOUT or (sub.value,colors.value)!=(2,1):
            raise ValueError(f"unsupported JPEG layout {width}x{height}, {sub.value}, {colors.value}")
        striped=width*height>25_000_000
        lines=height//GRID_LAYOUT[width,height][1] if striped else height
        luma=width*lines
        headroom=STRIPED_ENCODER_HEADROOM_KIB if striped else ENCODER_HEADROOM_KIB
        minimum=MIN_ENCODING_KIB+headroom+(luma*3//2+size+1023)//1024
        deadline=time.monotonic()+8
        # The factory JPEG closes shortly before its capture buffers are released.
        available=memory()
        while available<minimum:
            if time.monotonic()>=deadline:
                raise RuntimeError(f"HEIC needs {minimum} KiB, camera has {available} KiB after capture")
            time.sleep(.12)
            available=memory()
        frame=C.create_string_buffer(luma*3//2)
        base=C.addressof(frame)
        planes=(P*3)(base,base+luma,base+luma+luma//4)
        if not striped:
            strides=(I*3)(width,width//2,width//2)
            decode=fn("tjDecompressToYUVPlanes",[P,B,C.c_ulong,C.POINTER(P),I,C.POINTER(I),I,I],I,decoder)
            if decode(instance,data,size,planes,width,strides,height,0):
                raise RuntimeError("JPEG decode failed")
    finally:
        destroy(instance)
    if not striped:
        del data
        encode(planes,width,height,out,packer,tiff,rotation)
        return
    codec=C.CDLL(packer,use_errno=True)
    start=fn("ml_heif_jpeg_open",[B,Z,U,U],P,codec)
    next_rows=fn("ml_heif_jpeg_rows",[P,U,P],I,codec)
    close=fn("ml_heif_jpeg_close",[P],None,codec)
    reader=start(data,size,width,height)
    if not reader:
        raise RuntimeError("JPEG stripe decoder could not initialize")
    try:
        def read_stripe():
            if next_rows(reader,lines,base):
                raise RuntimeError("JPEG stripe decode failed")
        encode(planes,width,height,out,packer,tiff,rotation,read_stripe)
    finally:
        close(reader)


if __name__=="__main__":
    os.environ["GST_PLUGIN_SYSTEM_PATH_1_0"]=""
    os.environ["GST_PLUGIN_PATH_1_0"]=""
    os.environ["GST_REGISTRY_UPDATE"]="no"
    source,out,packer,*dimensions=sys.argv[1:]
    semiplanar = source.startswith(("nv12-fd:", "nv21-fd:"))
    if source.startswith("jpeg-fd:") or semiplanar:
        fd=os.dup(int(source[8:]))
    else:
        fd=os.open(source,os.O_RDONLY|os.O_CLOEXEC|os.O_NOFOLLOW)
    signal.alarm(16)
    with os.fdopen(fd,"rb") as stream:
        if semiplanar:
            width,height = map(int, dimensions[:2])
            exif,rotation = b"",0
            if dimensions[2:]:
                metadata, *pairing = dimensions[2:]
                if not metadata.startswith(("exif-fd:", "tiff-fd:")):
                    raise ValueError("expected a still metadata descriptor")
                with os.fdopen(os.dup(int(metadata[8:])), "rb") as reference:
                    if metadata.startswith("tiff-fd:"):
                        data = reference.read(EXIF_READ_LIMIT + 1)
                        if len(data) > EXIF_READ_LIMIT:
                            raise ValueError("Exif TIFF exceeds metadata limit")
                        exif,rotation=normalize_exif_tiff(data)
                    else:
                        exif,rotation=jpeg_exif(reference.read(EXIF_READ_LIMIT))
                if not exif:
                    raise ValueError("原厂 JPEG 缺少 EXIF")
                if pairing:
                    identifier, = pairing
                    identifier = str(UUID(identifier)).upper()
                    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
                    from live_photo_pair import live_photo_tiff
                    exif = live_photo_tiff(identifier, exif)
            encode_semiplanar(stream, out, packer, width, height, source[:4].upper(), exif, rotation)
            if exif:
                # The grid writer places the Exif item last in mdat, with a
                # four-byte TIFF offset. Read it back before releasing the JPEG.
                expected = bytes(4) + exif
                with open(out, "rb") as encoded:
                    encoded.seek(-len(expected), os.SEEK_END)
                    if encoded.read(len(expected)) != expected:
                        raise ValueError("HEIC EXIF 写入校验失败")
                print("exif-verified", flush=True)
        elif not dimensions:
            encode_jpeg(stream,out,packer)
        else:
            raise ValueError("JPEG dimensions are read from the file")
    signal.alarm(0)
