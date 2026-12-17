"""Write HEIC from an owned pre-JPEG frame, outside the camera callback."""
import ctypes
import errno
import json
import math
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from contextlib import ExitStack, contextmanager, nullcontext
from datetime import datetime
from fractions import Fraction

from . import heif_dng
from ..live_photo.live_photo_service import (
    HEIC_ENCODING, HEIC_READY, LOADED, STOCK_NAME, VISIBLE_NS,
    pause_for_heic, spool_header, stage_live_photo,
)
from ..live_photo.live_photo_pair import write_paired_movie
from ..media import ShotFiles, media_folders
from ..preview import wait_for_photo_preview
from ..raw.preview_compactor import jpeg_header, scan_end
from ..resources import health, memory_available

if __package__ == "photo.heic":
    from camera_control import Camera, picture_geometry
else:
    from ...camera_control import Camera, picture_geometry

WORKER = Path("/data/magicaction5/heif_grid.py")
PACKER = Path("/data/magicaction5/libmagicaction5_heif.so")
NATIVE = Path("/run/magicaction5-native-heif")
NATIVE_ENABLE = Path("/data/magicaction5/native-heif.enabled")
SLOT = NATIVE / "slot.nv12"
ENABLED = NATIVE / "enabled"
HDR_OUTPUT = NATIVE / "hdr-output"
RAW_OUTPUT = NATIVE / "raw-output"
REQUEST = NATIVE / "request.nv12"
READY = NATIVE / "ready.nv12"
STAMP = NATIVE / "shutter"
REBUILD_LOCK = NATIVE / "rebuild.lock"
REJECT = NATIVE / "reject"
DIRECT_SHUTTER = NATIVE / "direct.shutter"
DIRECT_FRAME = NATIVE / "direct.frame"
DIRECT_METADATA = NATIVE / "direct-metadata.jsonl"
DIRECT_APP = NATIVE / "direct-app"
DIRECT_REFRESH = NATIVE / "direct-refresh"
DIRECT_FRAME_LAYOUT = struct.Struct("<QII")
DISK_FRAME = Path("/mnt/media_rw/emulated/.magicaction5-photo-spool/frame.nv12")
DIRECT_RAW = DISK_FRAME.with_name("direct.raw16")
DIRECT_RAW_FRAME = NATIVE / "direct-raw.frame"
DIRECT_GAIN = NATIVE / "direct-gain.bin"
DNG_PREVIEW = NATIVE / "dng-preview.nv21"
DNG_PREVIEW_TEMP = NATIVE / "dng-preview.tmp"
PHOTO_PUBLISHED = NATIVE / "photo-published"
PHOTO_PUBLICATION = struct.Struct("<5Q")
DNG_PREVIEW_YUV_LIMIT = DIRECT_FRAME_LAYOUT.size + 1280 * 720 * 3 // 2
DIRECT_RAW_PROFILE = NATIVE / "direct-raw-profile.json"
SAVED_RAW_PROFILE = NATIVE_ENABLE.with_name("raw-calibration.json")
# Immutable snapshot shared by the daemon and its native photo worker.
HEIC_QP = (30, 24, 18, 12, None)  # Max preserves the camera's original encoder defaults.
PHOTO_ENCODING = (len(HEIC_QP) - 1, 1)
BURST = NATIVE / "burst"
BURST_HEADROOM = NATIVE / "burst.headroom"
BURST_PLAN = struct.Struct("<QIIIIII")
BURST_DRAINED = NATIVE / "burst-drained"
BURST_COUNT = struct.Struct("<QII")
BURST_MEMORY_REQUEST = struct.Struct("<IIII")
BURST_TILE_NAME = re.compile(r"([0-9]{2})-([0-9]{1,20})\.tiles")
RAW_FRAME = struct.Struct("<QIIQQQ")
RAW_GAIN = struct.Struct("<Q663f")
DISK_TICKET = struct.Struct("<8sQQQQ")
VOLUME_MAGIC = b"MLVOL001"
DISK_MAGIC = b"MLDISK02"
DIMENSIONS = {(3, 0): (3648, 2736), (3, 1): (4000, 2256),
              (4, 0): (7296, 5472), (4, 1): (8000, 4512)}
DISK_DIMENSIONS = {width * height * 3 // 2: (width, height) for width, height in DIMENSIONS.values()}
DISK_CAPACITY = max(DISK_DIMENSIONS)
PACK_BYTES = 8 * 1024 * 1024
PACK_BLOCK = 256 * 1024
ENCODE_MEMORY = 800_000
SINGLE_ENCODE_MEMORY = 775_000
DISK_CAPTURE_MEMORY = 875_000
CAPTURE_TIMEOUT = 20
# A large stock still can use about 315 MiB before HEIC encoding starts.
LARGE_RECOVERY_MEMORY = 975_000
LARGE_DIRECT_RAW_MEMORY = 1_045_000
PAGEOUT_BATCH = 16 * 1024**2
PAGEOUT_HEAP_OFFSET = 64 * 1024**2
PAGEOUT_LIMIT = 512 * 1024**2
PAGEOUT_RESERVE = 512_000
PAGEOUT_FLOOR = 625_000
PAGEOUT_HEADROOM = 12_000
LIVE_RECEIPT = struct.Struct("<Q")
_libc = ctypes.CDLL(None, use_errno=True)
_flock = _libc.flock
_flock.argtypes = [ctypes.c_int, ctypes.c_int]
_flock.restype = ctypes.c_int
_renameat2 = getattr(_libc, "renameat2", None)
if _renameat2 is not None:
    _renameat2.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
    _renameat2.restype = ctypes.c_int


def heif_ready():
    return all(path.is_file() and not path.is_symlink() for path in (WORKER, PACKER))


def set_photo_encoding(quality, lossless):
    global PHOTO_ENCODING
    if type(quality) is not int or not 0 <= quality < len(HEIC_QP):
        quality = len(HEIC_QP) - 1
    if type(lossless) is not int or lossless not in (0, 1):
        lossless = 1
    PHOTO_ENCODING = (quality, lossless)
    return PHOTO_ENCODING


def encoder_environment():
    qp = HEIC_QP[PHOTO_ENCODING[0]]
    return dict(os.environ, MAGICACTION5_HEIC_QP="" if qp is None else str(qp))


def native_heif_ready():
    try:
        flag = NATIVE_ENABLE.lstat()
        if not stat.S_ISREG(flag.st_mode) or flag.st_uid or (flag.st_mode & 0o777) != 0o600 or flag.st_size:
            return False
        pid = int((NATIVE / "producer.pid").read_text())
        return pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/qmmf-server" and heif_ready()
    except (OSError, ValueError):
        return False


def native_heif_busy():
    return STAMP.exists() or HEIC_ENCODING.exists()


def disk_mount_id(fd):
    with open(f"/proc/self/fdinfo/{fd}", encoding="ascii") as handle:
        for line in handle:
            if line.startswith("mnt_id:"):
                return int(line.split()[1])
    raise ValueError("HEIC 无法确认照片存储挂载")


def disk_ticket_stat(ticket, fd, expected_magic):
    if len(ticket) != DISK_TICKET.size:
        raise ValueError("HEIC 磁盘暂存票据无效")
    magic, device, inode, size, mount = DISK_TICKET.unpack(ticket)
    volume = expected_magic == VOLUME_MAGIC
    if magic != expected_magic or not mount or (volume and size):
        raise ValueError("HEIC 磁盘暂存票据无效")
    info = os.fstat(fd)
    expected_type = stat.S_ISDIR if volume else stat.S_ISREG
    if (not expected_type(info.st_mode) or (info.st_dev, info.st_ino) != (device, inode) or
            disk_mount_id(fd) != mount):
        raise ValueError("HEIC 磁盘暂存已改变")
    return info, size


def disk_frame_stat(ticket, *, directory=None, fd=None):
    owned = fd is None
    if owned:
        name = DISK_FRAME if directory is None else DISK_FRAME.name
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK, dir_fd=directory)
    try:
        return disk_ticket_stat(ticket, fd, DISK_MAGIC)
    finally:
        if owned:
            os.close(fd)


