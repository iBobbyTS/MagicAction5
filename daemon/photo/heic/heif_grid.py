"""Encode still images with the camera's hardware HEVC encoder."""
import ctypes as C
import errno
import os
from pathlib import Path
import re
import signal
import stat
import struct
import sys
import time
from contextlib import contextmanager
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
MIN_ENCODING_KIB = 700_000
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

@contextmanager
def grid_encoder(width, height, packer, *, chroma_order=None, layout=None, bit_depth=8, bitrate=24000000, auxiliary=False):
    cols, rows = layout or GRID_LAYOUT[width, height]
    w,h=width//cols,height//rows
    if bit_depth not in (8, 10) or (bit_depth == 10 and chroma_order != "NV12"):
        raise ValueError("unsupported HEIC encoder input")
    bytes_per_sample = 2 if bit_depth == 10 else 1
    pixel_format, profile = ("P010_10LE", "main-10") if bit_depth == 10 else ("NV12", "main")
    fn("gst_init",[P,P],None)(None,None)
    for name in ("libgstcoreelements.so","libgstapp.so","libgstdjicamc2venc.so","libgstvideoparsersbad.so"):
        error=P()
        plugin=fn("gst_plugin_load_file",[B,C.POINTER(P)],P)((ROOT+"gstreamer-1.0/"+name).encode(),C.byref(error))
        assert plugin and not error.value, name
        fn("gst_object_unref",[P],None)(plugin)
    capstr=f"video/x-raw(memory:GBM),format={pixel_format},width={w},height={h},framerate=30/1,compression=none"
    # AC204 defaults to disabled rate control. A target bitrate alone has no
    # effect on these all-intra pictures. Never quantize gain maps or thumbnails
    # according to the user's primary-image setting.
    qp = "" if auxiliary else os.environ.get("MAGICACTION5_HEIC_QP", "")
    if qp and (not qp.isascii() or not qp.isdecimal() or not 1 <= int(qp) <= 51):
        raise ValueError("invalid HEIC quantizer")
    quant = f"quant-i-frames={int(qp)} " if qp else ""
    launch=(f'appsrc name=in format=time is-live=true block=false caps="{capstr}" ! '
            f'djicamc2venc {quant}b-frames=0 idr-interval=0 target-bitrate={bitrate} ! '
            f'video/x-h265,profile={profile},stream-format=byte-stream,alignment=au ! '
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
    fn("gst_buffer_pool_config_set_params",[P,P,U,U,U],None)(cfg,caps,w*h*3//2*bytes_per_sample,0,3)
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
    sequence = 0
    # Keep the previous access-unit ceiling for the ordinary grid. A larger
    # tile can use a larger access unit without increasing the picture cap.
    tile_budget = 1024**2 if layout is None else 4 * 1024**2
    picture_budget = 64 * 1024**2

    def encode_tiles(planes, next_stripe=None, *, final=False):
        nonlocal sequence
        first_tile = sequence
        encoded = []
        submitted = 0
        minimum = memory()
        coded_bytes = 0

        def read(timeout):
            nonlocal coded_bytes
            sample=pull(sink,timeout)
            if not sample:return False
            try:
                data=fn("gst_sample_get_buffer",[P],P)(sample)
                size=fn("gst_buffer_get_size",[P],Z)(data)
                if not 0 < size <= tile_budget or coded_bytes + size > picture_budget:
                    raise ValueError("hardware encoder access unit exceeds the image budget")
                pts=pointer_at(data,0x48).value
                assert abs(pts-(first_tile+len(encoded))*1000000000//30)<=1000,(pts,len(encoded))
                payload=(C.c_ubyte*size)()
                assert fn("gst_buffer_extract",[P,Z,P,Z],Z)(data,0,payload,size)==size
                encoded.append(payload)
                coded_bytes += size
                return True
            finally:
                fn("gst_sample_unref",[P],None)(sample)
        tile_row_bytes = w * bytes_per_sample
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
                        begin=((start_line+line)*width+x*w)*bytes_per_sample
                        at=layout.offsets[0]+line*layout.strides[0]
                        assert at+tile_row_bytes<=m.size
                        C.memmove(m.data+at,planes[0]+begin,tile_row_bytes)
                    for line in range(h//2):
                        at=layout.offsets[1]+line*layout.strides[1]
                        assert at+tile_row_bytes<=m.size
                        if chroma_order:
                            begin=((start_line//2+line)*width+x*w)*bytes_per_sample
                            if swap is None:
                                C.memmove(m.data+at,planes[1]+begin,tile_row_bytes)
                            else:
                                swap(planes[1]+begin,m.data+at,w)
                        else:
                            begin=(start_line//2+line)*(width//2)+x*w//2
                            interleave(m.data+at,planes[1]+begin,planes[2]+begin,w//2)
                    fn("gst_buffer_unmap",[P,C.POINTER(Map)],None)(frame,C.byref(m))
                    m.data=None
                    pts=(first_tile+submitted)*1000000000//30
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
        if final:
            assert fn("gst_app_src_end_of_stream",[P],I,app)(source_element)==0
        until=time.monotonic()+5
        while len(encoded)<submitted and time.monotonic()<until:
            read(150000000)
        assert len(encoded)==cols*rows,(len(encoded),submitted)
        sequence += submitted
        print("hardware tiles", len(encoded), "coded_bytes", coded_bytes, "min_kib", minimum, flush=True)
        return encoded

    try:
        assert set_active(pool,1)
        assert state(pipeline,4)
        yield encode_tiles
    finally:
        state(pipeline,1)
        set_active(pool,0)
        for obj in (source_element,sink,pool,pipeline):unref(obj)
        fn("gst_caps_unref",[P],None)(caps)


def write_grid(encoded, width, height, output, packer, tiff, rotation, *, layout=None, gain=None, thumbnail=None):
    cols, rows = layout or GRID_LAYOUT[width, height]
    packer_api = C.CDLL(packer, use_errno=True)
    tile_array=(Tile*len(encoded))(*[Tile(C.addressof(x),len(x)) for x in encoded])
    handle=fn("fopen",[B,B],P,libc)(os.fsencode(output),b"wbx")
    assert handle
    try:
        table=C.create_string_buffer(tiff) if tiff else None
        thumb = Tile(C.addressof(thumbnail), len(thumbnail)) if thumbnail is not None else None
        if gain is not None:
            tile = Tile(C.addressof(gain),len(gain))
            writer=fn("ml_heif_write_hdr_grid",[P,C.POINTER(Tile),U,U,U,U,U,P,Z,C.POINTER(Tile),C.POINTER(Tile)],I,packer_api)
            result=writer(handle,tile_array,cols,rows,width,height,rotation,table,len(tiff),C.byref(tile),
                          C.byref(thumb) if thumb is not None else None)
        elif thumb is not None:
            result=fn("ml_heif_write_grid_thumbnail",[P,C.POINTER(Tile),U,U,U,U,U,P,Z,C.POINTER(Tile)],I,packer_api)(
                handle,tile_array,cols,rows,width,height,rotation,table,len(tiff),C.byref(thumb))
        else:
            result=fn("ml_heif_write_grid_exif",[P,C.POINTER(Tile),U,U,U,U,U,P,P,Z],I,packer_api)(
                handle,tile_array,cols,rows,width,height,rotation,None,table,len(tiff))
        if result:raise OSError(C.get_errno(),"tile HEIF")
    finally:
        assert fn("fclose",[P],I,libc)(handle)==0


def encode_raw_hdr(raw, settings, width, height, output, packer, tiff, rotation, *, thumbnail=False):
    _, rows = GRID_LAYOUT[width, height]
    lines = height // rows
    samples = width * lines
    map_width, map_height = width//4, height//4
    map_samples = map_width*map_height
    expected = 8192 + width*height*2
    info = os.fstat(raw)
    if not stat.S_ISREG(info.st_mode) or info.st_size != ((expected + 4095) & ~4095):
        raise ValueError("HDR RAW 的大小与照片尺寸不一致")
    config_type = C.c_float * (13 + 13*17*3)
    if len(settings) != C.sizeof(config_type):
        raise ValueError("HDR RAW 校准无效")
    # Keep the ctypes owner alive until the last stripe has been rendered.
    params = config_type.from_buffer_copy(settings)
    config = C.addressof(params)
    stripe = (C.c_uint16 * (samples*3//2))()
    gain_plane = (C.c_uint16 * (map_samples*3//2))()
    stripe_at, gain_at = C.addressof(stripe), C.addressof(gain_plane)
    api = C.CDLL(packer, use_errno=True)
    render = fn("ml_heif_render_hdr_stripe",[P,U,U,U,U,P,P,P,C.c_float,P,P,P],I,api)
    finish = fn("ml_heif_finish_hdr_map",[P,P,U],None,api)
    small = Thumbnail(width, height) if thumbnail else None
    start = 0
    mapping = fn("mmap",[P,Z,I,I,I,C.c_long],P,libc)(None,expected,1,2,raw,0)
    if mapping == P(-1).value:
        raise OSError("HDR RAW 缓冲映射失败")
    try:
        address = mapping + 8192
        white = params[12]
        page_size = os.sysconf("SC_PAGESIZE")
        discard = fn("madvise",[P,Z,I],I,libc)

        def next_stripe():
            nonlocal start
            if memory() < MIN_ENCODING_KIB:
                raise RuntimeError("HDR RAW 渲染内存不足")
            if render(address,width,height,start,lines,config,config+13*4,config+9*4,white,
                      stripe_at,stripe_at+samples*2,gain_at):
                raise RuntimeError("HDR RAW 分条渲染失败")
            if small is not None:
                # The SDR base (not the gain map) is P010, left-aligned NV12.
                small.sample(stripe_at, stripe_at + samples * 2, start, lines, 2)
            start += lines
            # The next stripe only needs the previous row for demosaic.
            consumed = (8192 + (start-1)*width*2) // page_size * page_size
            discard(mapping,consumed,4)  # MADV_DONTNEED

        with grid_encoder(width,height,packer,chroma_order="NV12",bit_depth=10) as tiles:
            base = tiles((stripe_at,stripe_at+samples*2),next_stripe,final=True)
    finally:
        fn("munmap",[P,Z],I,libc)(mapping,expected)
    delta = gain_at+map_samples*2
    finish(gain_at,delta,map_samples)
    with grid_encoder(map_width,map_height,packer,chroma_order="NV12",
                      layout=(1,1),bit_depth=10,auxiliary=True) as tiles:
        gain, = tiles((gain_at,delta),final=True)
    write_still(base, width, height, output, packer, tiff, rotation, small, "NV12", gain=gain)
    # For HDR, the Exif item precedes the encoded gain map and tmap payload.
    # Verify its bounded metadata prefix instead of looking at the end of mdat.
    with open(output,"rb") as encoded:
        if encoded.read(12)[4:12] != b"ftypheix":
            raise ValueError("HDR 编码器没有生成 10-bit 主图")
        encoded.seek(-min(os.fstat(encoded.fileno()).st_size, 4*1024*1024+len(tiff)+66), os.SEEK_END)
        if bytes(4)+tiff not in encoded.read():
            raise ValueError("HDR HEIC EXIF 写入校验失败")
    print("exif-verified", flush=True)


def encode(planes,width,height,output,packer,tiff,rotation,next_stripe=None,*,chroma_order=None,
           thumbnail_source=None):
    with grid_encoder(width, height, packer, chroma_order=chroma_order) as encode_tiles:
        encoded = encode_tiles(planes, next_stripe, final=True)
    write_still(encoded, width, height, output, packer, tiff, rotation, thumbnail_source, chroma_order)


def write_still(encoded, width, height, output, packer, tiff, rotation, source, chroma_order, *, gain=None, layout=None):
    thumbnail = None
    if source is not None:
        try:
            thumbnail = source.encode(packer, chroma_order)
        except (AssertionError, OSError, RuntimeError, ValueError) as exc:
            print(f"HEIC 预览编码失败，保留主图: {exc}", flush=True)
    pack_still(encoded, width, height, output, packer, tiff, rotation, thumbnail, gain=gain, layout=layout)


def pack_still(encoded, width, height, output, packer, tiff, rotation, thumbnail, *, gain=None, layout=None):
    try:
        write_grid(encoded, width, height, output, packer, tiff, rotation, gain=gain, layout=layout, thumbnail=thumbnail)
    except OSError as exc:
        if thumbnail is None or exc.errno != errno.EINVAL or Path(output).stat().st_size:
            raise
        # The optional item's validation failed before any bytes were written.
        Path(output).unlink()
        print(f"HEIC 预览封装失败，保留主图: {exc}", flush=True)
        write_grid(encoded, width, height, output, packer, tiff, rotation, gain=gain, layout=layout)



# Burst files stay private until their hardware timestamps have been matched
# with the original capture results. One record contains one complete image.
BURST_FRAME_NAME = re.compile(r"([0-9]{2})-([0-9]{1,20})\.nv21")
FALLOC_FL_KEEP_SIZE = 1
FALLOC_FL_PUNCH_HOLE = 2
TILE_SIZE = struct.Struct("<I")
BURST_TILE_LIMIT = 4 * 1024**2


def burst_grid(width, height, count, raw):
    if raw and width <= 4000 and count == 30:
        return 2, 2
    if width > 4000 and (count == 9 or (raw and (count == 3 or count >= 6))):
        return 2, 4
    return GRID_LAYOUT[width, height]


def drain_burst_frames(source, count, consume):
    deadline = time.monotonic() + 15
    indexes = set()
    timestamps = set()
    while len(indexes) < count:
        if (source / "abort").exists():
            raise RuntimeError("HEIC burst capture aborted")
        if time.monotonic() >= deadline:
            raise RuntimeError("HEIC burst input did not complete")
        pending = sorted(path for path in source.iterdir() if BURST_FRAME_NAME.fullmatch(path.name))
        for frame in pending:
            index, stamp = map(int, BURST_FRAME_NAME.fullmatch(frame.name).groups())
            if not 1 <= index <= count or index in indexes or not stamp or stamp in timestamps:
                raise ValueError("duplicate or invalid HEIC burst frame")
            if memory() < 800_000:
                raise RuntimeError("HEIC burst worker memory margin")
            consume(frame)
            frame.unlink()
            indexes.add(index)
            timestamps.add(stamp)
            if (source / "abort").exists():
                raise RuntimeError("HEIC burst capture aborted")
        if not pending:
            time.sleep(.015)


NV21_BLOCK = 1024 * 1024
NV21_PACKED_LIMIT = NV21_BLOCK + 8192


class CompressedNv21:
    """Read packed rows with a single bounded decompression cache."""

    def __init__(self, source, size):
        self.stream = source
        self.size = size
        self.offsets = []
        for _ in range(0, size, NV21_BLOCK):
            length, = TILE_SIZE.unpack(source.read(TILE_SIZE.size))
            if not 0 < length <= NV21_PACKED_LIMIT:
                raise ValueError("invalid compressed NV21 block")
            self.offsets.append((source.tell(), length))
            source.seek(length, os.SEEK_CUR)
        if source.tell() != os.fstat(source.fileno()).st_size:
            raise ValueError("incorrect compressed NV21 length")
        self.decompress = fn("ZSTD_decompress", [P, Z, P, Z], Z, C.CDLL(ROOT + "libzstd.so.1"))
        self.decoded = C.create_string_buffer(NV21_BLOCK)
        self.view = memoryview(self.decoded).cast("B")
        self.position = 0
        self.cached = -1

    def seek(self, position):
        self.position = position

    def readinto(self, target):
        size = min(len(target), self.size - self.position)
        written = 0
        while written < size:
            block, offset = divmod(self.position, NV21_BLOCK)
            expected = min(self.size - block * NV21_BLOCK, NV21_BLOCK)
            if block != self.cached:
                position, length = self.offsets[block]
                self.stream.seek(position)
                payload = self.stream.read(length)
                if len(payload) != length or self.decompress(self.decoded, expected, payload, length) != expected:
                    raise ValueError("incorrect compressed NV21 block")
                self.cached = block
            count = min(size - written, expected - offset)
            target[written:written + count] = self.view[offset:offset + count]
            self.position += count
            written += count
        return written


def encode_burst_tiles(source, scratch, packer, width, height, count, *, from_disk=False, raw=False):
    layout = burst_grid(width, height, count, raw)
    hardware_layout = None if layout == GRID_LAYOUT[width, height] else layout
    with grid_encoder(width, height, packer, chroma_order="NV21", layout=hardware_layout) as encode_tiles:
        def consume(frame):
            mode = os.O_RDONLY if from_disk else os.O_RDWR
            fd = os.open(frame, mode | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
            with os.fdopen(fd, "rb") as stream:
                compressed = from_disk and raw
                pixels = CompressedNv21(stream, width * height * 3 // 2) if compressed else stream
                small = Thumbnail(width, height)
                planes, read_stripe = read_semiplanar(pixels, width, height, layout,
                                                      release_rows=not from_disk, compressed=compressed,
                                                      thumbnail=small)
                tiles = encode_tiles(planes, read_stripe)
            receipt = scratch / frame.with_suffix(".tiles").name
            packed = os.open(receipt, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o600)
            with os.fdopen(packed, "wb") as output:
                for tile in tiles:
                    output.write(TILE_SIZE.pack(len(tile)))
                    output.write(tile)
            # Carry the sensor timestamp in the scratch stem, not the callback
            # order: the service reorders frames before publishing their names.
            if small.filled == len(small.storage):
                try:
                    with receipt.with_suffix(".preview").open("xb") as reduced:
                        reduced.write(small.storage)
                except OSError as exc:
                    print(f"HEIC 连拍预览暂存失败: {exc}", flush=True)

        drain_burst_frames(source, count, consume)


def spill_burst_frames(source, scratch, _packer, width, height, count, *, raw=False):
    size = width * height * 3 // 2
    align = 4096
    chunk = 4 * 1024 * 1024
    buffer = bytearray(chunk + align - 1)
    start = -C.addressof(C.c_char.from_buffer(buffer)) % align
    aligned = memoryview(buffer)[start:start + chunk]
    punch = fn("fallocate", [I, I, C.c_int64, C.c_int64], I, libc)

    def consume(frame):
        fd = os.open(frame, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as stream:
            if os.fstat(fd).st_size != size:
                raise ValueError("incorrect HEIC burst spill size")
            target = os.open(scratch / frame.name, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                             os.O_NOFOLLOW | os.O_CLOEXEC | os.O_DIRECT, 0o600)
            try:
                for offset in range(0, size, chunk):
                    length = min(chunk, size - offset)
                    if stream.readinto(aligned[:length]) != length:
                        raise ValueError("incomplete HEIC burst spill source")
                    padded = (length + align - 1) // align * align
                    if padded > length:
                        aligned[length:padded] = bytes(padded - length)
                    if os.write(target, aligned[:padded]) != padded:
                        raise OSError("incomplete HEIC burst spill write")
                    released = length // align * align
                    if released and punch(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, released):
                        raise OSError("could not release spilled HEIC burst pages")
                os.ftruncate(target, size)
                os.fdatasync(target)
            finally:
                os.close(target)

    drain_burst_frames(source, count, consume)


def spill_compact_nv21(source, scratch, _packer, width, height, count, *, raw=False):
    if raw and width > 4000:
        size = width * height * 3 // 2
        blocks = (size + NV21_BLOCK - 1) // NV21_BLOCK
        maximum = blocks * (NV21_PACKED_LIMIT + TILE_SIZE.size)
        spill_large_frames(source, scratch, maximum, count, nv21=True)
        return
    library = C.CDLL(ROOT + "libzstd.so.1")
    compress = fn("ZSTD_compress", [P, Z, P, Z, I], Z, library)
    failed = fn("ZSTD_isError", [Z], U, library)
    punch = fn("fallocate", [I, I, C.c_int64, C.c_int64], I, libc)
    page = os.sysconf("SC_PAGE_SIZE")
    original = C.create_string_buffer(NV21_BLOCK)
    input_view = memoryview(original).cast("B")
    packed = C.create_string_buffer(NV21_PACKED_LIMIT)
    packed_view = memoryview(packed).cast("B")
    size = width * height * 3 // 2

    def consume(frame):
        fd = os.open(frame, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as stream, (scratch / frame.name).open("xb") as output:
            if os.fstat(fd).st_size != size:
                raise ValueError("incorrect HEIC+RAW spill size")
            for offset in range(0, size, NV21_BLOCK):
                length = min(size - offset, NV21_BLOCK)
                if stream.readinto(input_view[:length]) != length:
                    raise ValueError("incomplete HEIC+RAW spill source")
                released = length // page * page
                if released and punch(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, released):
                    raise OSError("could not release compressed NV21 pages")
                compressed = compress(packed, NV21_PACKED_LIMIT, original, length, -3)
                if not compressed or failed(compressed):
                    raise OSError("NV21 spool compression failed")
                output.write(TILE_SIZE.pack(compressed))
                output.write(packed_view[:compressed])

    drain_burst_frames(source, count, consume)


def copy_and_release_burst(path, destination, maximum):
    punch = fn("fallocate", [I, I, C.c_int64, C.c_int64], I, libc)
    page = os.sysconf("SC_PAGE_SIZE")
    chunk = 1024 * 1024
    fd = os.open(path, os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    with os.fdopen(fd, "rb") as stream, destination.open("xb") as target:
        size = os.fstat(fd).st_size
        if not 0 < size <= maximum:
            raise ValueError("invalid compact burst size")
        for offset in range(0, size, chunk):
            length = min(chunk, size - offset)
            data = stream.read(length)
            if len(data) != length or target.write(data) != length:
                raise OSError("incomplete compact burst")
            released = length // page * page
            if released and punch(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, released):
                raise OSError("could not release spilled burst pages")


def spill_bayer_blocks(source, scratch, _packer, width, height, count, *, raw=False):
    if raw and width > 4000:
        spill_large_frames(source, scratch, width * height * 2 + 1024**2, count)
        return
    pattern = re.compile(r"raw-([0-9]{1,20})\.rawz")
    deadline = time.monotonic() + 18
    finished = set()
    while len(finished) < count:
        if (source / "abort").exists() or time.monotonic() >= deadline:
            raise RuntimeError("Bayer spill interrupted")
        pending = sorted(path for path in source.iterdir() if pattern.fullmatch(path.name))
        for path in pending:
            stamp = pattern.fullmatch(path.name)[1]
            if not int(stamp) or stamp in finished:
                raise ValueError("duplicate Bayer spill frame")
            copy_and_release_burst(path, scratch / f"{stamp}.rawz", width * height * 2 + 1024**2)
            path.unlink()
            finished.add(stamp)
        if not pending:
            time.sleep(.012)


def spill_large_frames(source, scratch, maximum, count, *, nv21=False):
    if nv21:
        pattern = re.compile(r"([0-9]{2}-[0-9]{1,20})\.(?:tmp|nv21)")
        suffix = ".nv21"
    else:
        pattern = re.compile(r"raw-([0-9]{1,20})\.(?:tmp|rawz)")
        suffix = ".rawz"
    deadline = time.monotonic() + 18
    punch = fn("fallocate", [I, I, C.c_int64, C.c_int64], I, libc)
    page = os.sysconf("SC_PAGE_SIZE")
    chunk = 1024 * 1024
    finished = set()

    def check():
        if (source / "abort").exists() or time.monotonic() >= deadline:
            raise RuntimeError("large burst spill interrupted")

    while len(finished) < count:
        check()
        candidates = sorted(path for path in source.iterdir() if pattern.fullmatch(path.name))
        if not candidates:
            time.sleep(.006)
            continue
        path = candidates[0]
        name = pattern.fullmatch(path.name)[1]
        if not int(name.rsplit("-", 1)[-1]) or name in finished:
            raise ValueError("duplicate compact spill frame")
        ready = path.with_suffix(suffix)
        try:
            fd = os.open(path, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        except FileNotFoundError:
            continue  # The producer just renamed the same inode.
        with os.fdopen(fd, "rb") as input_file, (scratch / (name + suffix)).open("xb") as output:
            offset = 0
            while True:
                check()
                try:
                    complete = os.path.samestat(os.fstat(fd), ready.stat(follow_symlinks=False))
                except FileNotFoundError:
                    complete = False
                size = os.fstat(fd).st_size
                if size > maximum or (complete and not size):
                    raise ValueError("invalid compact spill size")
                length = min(size - offset, chunk)
                if length == 0 and complete:
                    break
                if length < chunk and not complete:
                    time.sleep(.006)
                    continue
                data = input_file.read(length)
                if len(data) != length or output.write(data) != length:
                    raise OSError("incomplete compact spill")
                released = length // page * page
                if released and punch(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, released):
                    raise OSError("could not release spilled compact pages")
                offset += length
        ready.unlink()
        finished.add(name)


def burst_thumbnails(frames, packer, width, height):
    # One auxiliary session after the main encoder returned its GBM pool.
    # Keep only compressed thumbnails (at most 30 x 192 KiB) in the worker.
    result = {}
    small = Thumbnail(width, height)
    try:
        with small.encoder(packer, "NV21") as encode_tiles:
            for frame in frames:
                with frame.with_suffix(".preview").open("rb") as source:
                    if source.readinto(small.storage) != len(small.storage) or source.read(1):
                        raise ValueError("连拍预览帧尺寸无效")
                small.filled = len(small.storage)
                thumb = small.submit(encode_tiles, final=frame == frames[-1])
                if not 0 < len(thumb) <= 192 * 1024:
                    raise ValueError("连拍预览过大")
                result[frame] = thumb
    except (AssertionError, OSError, RuntimeError, ValueError) as exc:
        print(f"HEIC 连拍预览编码失败，保留主图: {exc}", flush=True)
    return result


def pack_burst_tiles(scratch, destination, packer, width, height, count, *, raw=False):
    layout = burst_grid(width, height, count, raw)
    cols, rows = layout
    frames = sorted(scratch.glob("*.tiles"))
    if len(frames) != count:
        raise ValueError("wrong number of encoded HEIC burst frames")
    thumbnails = burst_thumbnails(frames, packer, width, height)
    for frame in frames:
        tiles = []
        total = 0
        with frame.open("rb") as stream:
            for _ in range(cols * rows):
                length, = TILE_SIZE.unpack(stream.read(TILE_SIZE.size))
                total += length
                if not 0 < length <= BURST_TILE_LIMIT or total > 64 * 1024**2:
                    raise ValueError("invalid HEIC burst tile length")
                tile = (C.c_ubyte * length)()
                if stream.readinto(tile) != length:
                    raise ValueError("truncated HEIC burst tile")
                tiles.append(tile)
            if stream.read(1):
                raise ValueError("unexpected HEIC burst tile data")
        with frame.with_suffix(".tiff").open("rb") as metadata:
            data = metadata.read(EXIF_READ_LIMIT + 1)
        if not data or len(data) > EXIF_READ_LIMIT:
            raise ValueError("invalid HEIC burst EXIF")
        exif, rotation = normalize_exif_tiff(data)
        path = destination / frame.with_suffix(".HEIC").name
        pack_still(tiles, width, height, path, packer, exif, rotation, thumbnails.get(frame), layout=layout)
        expected = bytes(4) + exif
        with path.open("rb") as output:
            if output.read(12)[4:12] not in (b"ftypheic", b"ftypmif1"):
                raise ValueError("invalid HEIC burst output")
            output.seek(-len(expected), os.SEEK_END)
            if output.read(len(expected)) != expected:
                raise ValueError("HEIC burst EXIF verification failed")
            os.fsync(output.fileno())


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


def read_semiplanar(stream, width, height, layout, *, release_rows=False, compressed=False, thumbnail=None):
    """Provide one tile row at a time to the hardware session."""
    if (width, height) not in GRID_LAYOUT:
        raise ValueError("unsupported uncompressed still size")
    luma = width * height
    if not compressed:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size != luma * 3 // 2:
            raise ValueError("incorrect packed YUV size")
    _, rows = layout
    stripe = luma // rows
    minimum = MIN_ENCODING_KIB + STRIPED_ENCODER_HEADROOM_KIB + (stripe * 3 // 2 + 1023) // 1024
    if memory() < minimum:
        raise RuntimeError(f"HEIC needs {minimum} KiB before encoding")
    pixels = bytearray(stripe * 3 // 2)
    mapped = (C.c_ubyte * len(pixels)).from_buffer(pixels)
    base = C.addressof(mapped)
    planes = (P * 3)(base, base + stripe, None)
    luma_rows = memoryview(pixels)[:stripe]
    chroma_rows = memoryview(pixels)[stripe:]
    row = 0
    page = os.sysconf("SC_PAGE_SIZE")
    punched = [0, ((luma + page - 1) // page) * page]
    punch = fn("fallocate", [I, I, C.c_int64, C.c_int64], I, libc) if release_rows else None

    def read_stripe():
        nonlocal row
        stream.seek(row * stripe)
        if stream.readinto(luma_rows) != stripe:
            raise ValueError("truncated YUV luma")
        stream.seek(luma + row * (stripe // 2))
        if stream.readinto(chroma_rows) != stripe // 2:
            raise ValueError("truncated YUV chroma")
        if thumbnail is not None:
            thumbnail.sample(base, base + stripe, row * (height // rows), height // rows, 1)
        row += 1
        if punch is not None:
            # The stripe has been copied out of tmpfs. Keep the shared
            # boundary page between planes.
            for plane, position in enumerate((row * stripe, luma + row * (stripe // 2))):
                end = (position // page) * page
                start = punched[plane]
                if end > start:
                    if punch(stream.fileno(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, start, end - start):
                        raise OSError("could not release consumed HEIC burst pages")
                    punched[plane] = end

    return planes, read_stripe


class Thumbnail:
    """Copy selected rows before the next stripe overwrites the YUV scratch."""
    def __init__(self, width, height):
        self.width = width
        self.tw = 320
        self.th = 2 * ((height * self.tw + width) // (2 * width))
        if not 96 <= self.th <= 320:
            raise ValueError("unsupported HEIC thumbnail layout")
        self.storage = bytearray(self.tw * self.th * 3 // 2)
        self.planes = []
        for step in (1, 2):
            w, h = self.tw // step, self.th // step
            columns = [step * ((2*x+1) * (width//step) // (2*w)) for x in range(w)]
            rows = [(2*y+1) * (height//step) // (2*h) for y in range(h)]
            self.planes.append((columns, rows))
        self.filled = 0

    def sample(self, y, uv, start, lines, depth_bytes):
        stride = self.width * depth_bytes
        for step, (plane, (xs, ys)) in enumerate(zip((y, uv), self.planes), 1):
            first = start // step
            for row, sy in enumerate(ys):
                if not first <= sy < first + lines // step:
                    continue
                data = C.string_at(plane + (sy-first)*stride, stride)
                if depth_bytes == 2:
                    data = data[1::2]
                at = row * self.tw + (self.tw * self.th if step == 2 else 0)
                self.storage[at:at + self.tw] = (bytes(data[x] for x in xs) if step == 1 else
                                                  b"".join(data[x:x+2] for x in xs))
                self.filled += self.tw

    def encoder(self, packer, chroma_order):
        if chroma_order not in ("NV21", "NV12"):
            raise ValueError("unsupported HEIC thumbnail layout")
        return grid_encoder(self.tw, self.th, packer, chroma_order=chroma_order, layout=(1, 1),
                            bitrate=1200000, auxiliary=True)

    def submit(self, encode_tiles, *, final):
        if self.filled != len(self.storage):
            raise ValueError("incomplete HEIC thumbnail")
        owner = (C.c_ubyte * len(self.storage)).from_buffer(self.storage)
        base = C.addressof(owner)
        encoded, = encode_tiles((base, base + self.tw * self.th), final=final)
        return encoded

    def encode(self, packer, chroma_order):
        with self.encoder(packer, chroma_order) as encode_tiles:
            encoded = self.submit(encode_tiles, final=True)
        print(f"HEIC single thumbnail {self.tw}x{self.th}, {len(encoded)} bytes", flush=True)
        return encoded


def encode_semiplanar(stream, out, packer, width, height, chroma_order, exif=b"", rotation=0, *, thumbnail=False):
    small = Thumbnail(width, height) if thumbnail else None
    planes, read_stripe = read_semiplanar(stream, width, height, GRID_LAYOUT[width, height], thumbnail=small)
    encode(planes, width, height, out, packer, exif, rotation, read_stripe, chroma_order=chroma_order,
           thumbnail_source=small)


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


def paired_exif(identifier, tiff):
    if __package__:
        from ..live_photo.live_photo_pair import live_photo_tiff
    else:
        directory = Path(__file__).resolve().parent
        # The device installs this executable at the package root.
        if directory.name == "heic" and directory.parent.name == "photo":
            directory = directory.parent.parent
        sys.path.insert(0, str(directory))
        from photo.live_photo.live_photo_pair import live_photo_tiff
    return live_photo_tiff(str(UUID(identifier)).upper(), tiff)


if __name__=="__main__":
    os.environ["GST_PLUGIN_SYSTEM_PATH_1_0"]=""
    os.environ["GST_PLUGIN_PATH_1_0"]=""
    os.environ["GST_REGISTRY_UPDATE"]="no"
    burst_actions = {"--encode-burst-tiles": encode_burst_tiles, "--pack-burst-tiles": pack_burst_tiles,
                     "--spill-burst-frames": spill_burst_frames, "--encode-spilled-tiles": encode_burst_tiles,
                     "--spill-bayer-blocks": spill_bayer_blocks, "--spill-compact-nv21": spill_compact_nv21}
    if len(sys.argv) in (8, 9) and sys.argv[1] in burst_actions:
        action, first, second, packer = sys.argv[1:5]
        width, height, count = map(int, sys.argv[5:8])
        if not 2 <= count <= 30:
            raise ValueError("invalid HEIC burst frame count")
        signal.alarm(18)
        options = {"raw": True} if sys.argv[8:] == ["raw"] else {}
        if action == "--encode-spilled-tiles":
            options["from_disk"] = True
        burst_actions[action](Path(first), Path(second), packer, width, height, count, **options)
        signal.alarm(0)
        sys.exit(0)
    if len(sys.argv) in (9, 10) and sys.argv[1] == "--raw-hdr":
        _, _, raw, config, metadata, out, packer, width, height, *pairing = sys.argv
        signal.alarm(35)
        with os.fdopen(os.dup(int(config)), "rb") as settings, os.fdopen(os.dup(int(metadata)), "rb") as exif:
            tiff, rotation = normalize_exif_tiff(exif.read(65528))
            thumbnail = pairing == ["--single-thumbnail"]
            if pairing and not thumbnail:
                tiff = paired_exif(pairing[0], tiff)
            encode_raw_hdr(int(raw), settings.read(4096), int(width), int(height), out, packer, tiff, rotation,
                           thumbnail=thumbnail)
        signal.alarm(0)
        sys.exit(0)
    source,out,packer,*dimensions=sys.argv[1:]
    thumbnail = dimensions[-1:] == ["--single-thumbnail"]
    if thumbnail:
        dimensions.pop()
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
                    exif = paired_exif(identifier, exif)
            if thumbnail and (not exif or pairing):
                raise ValueError("a HEIC thumbnail requires unpaired still metadata")
            encode_semiplanar(stream, out, packer, width, height, source[:4].upper(), exif, rotation,
                              thumbnail=thumbnail)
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
