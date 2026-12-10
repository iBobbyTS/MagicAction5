"""Three M exposures followed by one L still in ordinary Photo mode."""
from fractions import Fraction
import os
import select
import struct
import time

from ..media import ShotFiles
from ..preview import BURST_READY, PHOTO_PREVIEW_PID, rebuild_photo_preview, wait_for_burst_preview
from ..raw.selection import JPEG_RAW
from ..resources import PhotoMemoryError, health, wait_for_photo_memory
from ..settings import settle

if __package__ == "photo.bracket":
    from camera_control import picture_geometry, with_picture_geometry
    from video.frame_rate.integer_fps_profiles import MIDDLE_BURST
else:
    from ...camera_control import picture_geometry, with_picture_geometry
    from ...video.frame_rate.integer_fps_profiles import MIDDLE_BURST

EXPOSURE_STEP = 3
START_MEMORY = 780_000
BURST_MEMORY = 875_000
MEDIUM_MEMORY = 735_000
ACTIVE_MEMORY = 625_000
BURST_DIR = BURST_READY.parent
BURST_ENABLED = BURST_DIR / "computational-burst-profile"
BURST_SHOT = BURST_DIR / "computational-burst-shot"
BURST_RECEIPT = BURST_DIR / "computational-burst.receipt"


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


def select_large_after_middle(camera, large):
    """Permit one viewfinder restart during the handoff after all M files close."""
    recovery = None
    try:
        pid = int(PHOTO_PREVIEW_PID.read_text())
        if pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3":
            path = PHOTO_PREVIEW_PID.with_name(f"drain-recover.{pid}")
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
            recovery = path
            try:
                ticket = struct.pack("<Q", time.monotonic_ns() + 6_000_000_000)
                if os.write(fd, ticket) != len(ticket):
                    raise OSError("Short preview recovery ticket")
            finally:
                os.close(fd)
    except (OSError, ValueError):
        if recovery is not None:
            recovery.unlink(missing_ok=True)
            recovery = None

    try:
        settle(camera, camera.picture_format, camera.set_picture_format, large)
    finally:
        if recovery is not None:
            recovery.unlink(missing_ok=True)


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
            raise RuntimeError("同时检测到其他快门，拍摄序列已停止")
        if health_error is None or isinstance(health_error, PhotoMemoryError):
            try:
                health(ACTIVE_MEMORY)
            except RuntimeError as error:
                health_error = error
        if busy and state == 0 and required <= {path.suffix.upper() for path in closed}:
            if any(not path.is_file() or path.stat().st_size == 0 for path in closed):
                raise RuntimeError("照片未完整写入")
            return sorted(closed), health_error
    raise RuntimeError("无法确认照片写入完成")


