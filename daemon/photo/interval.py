"""Photo preparation and physical shutter events for interval shooting."""
import os
import select
import struct
import time

if __package__ == "photo":
    from camera_control import picture_geometry, with_picture_geometry
    from control_socket import send_command
else:
    from ..camera_control import picture_geometry, with_picture_geometry
    from ..control_socket import send_command
from .heic.heif_service import direct_app_geometry, native_heif_busy
from .live_photo.live_photo_service import wait_live_photo_drained

PHOTO_MODE = 5
FMT_JPEG_RAW = 2


def prepare_interval(camera, log, *, photo_only=False, raw_only=False):
    """仅 RAW 维持已选画幅，原厂双格式延用 L 4:3。"""
    prof = camera.profile()
    if prof is None:
        return False, "读模式失败"
    if photo_only and prof != PHOTO_MODE:
        return False, "快门间隔拍摄忽略档位 %d" % prof
    if native_heif_busy() and not (photo_only and raw_only):
        return False, "上一张照片还在写入"
    try:
        wait_live_photo_drained()
    except (OSError, RuntimeError) as exc:
        return False, str(exc)
    if prof != PHOTO_MODE:
        rc = camera.set_profile(PHOTO_MODE)
        if rc != 0:
            return False, "切拍照模式失败 rc=%d" % rc
        time.sleep(1.5)
        if camera.profile() != PHOTO_MODE:
            return False, "模式未生效"
    if raw_only:
        if direct_app_geometry() is None or camera.picture_storage_format() != FMT_JPEG_RAW:
            return False, "仅 RAW 尚未就绪"
        if camera.burst_parameters() != (0, 1):
            return False, "间隔拍摄需要单拍档"
        return True, "ok"
    for attempt in range(3):   # 相机状态机忙时 set 可能被吞，重试
        camera.set_picture_storage_format(FMT_JPEG_RAW)
        time.sleep(0.6)
        storage_format = camera.picture_storage_format()
        if storage_format == FMT_JPEG_RAW:
            break
        log("set format attempt %d readback=%s" % (attempt, storage_format))
    else:
        return False, "照片格式设置失败=%s" % storage_format
    picture_format = camera.picture_format()
    if picture_format is not None and picture_geometry(picture_format) != (4, 0):
        camera.set_picture_format(with_picture_geometry(picture_format, 4, 0))
    return True, "ok"


def key_monitor(state, run_dir, config_dir, log):
    """旁听 gpio-keys 的录制键；空闲开启时由主线程核对实际拍照档位。"""
    ev_fmt = struct.Struct("<qqHHI")
    path = "/dev/input/event0"
    fd = None
    last_press = 0.0
    while True:
        try:
            if fd is None:
                fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
                log("key monitor on %s" % path)
            readable, _, _ = select.select([fd], [], [], 1.0)
            if not readable:
                continue
            now = time.monotonic()
            data = os.read(fd, ev_fmt.size * 16)
            for _, _, ty, code, val in ev_fmt.iter_unpack(data):
                if ty != 1 or val != 1:
                    continue
                with open(config_dir + "/keys.log", "a") as f:
                    f.write("%.3f %s code=%#x\n" % (time.time(), path, code))
                if code != 0x163 or now - last_press <= 1.0:
                    continue
                running = state["running"]
                if not running and not state["enabled"]:
                    continue
                last_press = now
                cmd = "stop" if running else "startdelay"
                try:
                    send_command(run_dir, cmd)
                except OSError as exc:
                    log("KEY_RECORD %s send failed: %s" % (cmd, exc))
                else:
                    log("KEY_RECORD -> %s" % cmd)
        except BlockingIOError:
            continue
        except OSError as e:
            log("key monitor err: %s" % e)
            if fd is not None:
                os.close(fd)
                fd = None
            time.sleep(1)
