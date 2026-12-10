"""Select and confirm the shared RAW storage and preview policy."""
import os
from pathlib import Path
import stat
import time

from ..settings import settle
from .preview_compactor import OPT_IN, RAW_GATE, open_raw_gate

RAW_PREFERENCE = Path("/data/magiclapse/raw.selected")
JPEG_RAW = 2


def select_computational_raw(camera):
    """Select the same RAW format and preview policy as the native Format card."""
    if not camera.photo_idle() or not OPT_IN.is_file():
        raise RuntimeError("计算摄影需要空闲的普通拍照与 RAW 预览服务")
    previous = camera.picture_storage_format()
    if previous not in (1, JPEG_RAW):
        raise RuntimeError("无法读取原厂照片格式")
    created = False
    try:
        settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, JPEG_RAW)
        try:
            fd = os.open(RAW_PREFERENCE, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        except FileExistsError:
            info = RAW_PREFERENCE.lstat()
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                    or stat.S_IMODE(info.st_mode) != 0o600 or info.st_size):
                raise RuntimeError("RAW 格式状态无效")
        else:
            created = True
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            raw = open_raw_gate(RAW_GATE)
            if raw is not None:
                raw.close()
                return
            time.sleep(0.05)
        raise RuntimeError("RAW 格式未生效")
    except (OSError, RuntimeError):
        if created:
            RAW_PREFERENCE.unlink(missing_ok=True)
        if previous != camera.picture_storage_format() and camera.photo_idle():
            settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, previous)
        raise


def confirm_computational_raw(camera):
    raw = open_raw_gate(RAW_GATE)
    if raw is None:
        raise RuntimeError("计算摄影需要 RAW 格式")
    raw.close()
    if camera.picture_storage_format() != JPEG_RAW:
        raise RuntimeError("计算摄影的 RAW 格式已变化")
