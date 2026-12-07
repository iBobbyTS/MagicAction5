"""One L still followed by a three-exposure M bracket in ordinary Photo mode."""
from fractions import Fraction
import os
from pathlib import Path
import select
import struct
import time

if __package__:
    from .preview_compactor import CLOSE, CREATE, DCF_DIR, ISDIR, MEDIA, MOVED_TO, Watch
else:
    from preview_compactor import CLOSE, CREATE, DCF_DIR, ISDIR, MEDIA, MOVED_TO, Watch

EXPOSURE_STEP = 3
START_MEMORY = 780_000
MEDIUM_MEMORY = 735_000
ACTIVE_MEMORY = 625_000
THERMAL = Path("/sys/class/thermal/thermal_zone60/temp")
STORAGE_EXTENSIONS = {1: {".JPG"}, 2: {".JPG", ".DNG"}, 16: {".DNG"}}


def health(floor):
    with open("/proc/meminfo") as stream:
        available = next(int(row.split()[1]) for row in stream if row.startswith("MemAvailable:"))
    if THERMAL.with_name("type").read_text().strip() != "camera-0":
        raise RuntimeError("无法核对相机温度")
    temperature = int(THERMAL.read_text())
    if available < floor or temperature >= 65_000:
        raise RuntimeError(f"相机内存或温度超限 ({available} KiB, {temperature / 1000:.1f} °C)")


def shutter_fraction(payload):
    denominator, numerator, flags = struct.unpack("<III", payload)
    if not denominator or not numerator or flags:
        raise RuntimeError("当前快门不支持包围曝光")
    return Fraction(numerator, denominator)


def encode_shutter(exposure):
    if not 0 < exposure.denominator < 2**32 or not 0 < exposure.numerator < 2**32:
        raise RuntimeError("计算出的快门超出相机范围")
    return struct.pack("<III", exposure.denominator, exposure.numerator, 0)


def photo_settings(camera, mode):
    if mode == 1:
        original = camera.exposure_bias()
        if not 0x0a <= original <= 0x16:
            raise RuntimeError("当前曝光补偿无足够包围范围")
        return (camera.exposure_bias, camera.set_exposure_bias, original,
                (original - EXPOSURE_STEP, original, original + EXPOSURE_STEP))
    if mode == 4:
        original = camera.shutter_value()
        baseline = shutter_fraction(original)
        if baseline / 2 < Fraction(1, 8000) or baseline * 2 > 30:
            raise RuntimeError("当前手动快门无足够包围范围")
        return (camera.shutter_value, camera.set_shutter_value, original,
                (encode_shutter(baseline / 2), original, encode_shutter(baseline * 2)))
    raise RuntimeError("包围曝光需要相机的自动或手动曝光模式")


def settle(camera, getter, setter, value):
    if not camera.photo_idle():
        raise RuntimeError("照片模式已退出或相机正在拍摄")
    if getter() == value:
        return
    code = setter(value)
    if code:
        raise RuntimeError(f"相机拒绝设置 ({code})")
    deadline = time.monotonic() + 4
    consecutive = 0
    while time.monotonic() < deadline:
        if camera.photo_idle() and getter() == value:
            consecutive += 1
            if consecutive == 2:
                return
        else:
            consecutive = 0
        time.sleep(0.08)
    raise RuntimeError("相机未确认照片设置")


def media_folders():
    # Watch both factory media stores so a storage change cannot be mistaken for a lost shot.
    for volume in [MEDIA, *(p for p in MEDIA.parent.iterdir() if p.name != MEDIA.name)]:
        root = volume / "DCIM"
        if not root.is_dir() or root.is_symlink() or volume.is_symlink():
            continue
        yield root
        yield from (folder for folder in root.iterdir()
                    if DCF_DIR.fullmatch(folder.name) and folder.is_dir() and not folder.is_symlink())


