"""Confirm a fresh preview and rebuild the stock photo graph when needed."""
import os
from pathlib import Path
import struct
import tempfile
import time

from .resources import THERMAL, health, memory_available, wait_for_photo_memory
from .settings import settle

if __package__ == "photo":
    from camera_control import Camera, picture_geometry, with_picture_geometry
else:
    from ..camera_control import Camera, picture_geometry, with_picture_geometry

REBUILD_START_MEMORY = 625_000
REBUILD_SETTLED_MEMORY = 735_000
BURST_READY = Path("/run/magicaction5-fps/computational-burst.pid")
BURST_PREVIEW = Path("/run/magicaction5-photo/computational-preview")
PHOTO_PREVIEW_PID = BURST_PREVIEW.with_name("live.pid")
PREVIEW_REQUEST = struct.Struct("<Q")
PREVIEW_REPLY = struct.Struct("<QQQ")  # nonce, camera PID, most recent frame on CLOCK_MONOTONIC
PREVIEW_MAX_AGE = 150_000_000


def rebuild_photo_preview(camera, original, storage, *, preserve_aspect=False):
    if (not camera.photo_idle() or camera.picture_format() != original or
            camera.picture_storage_format() != storage):
        raise RuntimeError("照片格式已变更")
    size, aspect = picture_geometry(original)
    if size == 3 and not preserve_aspect:
        alternate = with_picture_geometry(original, 3, 1 - aspect)
    else:
        # HEIC can recycle the stock graph with a different still size at the
        # current aspect. The shutter stays blocked until we restore it.
        alternate = with_picture_geometry(original, 4 if size == 3 else 3, aspect)
    health(REBUILD_START_MEMORY)
    pid = int(PHOTO_PREVIEW_PID.read_text())
    wait_for_photo_preview(pid)
    try:
        settle(camera, camera.picture_format, camera.set_picture_format, alternate)
    finally:
        if (camera.photo_idle() and camera.picture_format() == alternate and
                camera.picture_storage_format() == storage):
            wait_for_photo_memory(REBUILD_SETTLED_MEMORY, 3)
            # A format readback can succeed before the replacement graph has
            # retired any frames. Let that graph produce a fresh preview before
            # requesting another transition, and keep the request tied to its PID.
            wait_for_photo_preview(pid)
            settle(camera, camera.picture_format, camera.set_picture_format, original)
            wait_for_photo_preview(pid)
    if not camera.photo_idle() or camera.picture_format() != original:
        raise RuntimeError("相机没有恢复原拍摄尺寸")
    if camera.picture_storage_format() != storage:
        raise RuntimeError("照片格式已变更")


def wait_for_photo_preview(pid, timeout=1.2):
    if pid <= 1:
        raise RuntimeError("相机取景进程尚未就绪")
    started = time.monotonic_ns()
    fd, temporary = tempfile.mkstemp(dir=BURST_PREVIEW.parent, prefix=".computational-preview.")
    staged = Path(temporary)
    try:
        request = PREVIEW_REQUEST.pack(started)
        if os.write(fd, request) != len(request):
            raise OSError("无法写入取景帧确认请求")
        os.replace(staged, BURST_PREVIEW)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            data = os.pread(fd, PREVIEW_REPLY.size, 0)
            if len(data) == PREVIEW_REPLY.size:
                nonce, producer, sample = PREVIEW_REPLY.unpack(data)
                if nonce == started and producer == pid and sample >= started:
                    if 0 <= time.monotonic_ns() - sample <= PREVIEW_MAX_AGE:
                        return
            time.sleep(0.025)
        raise RuntimeError("照片取景尚未连续出帧")
    finally:
        staged.unlink(missing_ok=True)
        try:
            request_file = os.fstat(fd)
            visible_file = BURST_PREVIEW.lstat()
            if os.path.samestat(request_file, visible_file):
                BURST_PREVIEW.unlink(missing_ok=True)
        except FileNotFoundError:
            pass
        finally:
            os.close(fd)


def wait_for_burst_preview(timeout=1.2):
    try:
        wait_for_photo_preview(int(BURST_READY.read_text()), timeout)
    except RuntimeError as error:
        raise RuntimeError(f"{error}，暂未触发连拍") from error


def prepare_photo_preview(log, minimum, label, *, heic=False):
    # These modules also use the shared preview readiness checks.
    from .heic.heif_service import DIMENSIONS, release_native_photo_memory
    from .live_photo.live_photo_service import wait_live_photo_drained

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