def clear_native_heif_shot(keep_ticket=False):
    for path in (SLOT, REQUEST, READY):
        try:
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
            break
        except FileNotFoundError:
            continue
    else:
        if not keep_ticket:
            REJECT.unlink(missing_ok=True)
            clear_direct_receipts()
            HEIC_READY.unlink(missing_ok=True)
            STAMP.unlink(missing_ok=True)
        return True
    try:
        if _flock(fd, 2 | 4):
            return False
        if os.fstat(fd).st_size == DISK_TICKET.size and os.pread(fd, len(DISK_MAGIC), 0) == DISK_MAGIC:
            try:
                media = os.open(DISK_FRAME.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    disk_frame_stat(os.read(fd, DISK_TICKET.size), directory=media)
                    os.unlink(DISK_FRAME.name, dir_fd=media)
                finally:
                    os.close(media)
            except (OSError, ValueError):
                # A detached or read-only mount may still have the scratch
                # file. Drop the /run ticket so the next mount can reclaim it.
                pass
        for path in (REQUEST, READY, SLOT):
            path.unlink(missing_ok=True)
        if not keep_ticket:
            REJECT.unlink(missing_ok=True)
            clear_direct_receipts()
            HEIC_READY.unlink(missing_ok=True)
            STAMP.unlink(missing_ok=True)
        return True
    finally:
        os.close(fd)


def clear_direct_receipts():
    if direct_shutter_active() or not STAMP.exists():
        try:
            DIRECT_RAW.unlink(missing_ok=True)
        except OSError:
            pass  # The internal volume may be detached.
    for path in (DIRECT_SHUTTER, DIRECT_FRAME, DIRECT_METADATA, DIRECT_RAW_FRAME, DIRECT_GAIN,
                 DNG_PREVIEW, DNG_PREVIEW_TEMP):
        path.unlink(missing_ok=True)


def direct_shutter_active():
    try:
        stamp, direct = STAMP.lstat(), DIRECT_SHUTTER.lstat()
    except FileNotFoundError:
        return False
    return (stat.S_ISREG(stamp.st_mode) and stamp.st_uid == os.geteuid()
            and stat.S_IMODE(stamp.st_mode) == 0o600 and os.path.samestat(stamp, direct))


def direct_receipt(path, limit):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(stream.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                or stat.S_IMODE(info.st_mode) != 0o600 or info.st_size > limit):
            raise ValueError("HEIC 直出回执无效")
        content = stream.read(limit + 1)
        if len(content) > limit:
            raise ValueError("HEIC 直出回执过长")
        return content


def direct_photo(dimensions, *, raw_only=False):
    try:
        payload = direct_receipt(DIRECT_FRAME, DIRECT_FRAME_LAYOUT.size)
        metadata = direct_receipt(DIRECT_METADATA, 96 * 1024)
    except FileNotFoundError:
        return None
    if len(payload) != DIRECT_FRAME_LAYOUT.size:
        raise ValueError("HEIC 直出帧回执无效")
    timestamp, width, height = DIRECT_FRAME_LAYOUT.unpack(payload)
    if not timestamp or (width, height) != dimensions:
        raise ValueError("HEIC 直出帧尺寸或时间戳无效")
    # A second writer can still be appending the last metadata line.
    for line in metadata.split(b"\n")[:-1]:
        record = json.loads(line)
        if not isinstance(record, dict):
            raise ValueError("HEIC 直出曝光回执无效")
        if record.get("timestamp_ns") != timestamp:
            continue
        return direct_photo_path(record.get("output"), set(media_folders()), raw_only=raw_only), record
    return None


def direct_photo_path(name, folders, *, raw_only=False):
    if not isinstance(name, str):
        raise ValueError("HEIC 直出文件名无效")
    output = Path(name)
    suffixes = (".HEIC", ".DNG") if raw_only else (".HEIC",)
    if (not output.is_absolute() or output.parent not in folders or output.parent.name == "DCIM"
            or output.suffix not in suffixes or not STOCK_NAME.fullmatch(output.with_suffix(".JPG").name)):
        raise ValueError("HEIC 直出文件名无效")
    return output


def report_photo_publication(requested, published, record):
    # A collision fallback preserves the photo but must not confirm a name
    # different from the one reserved by the native filename manager.
    if (requested != published or requested.suffix not in (".DNG", ".HEIC") or
            requested.suffix == ".HEIC" and not requested.is_relative_to("/mnt/media_rw/emulated/DCIM")):
        return False
    wall = record.get("requested_wall_ns")
    if type(wall) is not int or not 0 < wall < 1 << 64:
        raise ValueError("照片发布回执的拍摄标识无效")
    return write_photo_publications(wall, [published])


def write_photo_publications(wall, paths):
    receipts = []
    for path in paths:
        info = path.lstat()
        if not stat.S_ISREG(info.st_mode):
            raise ValueError("照片发布回执的文件无效")
        receipts.append(PHOTO_PUBLICATION.pack(wall, info.st_dev, info.st_ino,
                                               info.st_size, info.st_mtime_ns))
    with tempfile.NamedTemporaryFile(dir=PHOTO_PUBLISHED.parent, prefix=".photo-published-",
                                     delete=False) as ticket:
        stage = Path(ticket.name)
        try:
            ticket.write(b"".join(receipts))
            ticket.close()
            os.replace(stage, PHOTO_PUBLISHED)
        finally:
            stage.unlink(missing_ok=True)
    return True


def capture_exif_fields(record):
    exposure = record.get("exposure_ns")
    iso = record.get("iso")
    if type(exposure) is not int or not 0 < exposure <= 60_000_000_000:
        raise ValueError("HEIC 直出曝光时间无效")
    if type(iso) is not int or not 0 < iso <= 65535:
        raise ValueError("HEIC 直出感光度无效")

    def rational(value):
        value = Fraction(value).limit_denominator(1_000_000_000)
        return 5, 1, struct.pack("<II", value.numerator, value.denominator)

    def ascii_field(value):
        data = value.encode("ascii") + b"\0"
        return 2, len(data), data

    fields = {0x829a: rational(Fraction(exposure, 1_000_000_000)),
              0x8827: (3, 1, struct.pack("<H", iso))}
    before, after = record.get("requested_wall_ns"), record.get("received_wall_ns")
    frame_wall = record.get("frame_wall_ns")
    if type(frame_wall) is int and 0 < frame_wall < 0x7fffffffffffffff:
        fields[0x9291] = ascii_field(f"{frame_wall % 1_000_000_000:09}")
    elif (type(before) is int and type(after) is int and
          0 < before <= after <= 0x7fffffffffffffff and before // 1_000_000_000 == after // 1_000_000_000):
        frame_wall = before
    else:
        frame_wall = None
    if frame_wall is not None:
        capture = datetime.fromtimestamp(frame_wall // 1_000_000_000).astimezone()
        fields[0x9003] = ascii_field(capture.strftime("%Y:%m:%d %H:%M:%S"))
        offset = capture.strftime("%z")
        fields[0x9011] = ascii_field(offset[:3] + ":" + offset[3:])
    for key, tag in (("aperture", 0x829d), ("focal", 0x920a)):
        value = record.get(key)
        if type(value) in (int, float) and math.isfinite(value) and 0 < value <= 1000:
            fields[tag] = rational(Fraction(str(round(value, 3))))

    return fields


def capture_result_tiff(record):
    return heif_dng.encode_tiff({}, capture_exif_fields(record))


def prepare_direct_raw_profile():
    for path in (DIRECT_RAW_PROFILE, SAVED_RAW_PROFILE):
        try:
            profile = heif_dng.parse_calibration(direct_receipt(path, 4096))
        except (OSError, ValueError):
            continue
        if path == SAVED_RAW_PROFILE:
            write_raw_calibration(DIRECT_RAW_PROFILE, profile)
        elif not SAVED_RAW_PROFILE.exists():
            write_raw_calibration(SAVED_RAW_PROFILE, profile)
        return True
    for folder in media_folders():
        if folder.name == "DCIM":
            continue
        for candidate in sorted(folder.glob("DJI_*_D.DNG"), reverse=True):
            try:
                profile = heif_dng.stock_calibration(candidate)
            except (OSError, ValueError, struct.error):
                continue
            write_raw_calibration(SAVED_RAW_PROFILE, profile)
            write_raw_calibration(DIRECT_RAW_PROFILE, profile)
            return True
    return False


def write_raw_calibration(path, profile):
    fd, temporary = tempfile.mkstemp(dir=path.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(heif_dng.calibration_json(profile))
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)


def disable_native_heif():
    ENABLED.unlink(missing_ok=True)
    HDR_OUTPUT.unlink(missing_ok=True)
    RAW_OUTPUT.unlink(missing_ok=True)
    if not STAMP.exists():
        clear_native_heif_shot()


def hdr_output_mode():
    try:
        value = HDR_OUTPUT.read_bytes()
    except FileNotFoundError:
        return 0
    return {b"1\n": 1, b"2\n": 2}.get(value, 0)


def set_hdr_output_mode(mode):
    if mode not in (1, 2):
        HDR_OUTPUT.unlink(missing_ok=True)
        return
    fd, staged = tempfile.mkstemp(dir=NATIVE)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(f"{mode}\n")
        os.replace(staged, HDR_OUTPUT)
    finally:
        Path(staged).unlink(missing_ok=True)


def write_native_capture_mode(width, height, packed, storage):
    fd, staged = tempfile.mkstemp(dir=NATIVE)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(f"{width} {height} {packed} {storage}\n")
        os.replace(staged, ENABLED)
    finally:
        Path(staged).unlink(missing_ok=True)


def arm_native_heif(size, storage, *, live=False, raw_only=False):
    if not native_heif_ready():
        raise RuntimeError("HEIC 未压缩取帧模块未就绪")
    if STAMP.exists():
        raise RuntimeError("上一张 HEIC 尚未写完")
    dimensions = DIMENSIONS.get(picture_geometry(size))
    if not dimensions:
        raise RuntimeError("HEIC 不支持当前照片比例")
    width, height = dimensions
    packed = 0
    producer = (NATIVE / "producer.pid").read_text()

    def ready(capability):
        try:
            return (NATIVE / capability).read_text() == producer
        except FileNotFoundError:
            return False

    if ready("disk.pid"):
        packed = 2
        if storage == 2:
            if not prepare_direct_raw_profile() and raw_only:
                raise RuntimeError("仅 RAW 需要本机原厂 JPEG+RAW 样本中的 DNG 校准")
    elif raw_only or live:
        raise RuntimeError("HEIC Live Photo 的磁盘暂存尚未就绪")
    elif width > 4000:
        raise RuntimeError("当前尺寸的 HEIC 暂存尚未就绪")
    elif storage == 2 and (width, height) == (3648, 2736):
        if not ready("pack.pid"):
            raise RuntimeError("当前尺寸的 HEIC 暂存尚未就绪")
        packed = 1
    if not clear_native_heif_shot():
        raise RuntimeError("HEIC 缓冲尚未释放")
    if raw_only:
        RAW_OUTPUT.touch(mode=0o600)
    else:
        RAW_OUTPUT.unlink(missing_ok=True)
    write_native_capture_mode(width, height, packed, storage)


def native_capture_mode():
    fd = os.open(ENABLED, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "r", encoding="ascii") as source:
        info = os.fstat(source.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                stat.S_IMODE(info.st_mode) != 0o600 or not 0 < info.st_size <= 64):
            raise ValueError("HEIC 照片设置无效")
        width, height, packed, storage = (int(x) for x in source.read(65).split())
    if (width, height) not in DIMENSIONS.values() or packed not in (0, 1, 2) or storage not in (1, 2):
        raise ValueError("HEIC 照片大小无效")
    return width, height, packed, storage


def direct_app_geometry():
    try:
        pid, width, height = map(int, direct_receipt(DIRECT_APP, 64).split())
        if (width, height) in DIMENSIONS.values() and pid > 1 and (
                os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3"):
            return width, height
    except (OSError, ValueError):
        pass
    return None


def refresh_native_heif_preview(camera, *, recycle=False):
    picture = camera.picture_format()
    dimensions = DIMENSIONS.get(picture_geometry(picture))
    try:
        _, _, packed, storage = native_capture_mode()
        wanted = dimensions if packed == 2 and (storage == 1 or DIRECT_RAW_PROFILE.is_file()) else None
    except FileNotFoundError:
        wanted = None
    if direct_app_geometry() == wanted and not recycle:
        return

    fd = os.open(REBUILD_LOCK, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        deadline = time.monotonic() + 5
        while _flock(fd, 2 | 4):
            if ctypes.get_errno() not in (errno.EAGAIN, errno.EWOULDBLOCK) or time.monotonic() >= deadline:
                raise RuntimeError("相机仍在释放照片缓冲")
            time.sleep(0.06)
        if (not dimensions or not camera.photo_idle() or STAMP.exists() or
                camera.picture_format() != picture):
            raise RuntimeError("照片取景尚未空闲")
        storage = camera.picture_storage_format()
        if storage not in (1, 2):
            raise RuntimeError("无法确认原厂照片格式")
        retire = Path("/sys/class/drm/sde-crtc-0/retire_frame_event")
        previous = retire.read_bytes()
        pid = int(direct_receipt(LOADED, 32))
        if pid <= 1 or os.readlink(f"/proc/{pid}/exe") != "/usr/bin/dji_camera3":
            raise RuntimeError("相机取景进程尚未就绪")
        size, aspect = picture_geometry(picture)
        request = struct.pack("<QQII", pid, time.monotonic_ns() + 8_000_000_000, size, aspect)
        # The normal picture-setting call enters the camera app. The app
        # consumes this request and restarts its current native stream.
        DIRECT_REFRESH.unlink(missing_ok=True)
        request_fd = os.open(DIRECT_REFRESH, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
        try:
            with os.fdopen(request_fd, "wb") as stream:
                stream.write(request)
            if camera.set_picture_format(picture) or DIRECT_REFRESH.exists():
                raise RuntimeError("相机未接受同尺寸取景重建")
        finally:
            DIRECT_REFRESH.unlink(missing_ok=True)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if direct_app_geometry() == wanted and camera.photo_idle() and (
                    camera.picture_format() == picture and camera.picture_storage_format() == storage and
                    retire.read_bytes() != previous):
                return
            time.sleep(0.06)
        raise RuntimeError("照片取景没有确认当前格式")
    finally:
        os.close(fd)


def exit_direct_heif_preview(camera):
    if direct_app_geometry() is None:
        return
    if not camera.connect() or not camera.photo_idle():
        raise RuntimeError("照片取景尚未空闲")
    try:
        previous = native_capture_mode()
    except FileNotFoundError:
        previous = None
    disable_native_heif()
    try:
        refresh_native_heif_preview(camera)
    except (OSError, RuntimeError):
        if previous is not None:
            write_native_capture_mode(*previous)
        raise


class MemoryRange(ctypes.Structure):
    _fields_ = [("base", ctypes.c_void_p), ("length", ctypes.c_size_t)]


def qmmf_anonymous_ranges(smaps, *, include_small=False):
    heap = []
    heap_start = []
    arenas = []
    small_arenas = []
    for section in re.split(r"(?m)(?=^[0-9a-f]+-[0-9a-f]+ )", smaps):
        if not section:
            continue
        header, _, fields = section.partition("\n")
        columns = header.split(maxsplit=5)
        if len(columns) < 5 or columns[1] != "rw-p":
            continue
        name = columns[5] if len(columns) == 6 else ""
        if name not in ("", "[heap]"):
            continue
        values = dict(line.split(":", 1) for line in fields.splitlines() if ":" in line)
        anonymous = int(values["Anonymous"].split()[0])
        if (anonymous < (1024 if include_small else 4096) or
                int(values["Locked"].split()[0]) or
                {"io", "pf", "lo", "ht", "sh", "gd"}.intersection(values["VmFlags"].split())):
            continue
        start, end = (int(value, 16) for value in columns[0].split("-"))
        if name == "[heap]":
            split = min(start + PAGEOUT_HEAP_OFFSET, end)
            heap.append((split, end))
            heap_start.append((start, split))
        elif end - start >= PAGEOUT_BATCH // 2 and anonymous >= 4096:
            arenas.append((start, end))
        elif include_small:
            small_arenas.append((anonymous, start, end))
    # L still capture also leaves private recorder arenas smaller than 8 MiB.
    # Visit those only after the existing heap and large-area pass.
    return (heap + sorted(arenas, key=lambda bounds: bounds[1] - bounds[0], reverse=True) + heap_start +
            [(start, end) for _, start, end in sorted(small_arenas, reverse=True)])


def pageout_qmmf_anonymous(minimum, still_idle, *, refine=False):
    if memory_available() >= minimum:
        return
    swaps = Path("/proc/swaps").read_text().splitlines()[1:]
    if len(swaps) != 1 or swaps[0].split()[0] != "/dev/zram0":
        raise RuntimeError("相机的压缩交换暂不可用")
    with open("/proc/meminfo") as memory:
        swap_free = next(int(row.split()[1]) for row in memory if row.startswith("SwapFree:"))
    budget = min(PAGEOUT_LIMIT, (swap_free - PAGEOUT_RESERVE) * 1024)
    if budget < (4 * 1024**2 if refine else PAGEOUT_BATCH):
        raise RuntimeError("相机压缩交换余量不足")
    if os.uname().machine != "aarch64":
        raise RuntimeError("当前平台无法释放相机匿名页")

    pid = int((NATIVE / "producer.pid").read_text())
    if pid <= 1:
        raise RuntimeError("拍照缓冲服务尚未就绪")
    proc = Path("/proc") / str(pid)
    pidfd = os.pidfd_open(pid)
    try:
        if os.readlink(proc / "exe") != "/usr/bin/qmmf-server":
            raise RuntimeError("拍照缓冲服务已变更")
        page_size = os.sysconf("SC_PAGESIZE")
        target = minimum + PAGEOUT_HEADROOM
        syscall = _libc.syscall
        syscall.restype = ctypes.c_long
        deadline = time.monotonic() + (6.5 if refine else 4)
        with (proc / "pagemap").open("rb", buffering=0) as pages:
            # Splitting the remaining arenas finds resident pages in regions
            # that were too sparse at the first pass's 16 MiB granularity.
            passes = (PAGEOUT_BATCH, 4 * 1024**2, 1024**2) if refine else (PAGEOUT_BATCH,)
            for batch in passes:
                initial = memory_available()
                skipped = False
                if batch != PAGEOUT_BATCH:
                    with open("/proc/meminfo") as memory:
                        swap_free = next(int(row.split()[1]) for row in memory if row.startswith("SwapFree:"))
                    budget = min(budget, (swap_free - PAGEOUT_RESERVE) * 1024)
                ranges = qmmf_anonymous_ranges((proc / "smaps").read_text(),
                                               include_small=minimum >= LARGE_DIRECT_RAW_MEMORY)
                for start, end in ranges:
                    for base in range(start, end, batch):
                        available = memory_available()
                        if available >= target:
                            return
                        if (not refine and budget < PAGEOUT_BATCH) or time.monotonic() >= deadline:
                            if available >= minimum:
                                return
                            raise RuntimeError("相机尚未归还 HEIC 所需内存")
                        if available < PAGEOUT_FLOOR or (not refine and not still_idle()):
                            raise RuntimeError("相机状态不适合继续释放匿名页")
                        length = min(batch, end - base)
                        entries = os.pread(pages.fileno(), length // page_size * 8, base // page_size * 8)
                        resident = sum(entry >> 63 for entry, in struct.iter_unpack("<Q", entries)) * page_size
                        if resident < length // 4 or resident > budget:
                            continue
                        if refine and not still_idle():
                            raise RuntimeError("相机状态不适合继续释放匿名页")
                        region = MemoryRange(base, length)
                        # AArch64 process_madvise(2), MADV_PAGEOUT on verified
                        # unlocked private anonymous pages in qmmf-server.
                        result = syscall(ctypes.c_long(440), ctypes.c_int(pidfd), ctypes.byref(region),
                                         ctypes.c_size_t(1), ctypes.c_int(21), ctypes.c_uint(0))
                        if result != length:
                            error = ctypes.get_errno() if result < 0 else errno.EIO
                            if not refine or (error != errno.ENOMEM and not 0 < result < length):
                                raise OSError(error, "相机匿名页回收失败")
                            # A resident range can partially disappear while
                            # the native preview graph changes. Conservatively
                            # charge it and keep scanning eligible ranges.
                            skipped = True
                        budget -= resident
                        time.sleep(0.03)
                available = memory_available()
                if available >= minimum:
                    return
                if (available <= initial and not skipped) or budget < page_size:
                    break
        if memory_available() < minimum:
            raise RuntimeError("相机尚未归还 HEIC 所需内存")
    finally:
        os.close(pidfd)


def release_native_photo_memory(dimensions, storage, minimum=DISK_CAPTURE_MEMORY, *, refine=False):
    camera = Camera()
    fd = os.open(REBUILD_LOCK, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        if _flock(fd, 2 | 4):
            raise RuntimeError("相机正在释放拍照缓冲")
        if not camera.connect():
            raise RuntimeError("无法连接相机以释放拍照缓冲")
        deadline = time.monotonic() + 2
        while not camera.photo_idle():
            if camera.profile() != 5 or time.monotonic() >= deadline:
                raise RuntimeError("相机尚未完成本次拍照")
            time.sleep(0.1)
        original = camera.picture_format()
        geometry = picture_geometry(original)
        if DIMENSIONS.get(geometry) != dimensions or camera.picture_storage_format() != storage:
            raise RuntimeError("照片格式已变更")
        pageout_qmmf_anonymous(minimum, lambda: camera.photo_idle() and
                         camera.picture_format() == original and camera.picture_storage_format() == storage,
                         refine=refine)
    finally:
        camera.close()
        os.close(fd)


def single_photo_encoder_memory(dimensions, hdr):
    # The striped SDR worker and the M HDR worker have run below the
    # standalone burst budget. Keep that budget for the larger HDR render.
    return ENCODE_MEMORY if hdr and dimensions[0] > 4000 else SINGLE_ENCODE_MEMORY


def wait_for_native_encoder(dimensions, storage, log, *, minimum=ENCODE_MEMORY,
                            complete_direct_capture=False):
    deadline = time.monotonic() + 0.8
    while memory_available() < minimum and time.monotonic() < deadline:
        time.sleep(0.08)
    available = memory_available()
    if available < minimum:
        if complete_direct_capture:
            # The frame is already on disk. Let the native still controller
            # report capture complete so reclaim can wait for its idle state.
            # Keep the shutter ticket until encoding and publication finish.
            DIRECT_SHUTTER.unlink(missing_ok=True)
        release_native_photo_memory(dimensions, storage, minimum)
        log(f"HEIC native: 回收编码内存 {available} → {memory_available()} KiB")
    deadline = time.monotonic() + 6
    while memory_available() < minimum:
        if time.monotonic() >= deadline:
            raise RuntimeError("相机没有归还 HEIC 编码所需内存")
        time.sleep(0.15)


def recover_disk_capture_memory(mode, dimensions, log, *, pause_live=False, published_single_heic=False):
    if mode[2] != 2 or not STAMP.exists() or not ENABLED.exists() or native_capture_mode() != mode:
        return
    large = dimensions[0] > 4000
    minimum = LARGE_RECOVERY_MEMORY if large else DISK_CAPTURE_MEMORY
    available = memory_available()
    if available >= minimum:
        return
    volume = DISK_FRAME.parent.parent
    if volume.stat().st_dev == volume.parent.stat().st_dev:
        return
    if published_single_heic and direct_shutter_active():
        # The still controller waits for this link to go away before reporting
        # idle. STAMP still excludes the next shutter and format changes.
        # Retire the owned Bayer spool *before* dropping its direct link;
        # otherwise the normal cleanup no longer has proof of ownership.
        if mode[3] == 2:
            clear_direct_receipts()
        else:
            DIRECT_SHUTTER.unlink(missing_ok=True)
    with pause_for_heic() if pause_live else nullcontext():
        release_native_photo_memory(dimensions, mode[3], minimum)
        label = "L 档拍后回收" if large else "恢复下次拍摄内存"
        log(f"HEIC native: {label} {available} → {memory_available()} KiB")


def finish_native_heif_shot(mode, dimensions, log, *, pause_live=False, published_single_heic=False):
    # Free the disk slot and keep the shutter ticket until the idle graph is
    # ready. Neither another shutter nor a HEIC format switch may take it yet.
    if not clear_native_heif_shot(keep_ticket=True):
        return False
    REJECT.unlink(missing_ok=True)
    try:
        if not (direct_shutter_active() and mode[3] == 2 and dimensions[0] > 4000):
            recover_disk_capture_memory(mode, dimensions, log, pause_live=pause_live,
                                        published_single_heic=published_single_heic)
    except (OSError, RuntimeError, ValueError) as exc:
        log(f"HEIC 缓冲恢复: {exc}")
    finally:
        clear_native_heif_shot()
    return True


def reserve_native_frame(width, height, packed):
    if STAMP.exists():
        return
    if SLOT.exists() and (packed != 2 or not retire_stale_disk_slot()):
        return
    available = memory_available()
    length = PACK_BYTES if packed == 1 else width * height * 3 // 2
    if packed == 2:
        # Publish the mounted photo directory without allocating frame data.
        if available >= DISK_CAPTURE_MEMORY:
            reserve_disk_slot()
        return
    if available < max(900000, 875000 + (length + 1023) // 1024):
        return
    fd = os.open(SLOT.with_suffix(".tmp"), os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        with os.fdopen(fd, "wb") as stream:
            block = bytes(256 * 1024)
            while length:
                chunk = min(length, len(block))
                if stream.write(block[:chunk]) != chunk:
                    raise OSError("short HEIC frame reservation")
                length -= chunk
        if ENABLED.exists() and not STAMP.exists():
            os.link(SLOT.with_suffix(".tmp"), SLOT)
    finally:
        SLOT.with_suffix(".tmp").unlink(missing_ok=True)


def retire_stale_disk_slot():
    try:
        fd = os.open(SLOT, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as ticket:
            media = os.open(DISK_FRAME.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
            try:
                disk_ticket_stat(ticket.read(DISK_TICKET.size + 1), media, VOLUME_MAGIC)
            finally:
                os.close(media)
            return False
    except (FileNotFoundError, ValueError):
        pass
    # The producer also acquires STAMP before linking SLOT into a request.
    # Recovery may proceed only if no shutter has already acquired it.
    try:
        guard = os.open(STAMP, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    except FileExistsError:
        return False
    try:
        if not clear_native_heif_shot(keep_ticket=True):
            return False
        REJECT.unlink(missing_ok=True)
        return True
    finally:
        STAMP.unlink(missing_ok=True)
        os.close(guard)


def reserve_disk_slot():
    folder = DISK_FRAME.parent
    volume = folder.parent
    directory_flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    root = os.open(volume, directory_flags)
    try:
        if os.fstat(root).st_dev == volume.parent.stat().st_dev:
            return  # The internal media is detached while USB owns it.
        try:
            os.mkdir(folder.name, mode=0o700, dir_fd=root)
        except FileExistsError:
            pass
        media = os.open(folder.name, directory_flags, dir_fd=root)
    finally:
        os.close(root)
    try:
        if any(path.exists() for path in (SLOT, STAMP, REQUEST, READY)):
            return
        try:
            orphan = os.stat(DISK_FRAME.name, dir_fd=media, follow_symlinks=False)
        except FileNotFoundError:
            pass
        else:
            # Reclaim a previous reservation or an interrupted write. No
            # shutter can claim the file before the new slot is published.
            if (not stat.S_ISREG(orphan.st_mode) or orphan.st_uid != os.geteuid()
                    or orphan.st_size > ((DISK_CAPACITY + 4095) & ~4095)):
                raise ValueError("HEIC 磁盘暂存文件无效")
            os.unlink(DISK_FRAME.name, dir_fd=media)
        info = os.fstat(media)
        ticket = DISK_TICKET.pack(VOLUME_MAGIC, info.st_dev, info.st_ino, 0, disk_mount_id(media))
        marker, temporary = tempfile.mkstemp(dir=SLOT.parent)
        try:
            with os.fdopen(marker, "wb") as stream:
                stream.write(ticket)
            if ENABLED.exists() and not STAMP.exists():
                os.link(temporary, SLOT)
        finally:
            Path(temporary).unlink(missing_ok=True)
    finally:
        os.close(media)


def encode_native_still(frame, source, dimensions, *, identifier=None, paired_still=None):
    return publish_native_still(frame, source.with_suffix(".HEIC"), dimensions, source,
                                source_jpeg=True, identifier=identifier, paired_still=paired_still)


def publish_staged_still(stage, folder, name):
    if _renameat2 is None:
        os.link(stage, name, dst_dir_fd=folder, follow_symlinks=False)
        return
    if _renameat2(-100, os.fsencode(stage), folder, os.fsencode(name), 1):  # AT_FDCWD, RENAME_NOREPLACE
        failure = ctypes.get_errno()
        raise OSError(failure, os.strerror(failure), name)


def publish_native_still(frame, output, dimensions, metadata, *,
                         pixel_format="NV12", source_jpeg=False, identifier=None, paired_still=None,
                         finish_raw=None, hdr_source=None, single_thumbnail=False):
    """Publish a YUV still using capture-result TIFF or EXIF from a factory JPEG."""
    if pixel_format not in ("NV12", "NV21"):
        raise ValueError("HEIC 的 YUV 像素格式不受支持")
    width, height = dimensions
    raw = os.open(frame, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    reference = -1
    try:
        info = os.fstat(raw)
        if not stat.S_ISREG(info.st_mode) or info.st_size != width * height * 3 // 2:
            raise ValueError("HEIC 的 YUV 帧与当前照片尺寸不符")
        if output.exists() or output.is_symlink():
            raise FileExistsError(output)
        reference = os.open(metadata, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        original = os.fstat(reference)
        if not stat.S_ISREG(original.st_mode) or not original.st_size:
            raise ValueError("HEIC 拍摄元数据尚未写完")
        descriptor = "exif-fd" if source_jpeg else "tiff-fd"
        with tempfile.TemporaryDirectory(prefix=".magicaction5-heic-", dir=output.parent) as directory:
            stage = Path(directory) / "still.HEIC"
            arguments = [sys.executable, "-I", "-B", str(WORKER), f"{pixel_format.lower()}-fd:{raw}",
                         str(stage), str(PACKER), str(width), str(height), f"{descriptor}:{reference}"]
            if identifier is not None:
                arguments.append(identifier)
            if single_thumbnail:
                if identifier is not None or not output.is_relative_to("/mnt/media_rw/emulated/DCIM"):
                    raise ValueError("单预览仅用于内置存储的非动态 HEIC 单拍")
                arguments.append("--single-thumbnail")
            timeout = 20
            descriptors = (raw, reference)
            hdr_input = settings = None
            try:
                if hdr_source is not None:
                    raw_result, hdr_settings = hdr_source
                    with open(Path(directory) / "settings", "xb") as config:
                        config.write(hdr_settings)
                    hdr_input = open_direct_raw(dimensions, raw_result)
                    settings = os.open(Path(directory) / "settings", os.O_RDONLY | os.O_CLOEXEC)
                    descriptors = (hdr_input, settings, reference)
                    arguments = [sys.executable, "-I", "-B", str(WORKER), "--raw-hdr",
                                 str(hdr_input), str(settings), str(reference), str(stage),
                                 str(PACKER), str(width), str(height)]
                    if identifier is not None:
                        arguments.append(identifier)
                    elif single_thumbnail:
                        arguments.append("--single-thumbnail")
                    timeout = 38
                if memory_available() < single_photo_encoder_memory(dimensions, hdr_source is not None):
                    raise RuntimeError("相机尚未归还 HEIC 编码所需内存")
                result = subprocess.run(arguments, env=encoder_environment(),
                                        pass_fds=descriptors, timeout=timeout, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            finally:
                if hdr_input is not None:
                    os.close(hdr_input)
                if settings is not None:
                    os.close(settings)
                # Bayer is written by the camera app while the encoder runs.
                # Preserve its DNG even if the encoder exits with an error.
                if finish_raw is not None:
                    finish_raw()
            if result.returncode:
                lines = result.stderr.splitlines()
                raise RuntimeError(lines[-1] if lines else f"HEIC encoder exited {result.returncode}")
            if "exif-verified" not in result.stdout.splitlines():
                raise ValueError("HEIC EXIF 未通过写入校验")
            with stage.open("rb") as stream:
                brands = (b"ftypheix",) if hdr_source else (b"ftypheic", b"ftypmif1")
                if stream.read(12)[4:12] not in brands:
                    raise ValueError("硬件编码未生成有效 HEIC")
                os.fsync(stream.fileno())
            if paired_still is not None:
                shutil.copyfile(stage, paired_still)
                with paired_still.open("rb") as paired:
                    os.fsync(paired.fileno())
            folder = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            try:
                publish_staged_still(stage, folder, output.name)
                os.fsync(folder)
                if source_jpeg:
                    current = os.stat(metadata.name, dir_fd=folder, follow_symlinks=False)
                    if (not os.path.samestat(original, current) or original.st_size != current.st_size
                            or original.st_mtime_ns != current.st_mtime_ns
                            or original.st_ctime_ns != current.st_ctime_ns):
                        raise RuntimeError("HEIC 写入期间原厂 JPEG 已改变")
                    os.unlink(metadata.name, dir_fd=folder)
                    os.fsync(folder)
            finally:
                os.close(folder)
        return output
    finally:
        if reference >= 0:
            os.close(reference)
        os.close(raw)


def unpack_native_frame(native, destination, expected):
    decoder = ctypes.CDLL("libzstd.so.1").ZSTD_decompress
    decoder.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    decoder.restype = ctypes.c_size_t
    pixels = ctypes.create_string_buffer(PACK_BLOCK)
    if native.read(4) != b"MLZ1":
        raise ValueError("HEIC 无损暂存块未完成")
    while expected:
        header = native.read(8)
        if len(header) != 8:
            raise ValueError("HEIC 无损暂存块头不完整")
        count, length = struct.unpack("<II", header)
        if not 0 < count <= min(PACK_BLOCK, expected) or not 0 < length <= PACK_BLOCK + 4096:
            raise ValueError("HEIC 无损暂存块尺寸无效")
        block = native.read(length)
        if len(block) != length or decoder(pixels, count, block, length) != count:
            raise ValueError("HEIC 无损暂存块无法还原")
        destination.write(memoryview(pixels)[:count])
        expected -= count


def stage_native_frame(source, dimensions, packed):
    directory = tempfile.TemporaryDirectory(
        prefix=".magicaction5-heic-frame-", dir=DISK_FRAME.parent if packed == 2 else source.parent)
    try:
        frame = Path(directory.name) / "frame.nv12"
        fd = os.open(READY, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        with os.fdopen(fd, "rb") as native:
            info = os.fstat(native.fileno())
            expected = dimensions[0] * dimensions[1] * 3 // 2
            reservations = {0: expected, 1: PACK_BYTES, 2: DISK_TICKET.size}
            if not stat.S_ISREG(info.st_mode) or info.st_size != reservations[packed]:
                raise ValueError("HEIC 缓冲无效")
            if packed == 2:
                ticket = native.read(DISK_TICKET.size)
                disk = os.open(DISK_FRAME, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    info, size = disk_frame_stat(ticket, fd=disk)
                    if size != expected or info.st_size != ((size + 4095) & ~4095):
                        raise ValueError("HEIC 磁盘暂存大小无效")
                    os.ftruncate(disk, size)
                    DISK_FRAME.rename(frame)
                finally:
                    os.close(disk)
            else:
                with frame.open("xb") as destination:
                    if packed:
                        unpack_native_frame(native, destination, expected)
                    else:
                        shutil.copyfileobj(native, destination, length=256 * 1024)
                    destination.flush()
                    os.fsync(destination.fileno())
        if frame.stat().st_size != expected:
            raise ValueError("HEIC 缓冲写入不完整")
        if not clear_native_heif_shot(keep_ticket=True):
            raise RuntimeError("HEIC 缓冲仍由相机持有")
        return directory, frame
    except BaseException:
        directory.cleanup()
        raise


def disk_capture_dimensions():
    fd = os.open(READY, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    with os.fdopen(fd, "rb") as stream:
        _, size = disk_frame_stat(stream.read(DISK_TICKET.size))
    dimensions = DISK_DIMENSIONS.get(size)
    if dimensions is None:
        raise ValueError("HEIC 磁盘暂存照片尺寸不受支持")
    return dimensions


def live_shutter():
    with STAMP.open("rb") as receipt:
        started = os.fstat(receipt.fileno()).st_mtime_ns
        record = receipt.read(LIVE_RECEIPT.size + 1)
    if not record:
        return started, None
    if len(record) != LIVE_RECEIPT.size:
        raise ValueError("HEIC Live Photo 快门回执无效")
    wall, = LIVE_RECEIPT.unpack(record)
    return started, wall


def wait_for_live_spool(wall, log=None):
    # The clip is three seconds of actual frames. Stock still capture can
    # interrupt the preview by up to 2.5 seconds before it resumes.
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        try:
            timing = spool_header(HEIC_READY)
        except FileNotFoundError:
            pass
        else:
            if timing[2] == wall:
                return timing
            HEIC_READY.unlink(missing_ok=True)
        failure = HEIC_READY.with_name("live.heic.failure")
        try:
            record = direct_receipt(failure, 96)
        except FileNotFoundError:
            pass
        else:
            stamp, _, reason = record.partition(b" ")
            if stamp == str(wall).encode():
                if log:
                    log(f"HEIC Live Photo: 动态片段中止 ({reason.decode('ascii', 'replace').strip()})")
                return None
        time.sleep(0.05)
    return None


def publish_live_heic(frame, output, dimensions, metadata, timing, *,
                      pixel_format="NV12", source_jpeg=False, hdr_source=None):
    identifier = str(uuid.uuid4()).upper()
    with stage_live_photo(output, HEIC_READY, timing) as (pair, movie):
        write_paired_movie(movie, pair / (output.stem + ".MOV"), identifier, *timing[:2], VISIBLE_NS)
        destination = publish_native_still(frame, output, dimensions, metadata,
                                           pixel_format=pixel_format, source_jpeg=source_jpeg,
                                           identifier=identifier, paired_still=pair / output.name,
                                           hdr_source=hdr_source)
    return destination


def direct_raw_result(record, dimensions):
    try:
        receipt = direct_receipt(DIRECT_RAW_FRAME, RAW_FRAME.size)
        gains = direct_receipt(DIRECT_GAIN, 768 * 1024)
    except FileNotFoundError:
        return None
    if len(receipt) != RAW_FRAME.size:
        return None
    timestamp, width, height, device, inode, mount = RAW_FRAME.unpack(receipt)
    if timestamp != record["timestamp_ns"] or (width, height) != dimensions:
        raise ValueError("DNG 的 Bayer 帧与 HEIC 拍摄不一致")
    for sample in RAW_GAIN.iter_unpack(gains[:len(gains) // RAW_GAIN.size * RAW_GAIN.size]):
        if sample[0] == timestamp:
            return (device, inode, mount), sample[1:]
    return None


def wait_for_direct_raw(record, dimensions, deadline):
    while direct_shutter_active() and not REJECT.exists():
        result = direct_raw_result(record, dimensions)
        if result is not None:
            return result
        if time.monotonic() >= deadline:
            break
        time.sleep(0.04)
    raise RuntimeError("相机未完成本次 HEIC 的 Bayer 写入")


def scale_dng_thumbnail(nv21, width, height):
    """Use the center of each sample cell, keeping interleaved VU pairs intact."""
    out_w, out_h = 160, 120 if width * 3 == height * 4 else 90
    xs = [(2 * x + 1) * width // (2 * out_w) for x in range(out_w)]
    # The source chroma plane is half the width in VU pairs and half the
    # height in rows; use the same center-based mapping as for luma.
    uv_xs = [2 * ((2 * x + 1) * (width // 2) // out_w) for x in range(out_w // 2)]
    out = bytearray()
    for y in range(out_h):
        offset = ((2 * y + 1) * height // (2 * out_h)) * width
        out.extend(nv21[offset + x] for x in xs)
    for y in range(out_h // 2):
        offset = width * height + ((2 * y + 1) * (height // 2) // out_h) * width
        for x in uv_xs:
            out.extend(nv21[offset + x:offset + x + 2])
    return out, out_w, out_h


def encode_dng_preview(record, dimensions, *, path=None, log=None):
    data = direct_receipt(DNG_PREVIEW if path is None else path, DNG_PREVIEW_YUV_LIMIT)
    header = DIRECT_FRAME_LAYOUT.size
    if len(data) < header:
        raise ValueError("DNG 预览回执不完整")
    timestamp, width, height = DIRECT_FRAME_LAYOUT.unpack_from(data)
    raw_width, raw_height = dimensions
    expected_width = 960 if raw_width * 3 == raw_height * 4 else 1280
    if (timestamp != record["timestamp_ns"] or (width, height) != (expected_width, 720) or
            len(data) != header + width * height * 3 // 2):
        raise ValueError("DNG 预览与本次 Bayer 曝光不匹配")
    return encode_dng_images(memoryview(data)[header:], width, height, log)


def burst_companion_preview(frame, stamp, dimensions, log):
    # Reuse the HEIC thumbnail's same-exposure, raw NV21 samples. The
    # primary ISP buffer and tmpfs queue have already been returned.
    match = BURST_TILE_NAME.fullmatch(frame.name)
    if not match or int(match[2]) != stamp:
        raise ValueError("连拍预览时间戳不匹配")
    height = 240 if dimensions[0] * 3 == dimensions[1] * 4 else 180
    size = 320 * height * 3 // 2
    fd = os.open(frame.with_suffix(".preview"), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_size != size:
            raise ValueError("连拍预览尺寸无效")
        nv21 = stream.read(size)
    if len(nv21) != size:
        raise ValueError("连拍预览不完整")
    return encode_dng_images(nv21, 320, height, log)


def encode_dng_images(nv21, width, height, log):
    preview = encode_dng_jpeg(nv21, width, height)
    try:
        thumbnail = encode_dng_jpeg(*scale_dng_thumbnail(nv21, width, height))
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        if log is not None:
            log(f"仅 RAW: 缩略图不可用，保留回看 JPEG ({exc})")
        thumbnail = None
    return preview, thumbnail


def encode_dng_jpeg(nv21, width, height):
    result = subprocess.run(
        ["/usr/bin/gst-launch-1.0", "-q",
         "--gst-plugin-load=/usr/lib/gstreamer-1.0/libgstcoreelements.so,"
         "/usr/lib/gstreamer-1.0/libgstrawparse.so,/usr/lib/gstreamer-1.0/libgstjpeg.so",
         "fdsrc", "fd=0", "!", "rawvideoparse", "format=nv21",
         f"width={width}", f"height={height}", "!", "jpegenc", "quality=85", "!", "fdsink", "fd=1"],
        input=nv21, capture_output=True, check=True, timeout=2.0,
        env=dict(os.environ, GST_PLUGIN_SYSTEM_PATH_1_0="", GST_PLUGIN_PATH_1_0="",
                 GST_REGISTRY=str(NATIVE / "dng-preview-gst-registry.bin")))
    jpeg = result.stdout
    scan, size, mpf, _ = jpeg_header(jpeg)
    if size != (width, height) or mpf is not None or scan_end(jpeg, scan, len(jpeg)) != len(jpeg):
        raise ValueError("DNG 预览 JPEG 格式或尺寸无效")
    return jpeg, width, height


@contextmanager
def prepare_dng(source, fd, directory, dimensions, record, fields, calibration, gain, *,
                preview=None, thumbnail=None, log=None):
    """Choose a fully synced candidate, retaining the original Bayer until then."""
    with ExitStack() as cleanup:
        candidate = source
        if PHOTO_ENCODING[1]:
            try:
                tmp = cleanup.enter_context(tempfile.TemporaryDirectory(prefix=".magicaction5-raw-", dir=directory))
                staged = Path(tmp) / "tiled.DNG"
                with staged.open("xb") as stream:
                    sizes = heif_dng.compress_tiles(PACKER, fd, stream.fileno(), dimensions)
                    embedded = heif_dng.write_header(stream.fileno(), dimensions, record, fields, calibration, gain,
                                                     preview=preview, thumbnail=thumbnail, tiles=sizes)
                    if preview is not None and not embedded:
                        raise OSError("无损 RAW 预览写入失败")
                candidate = staged
            except (AttributeError, OSError, ValueError) as exc:
                # Release any partial output before falling back, especially on ENOSPC.
                cleanup.close()
                if log is not None:
                    log(f"无损 RAW 压缩失败，保留未压缩 RAW ({exc})")
        if candidate == source:
            embedded = heif_dng.write_header(fd, dimensions, record, fields, calibration, gain,
                                             preview=preview, thumbnail=thumbnail)
        yield candidate, embedded


def open_direct_raw(dimensions, raw_result):
    (device, inode, mount), _ = raw_result
    fd = os.open(DIRECT_RAW, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    try:
        info = os.fstat(fd)
        payload = dimensions[0] * dimensions[1] * 2
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                (info.st_dev, info.st_ino, disk_mount_id(fd)) != (device, inode, mount) or
                info.st_size != heif_dng.HEADER_BYTES + ((payload + 4095) & ~4095)):
            raise ValueError("DNG 的 Bayer 磁盘暂存无效")
        return fd
    except BaseException:
        os.close(fd)
        raise


def publish_direct_dng(output, dimensions, record, exif_fields, raw_result, *, unique_name=False,
                       preview=None, thumbnail=None, log=None):
    (_, _, mount), gain = raw_result
    calibration = heif_dng.parse_calibration(direct_receipt(DIRECT_RAW_PROFILE, 4096))
    fd = open_direct_raw(dimensions, raw_result)
    with os.fdopen(fd, "rb") as raw:
        with prepare_dng(DIRECT_RAW, fd, output.parent, dimensions, record, exif_fields, calibration, gain,
                         preview=preview, thumbnail=thumbnail, log=log) as (stage, embedded):
            if preview is not None and not embedded and log is not None:
                log("RAW: JPEG 预览写入失败，已保留 Bayer 数据")
            folder = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
            try:
                if stage != DIRECT_RAW or disk_mount_id(folder) == mount:
                    output = publish_dng_file(stage, folder, output, unique_name)
                else:
                    with tempfile.TemporaryDirectory(prefix=".magicaction5-dng-", dir=output.parent) as temporary:
                        copy = Path(temporary) / "still.DNG"
                        with copy.open("xb") as stream:
                            shutil.copyfileobj(raw, stream, length=256 * 1024)
                            stream.flush()
                            os.fsync(stream.fileno())
                        output = publish_dng_file(copy, folder, output, unique_name)
                os.fsync(folder)
            finally:
                os.close(folder)
    return output


def publish_dng_file(stage, folder, output, unique_name):
    try:
        publish_staged_still(stage, folder, output.name)
        return output
    except FileExistsError:
        if not unique_name:
            raise
    # The stock name allocator can reuse its number for two RAW shutters
    # in the same second. Keep both original Bayer frames.
    for sequence in range(1, 32):
        destination = output.with_name(f"{output.stem}_{sequence:03d}.DNG")
        try:
            publish_staged_still(stage, folder, destination.name)
            return destination
        except FileExistsError:
            continue
    raise FileExistsError(output)


def publish_direct_heic(frame, output, dimensions, record, live_timing, *,
                        raw_result=None, raw_deadline=None, hdr_mode=0, single_thumbnail=False, log=None):
    fields = capture_exif_fields(record)
    hdr_source = None
    save_raw = hdr_mode != 1 and (raw_result is not None or raw_deadline is not None)

    def finish_raw():
        nonlocal save_raw
        if not save_raw:
            return
        save_raw = False
        result = raw_result or wait_for_direct_raw(record, dimensions, raw_deadline)
        preview = thumbnail = None
        try:
            preview, thumbnail = encode_dng_preview(record, dimensions, log=log)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            if log is not None:
                log(f"HEIC+RAW: 同帧 DNG 预览不可用，保留 Bayer ({exc})")
        publish_direct_dng(output.with_suffix(".DNG"), dimensions, record, fields, result,
                           preview=preview, thumbnail=thumbnail, log=log)

    try:
        if hdr_mode:
            if raw_result is None:
                if raw_deadline is None:
                    raise RuntimeError("HDR HEIC 缺少同一次曝光的 RAW")
                raw_result = wait_for_direct_raw(record, dimensions, raw_deadline)
            calibration = heif_dng.parse_calibration(direct_receipt(DIRECT_RAW_PROFILE, 4096))
            settings = heif_dng.hdr_render_settings(calibration, record, raw_result[1])
            # Render from the verified, page-aligned Bayer spool. Only then can
            # publication turn it into an uncompressed or tiled, dual-preview DNG.
            hdr_source = raw_result, settings
        elif raw_result is not None:
            finish_raw()

        exif = frame.parent / "capture.tiff"
        with exif.open("xb") as stream:
            stream.write(heif_dng.encode_tiff({}, fields))
        if live_timing is None:
            return publish_native_still(frame, output, dimensions, exif, pixel_format="NV21",
                                        finish_raw=finish_raw if save_raw else None,
                                        hdr_source=hdr_source, single_thumbnail=single_thumbnail)
        return publish_live_heic(frame, output, dimensions, exif, live_timing, pixel_format="NV21",
                                 hdr_source=hdr_source)
    finally:
        # Also cover errors before the encoder subprocess could be started.
        finish_raw()


def direct_burst_frames(directory, wall, count, metadata, folders, *, raw_only=False):
    """Pair the queued images by sensor timestamp before assigning DCF suffixes."""
    queued = {}
    timestamps = set()
    # Scratch files are on the internal exFAT mount, which reports the mount mode.
    for path in directory.iterdir():
        if raw_only:
            if path.suffix != ".rawz" or not path.stem.isascii() or not path.stem.isdecimal():
                continue
            index, timestamp = len(queued) + 1, int(path.stem)
        else:
            match = BURST_TILE_NAME.fullmatch(path.name)
            if not match:
                continue
            index, timestamp = map(int, match.groups())
        info = path.lstat()
        if (not 1 <= index <= count or index in queued or not timestamp or timestamp in timestamps
                or not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()):
            raise ValueError("HEIC 连拍帧无效")
        if not 0 < info.st_size <= (81 if raw_only else 65) * 1024**2:
            raise ValueError("HEIC 连拍压缩帧尺寸无效")
        queued[index] = (timestamp, path)
        timestamps.add(timestamp)
    if len(queued) != count:
        return None

    records = {}
    for line in metadata.split(b"\n")[:-1]:
        record = json.loads(line)
        if not isinstance(record, dict):
            raise ValueError("HEIC 连拍曝光回执无效")
        timestamp = record.get("timestamp_ns")
        if type(timestamp) is int and timestamp in timestamps and record.get("requested_wall_ns") == wall:
            records.setdefault(timestamp, record)
    if len(records) != count:
        return None

    # The sensor has its own clock offset. Anchor the exposure series to the
    # result callback with the least observed delivery delay and keep the
    # true sensor spacing across a wall-clock second boundary.
    ordered = sorted(queued.values())
    offsets = []
    for timestamp, _ in ordered:
        received = records[timestamp].get("received_wall_ns")
        if type(received) is not int or not wall <= received <= wall + 8_000_000_000:
            raise ValueError("HEIC 连拍帧到达时间无效")
        offsets.append(received - timestamp)
    offset = min(offsets)
    if ordered[0][0] + offset < wall - 100_000_000:
        raise ValueError("HEIC 连拍传感器时间无效")
    offset = max(offset, wall - ordered[0][0])

    result = []
    for index, (timestamp, path) in enumerate(ordered, 1):
        record = records[timestamp]
        output = direct_photo_path(record.get("output"), folders, raw_only=raw_only)
        record["frame_wall_ns"] = timestamp + offset
        output = output.with_name(f"{output.stem}_{index:03d}.HEIC")
        result.append((path, output, record))
    if len({record["output"] for _, _, record in result}) != 1:
        raise ValueError("HEIC 连拍帧来自不同拍摄组")
    return result


def save_direct_burst(mode, started, log, *, raw_only=False):
    plan = direct_receipt(BURST / "plan", BURST_PLAN.size)
    if len(plan) != BURST_PLAN.size or not direct_shutter_active():
        raise ValueError("HEIC 连拍票据无效")
    wall, width, height, count, interval, storage, reserved = BURST_PLAN.unpack(plan)
    dimensions = width, height
    # The format selection can predate an aspect change. The active still
    # graph owns geometry, while the selection owns the encoding and storage.
    graph = direct_app_geometry()
    # Linux timestamps a new inode with its coarse realtime clock. Its mtime
    # can precede the higher-resolution request time by a scheduler tick.
    if (graph != dimensions or mode[2:] != (2, storage) or storage not in (1, 2)
            or (raw_only and storage != 2) or reserved or not 2 <= count <= 30 or not 100 <= interval <= 1000
            or not -50_000_000 <= started - wall <= 2_000_000_000):
        raise ValueError(f"HEIC 连拍规格无效 (取景 {graph}，格式 {mode[2:]}, {width}×{height}, {count}×{interval}ms, "
                         f"票据偏移 {(started - wall) / 1e6:.2f}ms)")
    args = [sys.executable, "-I", "-B", str(WORKER)]
    spec = [str(PACKER), str(width), str(height), str(count)]
    if storage == 2:
        spec.append("raw")
    with tempfile.TemporaryDirectory(prefix=".magicaction5-burst-", dir=DISK_FRAME.parent) as work:
        scratch = Path(work)
        compact = storage == 2 and (
            (width > 4000 and (count >= 6 or (count == 3 and not raw_only)))
            or (width <= 4000 and count == 30)
        )
        raw = burst_raw_directory(wall) if storage == 2 else None
        if raw_only:
            if compact:
                run_burst_worker(args + ["--spill-bayer-blocks", str(BURST), str(raw), *spec], scratch)
        elif compact:
            # Both streams stage compactly before hardware encoding starts.
            spill_burst_raw_pair(args, spec, Path(work), wall)
            wait_for_native_encoder(dimensions, storage, log)
            spill = burst_nv21_directory(wall)
            run_burst_worker(args + ["--encode-spilled-tiles", str(spill), work, *spec], scratch)
        elif width > 4000 and count == 9:
            spill = scratch / "nv21"
            spill.mkdir()
            run_burst_worker(args + ["--spill-burst-frames", str(BURST), str(spill), *spec], scratch)
            wait_for_native_encoder(dimensions, storage, log)
            run_burst_worker(args + ["--encode-spilled-tiles", str(spill), work, *spec], scratch)
        else:
            run_burst_worker(args + ["--encode-burst-tiles", str(BURST), work, *spec], scratch)
        deadline = time.monotonic() + (5 if storage == 2 else 1)
        while time.monotonic() < deadline:
            if (BURST / "submitted").exists() and (BURST / "capture.done").exists():
                if (BURST / "abort").exists():
                    break
                try:
                    metadata = direct_receipt(DIRECT_METADATA, 96 * 1024)
                except FileNotFoundError:
                    metadata = b""
                if storage == 2 and not (BURST / "raw.done").exists():
                    time.sleep(.025)
                    continue
                frames = direct_burst_frames(raw if raw_only else scratch, wall, count, metadata,
                                             set(media_folders()), raw_only=raw_only)
                if frames:
                    publish_direct_burst(args, spec, scratch, frames, log, raw=raw,
                                         dimensions=dimensions, raw_only=raw_only)
                    return
            time.sleep(.025)
        reason = REJECT.read_text().strip() if REJECT.exists() else "未收齐相机帧或曝光回执"
        raise RuntimeError(f"HEIC 连拍失败 ({reason})")


def spill_burst_raw_pair(args, spec, work, wall):
    commands = {"--spill-bayer-blocks": burst_raw_directory(wall),
                "--spill-compact-nv21": burst_nv21_directory(wall)}
    with (work / "capture-spill.log").open("w+b") as trace:
        def failure(message):
            try:
                capture_error = REJECT.read_text().strip()
            except FileNotFoundError:
                capture_error = ""
            if capture_error:
                return RuntimeError(f"{message} ({capture_error})")
            size = os.fstat(trace.fileno()).st_size
            output = os.pread(trace.fileno(), 2048, max(size - 2048, 0)).decode(errors="replace").splitlines()
            return RuntimeError(f"{message}: {output[-1]}" if output else message)

        workers = []
        try:
            for action, destination in commands.items():
                workers.append(subprocess.Popen(args + [action, str(BURST), str(destination), *spec],
                                                stdin=subprocess.DEVNULL, stdout=trace, stderr=trace))
            deadline = time.monotonic() + 12
            while not all((BURST / name).exists() for name in ("submitted", "capture.done", "raw.done")):
                if ((BURST / "abort").exists() or time.monotonic() >= deadline or
                        any(worker.poll() not in (None, 0) for worker in workers)):
                    raise failure("HEIC+RAW 连拍未收齐曝光数据")
                time.sleep(.025)
            if (BURST / "abort").exists() or any(worker.wait(timeout=7) for worker in workers):
                raise failure("HEIC+RAW 连拍暂存失败")
        finally:
            for worker in workers:
                if worker.poll() is None:
                    worker.kill()
                    worker.wait(timeout=2)


def run_burst_worker(arguments, scratch):
    # Use a separate process for GStreamer and a file for firmware logs.
    trace = scratch / "worker.log"
    with trace.open("wb") as output:
        result = subprocess.run(arguments, env=encoder_environment(), stdin=subprocess.DEVNULL,
                                stdout=output, stderr=output, timeout=19)
    if result.returncode:
        with trace.open("rb") as output:
            output.seek(max(0, trace.stat().st_size - 4096))
            lines = output.read().decode(errors="replace").splitlines()
        raise RuntimeError(lines[-1] if lines else f"HEIC burst worker exited {result.returncode}")


def burst_nv21_directory(wall):
    return DISK_FRAME.parent / f".nv21-burst-{wall}"


def burst_raw_directory(wall):
    return DISK_FRAME.parent / f".raw-burst-{wall}"


def stage_burst_dngs(destination, frames, directory, dimensions, *, raw_only=False, log=None):
    raw_names = {f"{record['timestamp_ns']}.rawz" for _, _, record in frames}
    if {path.name for path in directory.iterdir()} != raw_names:
        raise ValueError("DNG 连拍的 Bayer 数量或传感器时间戳错误")
    receipts = direct_receipt(DIRECT_GAIN, 768 * 1024)
    gains = {}
    for stamp, *grid in RAW_GAIN.iter_unpack(receipts):
        gains.setdefault(stamp, grid)
    calibration = heif_dng.parse_calibration(direct_receipt(DIRECT_RAW_PROFILE, 4096))
    restore = ctypes.CDLL(str(PACKER)).ml_heif_restore_raw_blocks
    restore.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_size_t]
    restore.restype = ctypes.c_int
    extent = math.prod(dimensions) * 2
    all_previews = True
    for frame, _, record in frames:
        stamp = record["timestamp_ns"]
        if stamp not in gains:
            raise ValueError("DNG 连拍缺少本帧镜头增益")
        fd = os.open(directory / f"{stamp}.rawz", os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        target = destination / frame.with_suffix(".DNG").name
        with os.fdopen(fd, "rb") as source, target.open("x+b") as output:
            info = os.fstat(fd)
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                    or not 0 < info.st_size <= extent + 1024**2):
                raise ValueError("DNG 连拍的 Bayer 暂存无效")
            if restore(fd, output.fileno(), extent):
                raise ValueError("DNG 连拍的 Bayer 恢复失败")
            preview = thumbnail = None
            try:
                if raw_only:
                    preview, thumbnail = encode_dng_preview(record, dimensions,
                                                            path=BURST / f"preview-{stamp}.nv21", log=log)
                else:
                    preview, thumbnail = burst_companion_preview(frame, stamp, dimensions, log)
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                if log is not None:
                    log(f"RAW 连拍: {stamp} 预览不可用，保留 Bayer ({exc})")
            with prepare_dng(target, output.fileno(), destination, dimensions, record, capture_exif_fields(record),
                             calibration, gains[stamp], preview=preview, thumbnail=thumbnail, log=log) as (stage, embedded):
                if stage != target:
                    # Both paths belong to this unpublished burst staging directory.
                    os.replace(stage, target)
                all_previews &= bool(embedded and thumbnail)
            if hasattr(os, "posix_fadvise"):
                os.posix_fadvise(source.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
                os.posix_fadvise(output.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    return all_previews


def publish_direct_burst(args, spec, scratch, frames, log, *, raw, dimensions, raw_only=False):
    parent = frames[0][1].parent
    for frame, output, record in frames:
        if (output.parent != parent or (not raw_only and os.path.lexists(output)) or
                (raw is not None and os.path.lexists(output.with_suffix(".DNG")))):
            raise ValueError("HEIC 连拍目标文件已存在或目录发生变化")
        if not raw_only:
            with frame.with_suffix(".tiff").open("xb") as exif:
                exif.write(capture_result_tiff(record))
    with tempfile.TemporaryDirectory(prefix=".magicaction5-stills-", dir=parent) as destination:
        if not raw_only:
            run_burst_worker(args + ["--pack-burst-tiles", str(scratch), destination, *spec], scratch)
        stage = Path(destination)
        all_previews = raw is not None and stage_burst_dngs(stage, frames, raw, dimensions,
                                                          raw_only=raw_only, log=log)
        folder = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
        try:
            for frame, output, record in frames:
                if raw is not None:
                    publish_staged_still(stage / frame.with_suffix(".DNG").name, folder, output.with_suffix(".DNG").name)
                if not raw_only:
                    publish_staged_still(stage / frame.with_suffix(".HEIC").name, folder, output.name)
                label, saved = ("仅 RAW", output.with_suffix(".DNG")) if raw_only else ("HEIC", output)
                log(f"{label} 连拍 {saved.name} sensor_ns={record['timestamp_ns']}")
            os.fsync(folder)
        finally:
            os.close(folder)
        if raw_only:
            if not all_previews or not frames[0][2]["output"].endswith(".DNG"):
                return
            published = [output.with_suffix(".DNG") for _, output, _ in frames]
        else:
            if not parent.is_relative_to("/mnt/media_rw/emulated/DCIM"):
                return
            published = [output for _, output, _ in frames]
        try:
            write_photo_publications(frames[0][2]["requested_wall_ns"], published)
        except (OSError, ValueError, OverflowError) as exc:
            log(f"连拍: 入库回执不可用，已保留成片 ({exc})")


def finish_direct_burst():
    submitted = BURST / "submitted"
    capture_drained = BURST / "capture.drained"
    raw_done = BURST / "raw.done"
    abort = BURST / "abort"
    try:
        fd = os.open(abort, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
    except FileExistsError:
        pass
    else:
        os.close(fd)
    # Keep the admission receipt until the stock scheduler has left the
    # group. Otherwise a late dispatcher could fall through to stock JPEG.
    raw = None
    wall = None
    try:
        wall, _, _, count, _, storage, _ = BURST_PLAN.unpack(direct_receipt(BURST / "plan", BURST_PLAN.size))
        if storage == 2:
            raw = burst_raw_directory(wall)
    except (FileNotFoundError, struct.error):
        pass
    def receipt_count(path):
        try:
            shot, frames, reserved = BURST_COUNT.unpack(direct_receipt(path, BURST_COUNT.size))
        except (FileNotFoundError, ValueError, struct.error):
            return None
        if shot == wall and not reserved and frames <= count:
            return frames
        return None

    drained = False
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if submitted.exists() and (raw is None or not raw.exists() or raw_done.exists()):
            accepted = receipt_count(submitted) if wall is not None else None
            if not accepted:
                break
            drained = receipt_count(capture_drained) == accepted and (raw is None or raw_done.exists())
            if drained:
                break
        time.sleep(.05)
    # An aborted group can submit fewer frames than requested. Finalize it
    # only after QMMF confirms each accepted frame and the Bayer worker exits.
    if drained:
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(dir=NATIVE, prefix=".burst-drained.", delete=False) as receipt:
                temporary = Path(receipt.name)
                receipt.write(struct.pack("<Q", wall))
            temporary.replace(BURST_DRAINED)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)
    if raw is not None and (BURST / "raw.done").exists():
        shutil.rmtree(raw, ignore_errors=True)
        shutil.rmtree(burst_nv21_directory(wall), ignore_errors=True)
    shutil.rmtree(BURST)
    clear_native_heif_shot()


def recycle_large_burst_pool(dimensions, storage):
    # The QMMF still streams already returned their buffers. The original
    # snapshot graph can retain several 96 MiB allocations after a long burst.
    retained = 0
    for buffer in Path("/sys/kernel/dmabuf/buffers").iterdir():
        try:
            if (buffer / "exporter_name").read_text().strip() == "qcom,dji_cam":
                size = int((buffer / "size").read_text())
                if size >= 96 * 1024**2:
                    retained += size
        except FileNotFoundError:
            continue
    if retained < 2 * 96 * 1024**2:
        return
    health(DISK_CAPTURE_MEMORY)
    camera = Camera()
    try:
        if (camera.connect() and camera.photo_idle() and
                DIMENSIONS.get(picture_geometry(camera.picture_format())) == dimensions and
                camera.picture_storage_format() == storage):
            refresh_native_heif_preview(camera, recycle=True)
    finally:
        camera.close()


def recover_burst_headroom(mode, log):
    try:
        request = direct_receipt(BURST_HEADROOM, BURST_MEMORY_REQUEST.size)
    except FileNotFoundError:
        return
    try:
        if len(request) != BURST_MEMORY_REQUEST.size:
            return
        width, height, minimum, count = BURST_MEMORY_REQUEST.unpack(request)
        dimensions = width, height
        packed, storage = mode[2:]
        maximum = 1_470_000 if storage == 2 and width > 4000 else 1_250_000
        if not (packed == 2 and storage in (1, 2) and 950_000 < minimum <= maximum
                and 2 <= count <= 30
                and not STAMP.exists() and memory_available() < minimum
                and direct_app_geometry() == dimensions):
            return
        try:
            refine = count == 9 and (width == 7296 or (width == 8000 and storage == 2))
            if width > 4000 and storage == 2 and count >= 6:
                try:
                    recycle_large_burst_pool(dimensions, storage)
                except (RuntimeError, OSError) as error:
                    if not refine or direct_app_geometry() != dimensions:
                        raise
                    # A rejected rebuild need not discard this shutter if
                    # the same graph is still producing fresh preview frames.
                    wait_for_photo_preview(int(direct_receipt(LOADED, 32)))
                    log(f"HEIC 连拍继续回收匿名页 ({error})")
            release_native_photo_memory(dimensions, storage, minimum, refine=refine)
        except (RuntimeError, OSError) as error:
            log(f"HEIC 连拍准备内存: {error}")
    finally:
        BURST_HEADROOM.unlink(missing_ok=True)


def watch_native_heif(log):
    last_error = None
    while True:
        if not ENABLED.exists():
            last_error = None
            time.sleep(0.15)
            continue
        files = None
        try:
            mode = native_capture_mode()
            raw_only = RAW_OUTPUT.is_file()
            dimensions, packed, storage = mode[:2], mode[2], mode[3]
            files = ShotFiles()
            recent = {}
            raw_complete = None
            while ENABLED.exists() or STAMP.exists():
                if not STAMP.exists() and (native_capture_mode() != mode or RAW_OUTPUT.is_file() != raw_only):
                    break
                now = time.time_ns()
                for path in files.drain():
                    if STOCK_NAME.fullmatch(path.with_suffix(".JPG").name):
                        # DCF timestamps are assigned before the GStreamer request.
                        # The watched close event occurs after the shutter ticket.
                        recent[path] = time.time_ns()
                recent = {path: stamp for path, stamp in recent.items() if now - stamp < 30_000_000_000}
                if STAMP.exists():
                    started, live_wall = live_shutter()
                    if (BURST / "plan").exists():
                        burst_mode = native_capture_mode()
                        try:
                            save_direct_burst(burst_mode, started, log, raw_only=raw_only)
                        finally:
                            finish_direct_burst()
                        recent.clear()
                        continue
                    if raw_only:
                        if raw_complete == started:
                            clear_native_heif_shot()
                            time.sleep(0.08)
                            continue
                        captured = direct_app_geometry()
                        result = (direct_photo(captured, raw_only=True)
                                  if captured and READY.exists() and direct_shutter_active() else None)
                        if result:
                            output, record = result
                            raw_result = direct_raw_result(record, captured)
                            if raw_result is not None and not REJECT.exists():
                                raw_complete = started
                                try:
                                    try:
                                        preview, thumbnail = encode_dng_preview(record, captured, log=log)
                                    except (OSError, ValueError, subprocess.SubprocessError) as exc:
                                        log(f"仅 RAW: JPEG 预览不可用 ({exc})")
                                        preview = thumbnail = None
                                    dng = publish_direct_dng(output.with_suffix(".DNG"), captured, record,
                                                             capture_exif_fields(record), raw_result, unique_name=True,
                                                             preview=preview, thumbnail=thumbnail, log=log)
                                    if preview is not None and thumbnail is not None:
                                        try:
                                            report_photo_publication(output, dng, record)
                                        except (OSError, ValueError) as exc:
                                            log(f"仅 RAW: 入库交接失败，已保留 {dng.name} ({exc})")
                                    log(f"仅 RAW {dng.name} sensor_ns={record['timestamp_ns']}")
                                finally:
                                    # Native idle follows ticket release. Reclaim below,
                                    # after the still controller can finish this shutter.
                                    clear_native_heif_shot()
                                continue
                        if REJECT.exists() or now - started > CAPTURE_TIMEOUT * 1_000_000_000:
                            reason = REJECT.read_text().strip() if REJECT.exists() else "收尾超时"
                            clear_native_heif_shot()
                            log(f"仅 RAW: 保存失败 ({reason})")
                        time.sleep(0.08)
                        continue
                    closed = {path for path, saved in recent.items() if started <= saved}
                    shots = [path for path in closed if path.suffix == ".JPG"]
                    complete = (len(shots) == 1 and
                                (storage == 1 or shots[0].with_suffix(".DNG") in closed))
                    direct = direct_shutter_active()
                    ready = READY.exists()
                    captured_dimensions = disk_capture_dimensions() if ready and packed == 2 else dimensions
                    direct_result = direct_photo(captured_dimensions) if direct and ready else None
                    raw_result = None
                    raw_deadline = None
                    if direct_result and storage == 2:
                        raw_result = direct_raw_result(direct_result[1], captured_dimensions)
                        if raw_result is None:
                            remaining = CAPTURE_TIMEOUT - (now - started) / 1_000_000_000
                            if (live_wall is None and remaining > 0 and not REJECT.exists() and
                                    memory_available() >= LARGE_RECOVERY_MEMORY):
                                raw_deadline = time.monotonic() + remaining
                            else:
                                direct_result = None
                    if ready and (direct_result or (not direct and complete)):
                        hdr_mode = hdr_output_mode()
                        publishing = False
                        published_single_heic = False
                        try:
                            live_timing = wait_for_live_spool(live_wall, log) if live_wall is not None else None
                            if live_wall is not None and live_timing is None:
                                log("HEIC Live Photo: 动态缓冲未完成，保存 HEIC 静帧")
                            with pause_for_heic() if live_wall is not None else nullcontext():
                                output = direct_result[0] if direct_result else shots[0]
                                directory, frame = stage_native_frame(output, captured_dimensions, packed)
                                with directory:
                                    if raw_deadline is not None and memory_available() < LARGE_RECOVERY_MEMORY:
                                        raw_result = wait_for_direct_raw(direct_result[1], captured_dimensions, raw_deadline)
                                        raw_deadline = None
                                    wait_for_native_encoder(
                                        captured_dimensions, storage, log,
                                        minimum=single_photo_encoder_memory(captured_dimensions, bool(hdr_mode)),
                                        complete_direct_capture=bool(direct_result and storage == 1),
                                    )
                                    if direct_result:
                                        publishing = True
                                        thumbnail = (live_wall is None and
                                                     output.is_relative_to("/mnt/media_rw/emulated/DCIM"))
                                        destination = publish_direct_heic(frame, output, captured_dimensions,
                                                                          direct_result[1], live_timing,
                                                                          raw_result=raw_result,
                                                                          raw_deadline=raw_deadline,
                                                                          hdr_mode=hdr_mode, single_thumbnail=thumbnail, log=log)
                                        if thumbnail:
                                            try:
                                                reported = report_photo_publication(output, destination, direct_result[1])
                                            except (OSError, ValueError) as exc:
                                                log(f"HEIC 入库回执失败，文件已保留: {exc}")
                                            else:
                                                published_single_heic = bool(reported)
                                    elif hdr_mode:
                                        raise RuntimeError("HDR HEIC 需要同帧 RAW 直出")
                                    elif live_timing is None:
                                        destination = encode_native_still(frame, shots[0], captured_dimensions)
                                    else:
                                        destination = publish_live_heic(frame, shots[0].with_suffix(".HEIC"),
                                                                        captured_dimensions, shots[0], live_timing,
                                                                        source_jpeg=True)
                                label = "HEIC Live Photo" if live_timing else "HEIC native"
                                log(f"{label} {destination.name} (暂存={packed})")
                        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError):
                            if direct_result and storage == 2 and hdr_mode != 1 and not publishing:
                                output, record = direct_result
                                try:
                                    if raw_result is None:
                                        raw_result = direct_raw_result(record, captured_dimensions)
                                    if raw_result is not None:
                                        dng = output.with_suffix(".DNG")
                                        publish_direct_dng(dng, captured_dimensions, record,
                                                           capture_exif_fields(record), raw_result)
                                        log(f"HEIC 未完成，已保留 {dng.name}")
                                except (OSError, RuntimeError, ValueError) as exc:
                                    log(f"HEIC 失败后保存 DNG: {exc}")
                            raise
                        finally:
                            finish_native_heif_shot(mode, captured_dimensions, log,
                                                    published_single_heic=published_single_heic)
                            recent.clear()
                    elif (REJECT.exists() and (direct or complete)) or len(shots) > 1 or now - started > CAPTURE_TIMEOUT * 1_000_000_000:
                        captured, requested = READY.exists(), REQUEST.exists()
                        reason = REJECT.read_text().strip() if REJECT.exists() else ""
                        if complete and not direct:
                            released = finish_native_heif_shot(mode, dimensions, log, pause_live=live_wall is not None)
                        else:
                            released = clear_native_heif_shot()
                        if released:
                            recent.clear()
                            if direct:
                                log(f"HEIC 直出: 保存失败 (提交={int(requested)}, 未压缩帧={int(captured)}, 原因={reason or '收尾超时'})")
                            else:
                                log(f"HEIC native: 保留原厂照片 (提交={int(requested)}, 未压缩帧={int(captured)}, JPEG={len(shots)}, 原因={reason or '收尾超时'})")
                elif ENABLED.exists():
                    if not STAMP.exists():
                        HEIC_READY.unlink(missing_ok=True)
                        recover_burst_headroom(mode, log)
                    graph = direct_app_geometry() if mode[3] == 2 and packed == 2 else None
                    minimum = LARGE_DIRECT_RAW_MEMORY if graph and graph[0] > 4000 else DISK_CAPTURE_MEMORY
                    if (graph and (graph[0] > 4000 or raw_only and not SLOT.exists())
                            and memory_available() < minimum):
                        # The app returns to idle when the old shutter receipt
                        # is released. Reclaim before issuing the next slot.
                        try:
                            release_native_photo_memory(graph, storage, minimum)
                        except (OSError, RuntimeError, ValueError) as exc:
                            error = str(exc)
                            if error != last_error:
                                log(f"HEIC RAW 缓冲恢复: {error}")
                                last_error = error
                            time.sleep(0.8)
                            continue
                    reserve_native_frame(*mode[:3])
                last_error = None
                time.sleep(0.08)
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
            error = str(exc)
            if error != last_error:
                log(f"HEIC native: {error}")
                last_error = error
            clear_native_heif_shot()
            time.sleep(0.25)
        finally:
            if files is not None:
                files.close()