class ShotFiles:
    def __init__(self):
        self.watch = Watch()
        self.known = {}
        try:
            for folder in media_folders():
                self.add(folder)
            if not self.known:
                raise RuntimeError("找不到相机照片存储")
        except BaseException:
            self.watch.close()
            raise

    def add(self, folder):
        self.known[folder] = set(os.listdir(folder))
        self.watch.add(folder, CLOSE | CREATE | MOVED_TO)

    def drain(self):
        for folder, name, event in self.watch.read():
            path = folder / name
            if folder.name == "DCIM":
                if event & ISDIR and event & (CREATE | MOVED_TO) and DCF_DIR.fullmatch(name):
                    self.add(path)
            elif event & CLOSE and name not in self.known[folder] and path.suffix.upper() in {".JPG", ".DNG"}:
                self.known[folder].add(name)
                yield path

    def close(self):
        self.watch.close()


def capture(camera, files, required, timeout):
    if not camera.photo_idle():
        raise RuntimeError("照片模式已退出或相机正在拍摄")
    tuple(files.drain())
    rc = camera.start_capture()
    if rc:
        raise RuntimeError(f"相机拒绝快门 ({rc})")
    busy = False
    closed = set()
    health_error = None
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        select.select([files.watch.fd], [], [], 0.06)
        if camera.profile() != 5:
            raise RuntimeError("拍摄过程中退出照片模式")
        state = camera.capture_state()
        if state < 0:
            raise RuntimeError("无法读取拍摄状态")
        busy |= state != 0
        closed.update(files.drain())
        if len({path.with_suffix("") for path in closed}) > 1:
            raise RuntimeError("同时检测到其他快门，包围曝光已停止")
        if health_error is None:
            try:
                health(ACTIVE_MEMORY)
            except RuntimeError as error:
                health_error = error
        if busy and state == 0 and required <= {path.suffix.upper() for path in closed}:
            if any(not path.is_file() or path.stat().st_size == 0 for path in closed):
                raise RuntimeError("照片未完整写入")
            return sorted(closed), health_error
    raise RuntimeError("无法确认照片写入完成")


def run_bracket(camera, progress):
    """Serialize accepted shutters and restore the settings on a normal exit or error."""
    health(START_MEMORY)
    if not camera.photo_idle():
        raise RuntimeError("包围曝光需要空闲的普通照片模式")
    original = camera.picture_format()
    if not original or original[8] not in (3, 4) or original[9] not in (0, 1):
        raise RuntimeError("当前照片比例或尺寸不支持 L/M 包围曝光")
    storage = camera.picture_storage_format()
    if storage not in STORAGE_EXTENSIONS:
        raise RuntimeError("当前照片文件格式不支持包围曝光")
    mode = camera.exposure_mode()
    get_exposure, set_exposure, baseline, bracket = photo_settings(camera, mode)

    files = ShotFiles()
    try:
        for shot, (size, exposure) in enumerate(
            [(4, baseline), *((3, exposure) for exposure in bracket)], 1
        ):
            health(ACTIVE_MEMORY)
            fmt = original[:8] + bytes([size]) + original[9:]
            settle(camera, camera.picture_format, camera.set_picture_format, fmt)
            if size == 3:
                # Rebuilding the M streams releases the L buffers asynchronously.
                deadline = time.monotonic() + 6
                while True:
                    try:
                        health(MEDIUM_MEMORY)
                        break
                    except RuntimeError:
                        if time.monotonic() >= deadline:
                            raise
                        time.sleep(0.15)
            settle(camera, get_exposure, set_exposure, exposure)
            if camera.exposure_mode() != mode or camera.picture_storage_format() != storage:
                raise RuntimeError("曝光模式或存储格式已改变")
            if exposure != baseline and mode == 1:
                time.sleep(0.35)
            timeout = max(15, float(shutter_fraction(exposure)) + 12) if mode == 4 else 15
            paths, pressure = capture(camera, files, STORAGE_EXTENSIONS[storage], timeout)
            progress(shot, paths)
            if pressure:
                raise pressure
    finally:
        files.close()
        deadline = time.monotonic() + 6
        while not camera.photo_idle() and time.monotonic() < deadline and camera.profile() == 5:
            time.sleep(0.1)
        if camera.photo_idle():
            try:
                if camera.exposure_mode() == mode:
                    settle(camera, get_exposure, set_exposure, baseline)
            finally:
                settle(camera, camera.picture_format, camera.set_picture_format, original)