def native_middle_burst_ready():
    try:
        pid = int(BURST_READY.read_text())
        return (BURST_ENABLED.is_file() and pid > 1 and
                os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3")
    except (OSError, ValueError):
        return False


def capture_middle_burst(camera, files, progress, original_burst):
    """Let the stock timed burst own all three frames and the storage index."""
    health(BURST_MEMORY)
    # Burst parameters are a synchronous Binder control. The mode and graph
    # controls still use two reads across a preview interval.
    settle(camera, camera.burst_parameters, camera.set_burst_parameters, MIDDLE_BURST, confirmations=1)
    BURST_RECEIPT.unlink(missing_ok=True)
    active = False
    armed = False
    try:
        wait_for_burst_preview()
        health(BURST_MEMORY)
        fd = os.open(BURST_SHOT, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        os.close(fd)
        armed = True
        tuple(files.drain())
        if camera.start_burst():
            raise RuntimeError("相机拒绝启动三张 M 连拍")
        active = True
        shots = {}
        reported = set()
        deadline = time.monotonic() + 14
        while time.monotonic() < deadline:
            select.select([files.watch.fd], [], [], 0.06)
            health(MEDIUM_MEMORY)
            for path in files.drain():
                shots.setdefault(path.with_suffix(""), {})[path.suffix] = path
            if len(shots) > 3:
                raise RuntimeError("检测到额外照片，定时连拍已停止")
            for stem, items in sorted(shots.items()):
                if stem in reported or not {".DNG", ".JPG"} <= items.keys():
                    continue
                if any(not path.is_file() or not path.stat().st_size for path in items.values()):
                    raise RuntimeError("未收到完整的连拍照片")
                reported.add(stem)
                progress(len(reported), sorted(items.values()))
            if len(reported) == 3 and camera.photo_idle():
                receipt = BURST_RECEIPT.read_text()
                if {i for i in range(3) if f"first={i} count=1 result=1" in receipt} != {0, 1, 2}:
                    raise RuntimeError("三张 M 已保留，逐帧曝光没有全部确认")
                return
        raise RuntimeError("无法确认三张 M 连拍均已写入")
    finally:
        if armed:
            BURST_SHOT.unlink(missing_ok=True)
        if active and not camera.photo_idle() and camera.profile() == 5:
            camera.stop_burst()
            deadline = time.monotonic() + 6
            while not camera.photo_idle() and time.monotonic() < deadline and camera.profile() == 5:
                time.sleep(0.1)
        if camera.photo_idle():
            settle(camera, camera.burst_parameters, camera.set_burst_parameters, original_burst, confirmations=1)


def run_bracket(camera, progress):
    """Serialize accepted shutters and restore the settings on a normal exit or error."""
    health(ACTIVE_MEMORY)
    if not camera.photo_idle():
        raise RuntimeError("计算摄影需要空闲的普通照片模式")
    if camera.burst_parameters() != (0, 1):
        raise RuntimeError("当前连拍档位下计算摄影不可用")
    original = camera.picture_format()
    geometry = picture_geometry(original)
    if not geometry or geometry[0] not in (3, 4) or geometry[1] not in (0, 1):
        raise RuntimeError("当前照片比例或尺寸不支持计算摄影")
    _, aspect = geometry
    storage = camera.picture_storage_format()
    if storage != JPEG_RAW:
        raise RuntimeError("计算摄影需要 RAW 格式")
    mode = camera.exposure_mode()
    get_exposure, set_exposure, baseline, bracket = photo_settings(camera, mode)
    native = None
    if mode == 1 and baseline == 16 and native_middle_burst_ready():
        native = (0, 1)

    files = ShotFiles()

    def shoot(shot, exposure, *, last=False):
        health(ACTIVE_MEMORY)
        changed = settle(camera, get_exposure, set_exposure, exposure)
        if camera.exposure_mode() != mode or camera.picture_storage_format() != storage:
            raise RuntimeError("曝光模式或存储格式已改变")
        if changed and mode == 1:
            time.sleep(0.35)
        timeout = max(15, float(shutter_fraction(exposure)) + 12) if mode == 4 else 15
        paths, pressure = capture(camera, files, {".JPG", ".DNG"}, timeout)
        progress(shot, paths)
        # Once the final pair is confirmed on disk, low memory only affects
        # admission of a future shutter. A thermal error still propagates.
        if pressure and not (last and isinstance(pressure, PhotoMemoryError)):
            raise pressure

    try:
        middle = with_picture_geometry(original, 3, aspect)
        settle(camera, camera.picture_format, camera.set_picture_format, middle)
        if native is not None:
            try:
                health(BURST_MEMORY)
            except RuntimeError:
                rebuild_photo_preview(camera, middle, storage)
                try:
                    wait_for_photo_memory(BURST_MEMORY, 2)
                except RuntimeError:
                    # The sequential photo path needs less headroom than the factory burst.
                    native = None
        if native is not None:
            capture_middle_burst(camera, files, progress, native)
        else:
            wait_for_photo_memory(START_MEMORY, 6)
            for shot, exposure in enumerate(bracket, 1):
                shoot(shot, exposure)

        # Finish the M burst and drain its writes before rebuilding the graph for L.
        health(ACTIVE_MEMORY)
        large = with_picture_geometry(original, 4, aspect)
        select_large_after_middle(camera, large)
        wait_for_photo_memory(START_MEMORY, 6)
        shoot(4, baseline, last=True)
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
