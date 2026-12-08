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

if __package__:
    from .camera_control import Camera, picture_geometry
    from .live_photo_pair import pair_live_photo
    from .live_photo_timeline import read_spool, shutter_gaps
    from .photo_bracket import THERMAL, media_folders, wait_for_photo_memory
    from .preview_compactor import jpeg_header
else:
    from camera_control import Camera, picture_geometry
    from live_photo_pair import pair_live_photo
    from live_photo_timeline import read_spool, shutter_gaps
    from photo_bracket import THERMAL, media_folders, wait_for_photo_memory
    from preview_compactor import jpeg_header

RUNTIME = Path("/run/magiclapse-photo")
ENABLE = RUNTIME / "live.enabled"
LOADED = RUNTIME / "live.pid"
WARM = RUNTIME / "live.warm"
FAILED = RUNTIME / "live.failed"
ACTIVE = RUNTIME / "live.encoder"
READY = RUNTIME / "live.frames"
RENDER = RUNTIME / "live.render"
ROOT = Path("/data/magiclapse")
MUX = ROOT / "magiclapse-live-mux"
REPAIR = ROOT / "live_photo_repair.py"
MOTION = ROOT / "libmagiclapse_live_motion.so"
REPAIR_MEMORY = 850_000
STOCK_NAME = re.compile(r"DJI_[0-9]{14}_[0-9]+(?:_[A-Z0-9]+)*\.JPG")

def live_photo_ready():
    try:
        pid = int(LOADED.read_text())
        return (pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3"
                and all(part.is_file() for part in (MUX, REPAIR, MOTION)))
    except (OSError, ValueError):
        return False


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


def wait_live_photo_drained(*, rendering=True):
    deadline = time.monotonic() + 3
    while ACTIVE.exists() or (rendering and RENDER.exists()):
        if time.monotonic() >= deadline:
            raise RuntimeError("Live Photo 编码器尚未释放")
        time.sleep(0.05)


def prepare_live_photo(log, *, still=None):
    # Older full deployments import STOCK_NAME from this module. Load the
    # shared preview release only when needed, after both modules are ready.
    if __package__:
        from .heif_service import DIMENSIONS, memory_available, release_native_photo_memory
    else:
        from heif_service import DIMENSIONS, memory_available, release_native_photo_memory
    available = memory_available()
    if available >= REPAIR_MEMORY or int(THERMAL.read_text()) >= 62_000:
        return
    if still is None:
        wait_live_photo_drained()
        camera = Camera()
        try:
            if not camera.connect() or not camera.photo_idle():
                return
            dimensions = DIMENSIONS.get(picture_geometry(camera.picture_format()))
            storage = camera.picture_storage_format()
        finally:
            camera.close()
    else:
        fd = os.open(still, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        with os.fdopen(fd, "rb") as photo:
            _, dimensions, _, _ = jpeg_header(photo.read(1024 * 1024))
        storage = 2 if still.with_suffix(".DNG").is_file() else 1
    if dimensions and storage in (1, 2):
        release_native_photo_memory(dimensions, storage)
        if log is not None:
            label = "准备缓冲" if still is None else "取景缓冲"
            log(f"Live Photo {label} {available} → {memory_available()} KiB")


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


def repair_track(spool, scratch, movie, still, log):
    fd = os.open(RENDER, os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    os.close(fd)
    try:
        wait_live_photo_drained(rendering=False)
        if not ENABLE.is_file():
            raise RuntimeError("Live Photo 已关闭")
        prepare_live_photo(log, still=still)
        wait_for_photo_memory(REPAIR_MEMORY, 3)
        if not ENABLE.is_file():
            raise RuntimeError("Live Photo 已关闭")
        return subprocess.run(
            [sys.executable, "-I", "-B", str(REPAIR), str(spool), str(scratch / "frames.hevc"),
             str(movie), str(MOTION)],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True, check=True, timeout=10,
        ).stdout.strip()
    finally:
        RENDER.unlink(missing_ok=True)


def publish_live_photo(spool=READY, log=None):
    still, visible_start, wall, frames = read_spool(spool)
    gaps = shutter_gaps(frames, visible_start + still)
    until = time.monotonic() + 4
    while True:
        try:
            source = selected_still(wall)
            break
        except FileNotFoundError:
            if time.monotonic() >= until:
                raise
            time.sleep(0.15)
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
        if gaps:
            summary = repair_track(spool, scratch, movie, source, log)
            if log is not None:
                log(f"Live Photo 补帧 {summary}")
        else:
            completed = subprocess.run([str(MUX), str(spool), str(movie)], check=True,
                                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                       text=True, timeout=15)
            if [int(value) for value in completed.stdout.split()] != [still, visible_start, wall]:
                raise ValueError("Live Photo 封装时间戳不一致")
        pair = scratch / "pair"
        pair.mkdir()
        pair_live_photo(source, movie, still, pair / (label + ".JPG"), pair / (label + ".MOV"),
                        visible_start_ns=visible_start, visible_duration_ns=3_000_000_000)
        # A directory rename publishes both files in the same filesystem step.
        if result.exists() or result.is_symlink():
            raise FileExistsError(result)
        pair.rename(result)
    return result


def watch_live_photos(log):
    while True:
        if READY.exists():
            try:
                if ENABLE.is_file():
                    paired = publish_live_photo(log=log)
                    log(f"live photo {paired.name}")
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError, struct.error) as error:
                log(f"live photo stopped: {error}")
            finally:
                READY.unlink(missing_ok=True)
        time.sleep(0.2)
