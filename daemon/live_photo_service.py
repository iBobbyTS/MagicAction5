"""Publish a completed Live Photo pair without touching the stock still."""
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

if __package__:
    from .camera_control import Camera, picture_geometry
    from .live_photo_pair import pair_live_photo
    from .photo_bracket import THERMAL, media_folders
else:
    from camera_control import Camera, picture_geometry
    from live_photo_pair import pair_live_photo
    from photo_bracket import THERMAL, media_folders

RUNTIME = Path("/run/magiclapse-photo")
ENABLE = RUNTIME / "live.enabled"
LOADED = RUNTIME / "live.pid"
BURST = RUNTIME / "live.burst"
WARM = RUNTIME / "live.warm"
FAILED = RUNTIME / "live.failed"
ACTIVE = RUNTIME / "live.encoder"
READY = RUNTIME / "live.frames"
HEIC_READY = RUNTIME / "live.heic.frames"
HEIC_ENCODING = RUNTIME / "live.heic.encoding"
ROOT = Path("/data/magiclapse")
MUX = ROOT / "magiclapse-live-mux"
START_MEMORY = 850_000
VISIBLE_NS = 3_000_000_000
SPOOL_HEADER = struct.Struct("<8sQQQQQ")
SPOOL_LIMIT = 6 * 1024 * 1024
STOCK_NAME = re.compile(r"DJI_[0-9]{14}_[0-9]+(?:_[A-Z0-9]+)*\.JPG")

def live_photo_ready():
    try:
        pid = int(LOADED.read_text())
        return (pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3"
                and MUX.is_file())
    except (OSError, ValueError):
        return False


def live_photo_burst_selection():
    try:
        value = BURST.read_bytes()
    except OSError:
        return None
    return {b"0": False, b"1": True}.get(value)


def enable_live_photo(enable):
    if enable:
        if not live_photo_ready():
            raise RuntimeError("Live Photo 组件尚未就绪")
        fd = os.open(ENABLE, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        os.close(fd)
    else:
        ENABLE.unlink(missing_ok=True)
        WARM.unlink(missing_ok=True)
        FAILED.unlink(missing_ok=True)


def wait_live_photo_drained():
    deadline = time.monotonic() + 3
    while ACTIVE.exists():
        if time.monotonic() >= deadline:
            raise RuntimeError("Live Photo 编码器尚未释放")
        time.sleep(0.05)


@contextmanager
def pause_for_heic():
    fd = os.open(HEIC_ENCODING, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    os.close(fd)
    try:
        wait_live_photo_drained()
        yield
    finally:
        HEIC_ENCODING.unlink(missing_ok=True)


def prepare_photo_preview(log, minimum, label, *, heic=False):
    # Older full deployments import STOCK_NAME from this module. Load the
    # shared preview release only when needed, after both modules are ready.
    if __package__:
        from .heif_service import DIMENSIONS, memory_available, release_native_photo_memory
        from .photo_bracket import rebuild_photo_preview
    else:
        from heif_service import DIMENSIONS, memory_available, release_native_photo_memory
        from photo_bracket import rebuild_photo_preview
    available = memory_available()
    if available >= minimum or int(THERMAL.read_text()) >= 62_000:
        return
    wait_live_photo_drained()
    camera = Camera()
    try:
        if not camera.connect() or not camera.photo_idle():
            return
        original = camera.picture_format()
        dimensions = DIMENSIONS.get(picture_geometry(original))
        storage = camera.picture_storage_format()
        if not dimensions or storage not in (1, 2):
            return
        if heic:
            release_native_photo_memory(dimensions, storage, minimum)
        else:
            rebuild_photo_preview(camera, original, storage, preserve_aspect=True)
    finally:
        camera.close()
    if log is not None:
        log(f"{label} 准备缓冲 {available} → {memory_available()} KiB")


def selected_still(wall_ns):
    start = wall_ns - 1_000_000_000
    end = wall_ns + 6_000_000_000
    matches = []
    for folder in media_folders():
        if folder.name == "DCIM":
            continue
        with os.scandir(folder) as listing:
            for entry in listing:
                if not STOCK_NAME.fullmatch(entry.name):
                    continue
                try:
                    info = entry.stat(follow_symlinks=False)
                except FileNotFoundError:
                    continue
                if stat.S_ISREG(info.st_mode) and start <= info.st_mtime_ns <= end:
                    matches.append(Path(entry.path))
                    if len(matches) > 1:
                        raise ValueError("有多张照片符合快门时间，已保留原片")
    if not matches:
        raise FileNotFoundError("对应的原厂照片尚未写入")
    return matches[0]


def spool_header(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as source:
        info = os.fstat(source.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                or not SPOOL_HEADER.size < info.st_size <= SPOOL_LIMIT):
            raise ValueError("Live Photo 缓冲文件无效")
        marker, decode, start, end, still, wall = SPOOL_HEADER.unpack(source.read(SPOOL_HEADER.size))
    if marker != b"MLLIVE1\0" or not decode <= start or not 0 <= still < end - start == VISIBLE_NS:
        raise ValueError("Live Photo 时间窗口无效")
    return still, start - decode, wall


@contextmanager
def stage_live_photo(source, spool, timing):
    still, visible_start, wall = timing
    container = source.parent / "Live"
    container.mkdir(exist_ok=True)
    if container.is_symlink() or not container.is_dir():
        raise ValueError("Live Photo 输出目录无效")
    label = source.stem
    result = container / label
    if result.exists() or result.is_symlink():
        raise FileExistsError(result)
    with tempfile.TemporaryDirectory(prefix=".ml-", dir=container) as temporary:
        scratch = Path(temporary)
        movie = scratch / "source.mov"
        completed = subprocess.run([str(MUX), str(spool), str(movie)], check=True,
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   text=True, timeout=15)
        if [int(value) for value in completed.stdout.split()] != [still, visible_start, wall]:
            raise ValueError("Live Photo 封装时间戳不一致")
        pair = scratch / "pair"
        pair.mkdir()
        yield pair, movie
        # A directory rename publishes both files in the same filesystem step.
        if result.exists() or result.is_symlink():
            raise FileExistsError(result)
        pair.rename(result)


def publish_live_photo(spool=READY):
    timing = spool_header(spool)
    still, visible_start, wall = timing
    until = time.monotonic() + 4
    while True:
        try:
            source = selected_still(wall)
            break
        except FileNotFoundError:
            if time.monotonic() >= until:
                raise
            time.sleep(0.15)
    label = source.stem
    with stage_live_photo(source, spool, timing) as (pair, movie):
        pair_live_photo(source, movie, still, pair / (label + ".JPG"), pair / (label + ".MOV"),
                        visible_start_ns=visible_start, visible_duration_ns=VISIBLE_NS)
    return source.parent / "Live" / label


def watch_live_photos(log):
    while True:
        if READY.exists():
            try:
                if ENABLE.is_file():
                    paired = publish_live_photo()
                    log(f"live photo {paired.name}")
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError, struct.error) as error:
                log(f"live photo stopped: {error}")
            finally:
                READY.unlink(missing_ok=True)
        time.sleep(0.2)
