"""Synchronize ordinary Photo settings with the camera readback."""
import time


def settle(camera, getter, setter, value, *, confirmations=2):
    if not camera.photo_idle():
        raise RuntimeError("照片模式已退出或相机正在拍摄")
    if getter() == value:
        return False
    code = setter(value)
    if code:
        raise RuntimeError(f"相机拒绝 {getattr(setter, '__name__', '照片设置')} ({code})")
    deadline = time.monotonic() + 4
    consecutive = 0
    while time.monotonic() < deadline:
        if camera.photo_idle() and getter() == value:
            consecutive += 1
            if consecutive == confirmations:
                return True
        else:
            consecutive = 0
        time.sleep(0.08)
    raise RuntimeError("相机未确认照片设置")
