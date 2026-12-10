"""Connection and stock camera operations on the verified AC204 Binder ABI."""
import ctypes as C
import hashlib
import os
import struct
import sys
import time

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"


def picture_geometry(value):
    if value is None or len(value) < 12:
        return None
    # The client ABI stores aspect, a reserved word, and size as uint32_t.
    aspect, _, size = struct.unpack_from("<III", value)
    return size, aspect


def with_picture_geometry(value, size, aspect):
    updated = bytearray(value)
    struct.pack_into("<I", updated, 0, aspect)
    struct.pack_into("<I", updated, 8, size)
    return bytes(updated)


class P(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


class Burst(C.Structure):
    _fields_ = [("milliseconds", C.c_uint32), ("count", C.c_uint8)]


class Camera:
    def __init__(self, log=print):
        self.log = log
        self.lib = None
        self.manager = None
        self.device = None

    def connect(self):
        if self.device:
            return True
        if hashlib.sha256(open(LIB, "rb").read()).hexdigest() != LIB_SHA:
            self.log("lib hash mismatch"); return False
        lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
        for n, a in {
            "camera_manager_create": [C.POINTER(P), C.POINTER(C.c_void_p)],
            "camera_manager_destroy": [C.c_void_p],
            "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
            "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_set_mode_profile": [C.c_void_p, C.c_int],
            "camera_get_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_set_picture_storage_format": [C.c_void_p, C.c_int],
            "camera_get_picture_format": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_set_picture_format": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_get_capture_state": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_record_state": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_advance_mode": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_expo_mode": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_ev_bias": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_set_ev_bias": [C.c_void_p, C.c_int],
            "camera_get_shutter_value": [C.c_void_p, C.c_void_p],
            "camera_set_shutter_value": [C.c_void_p, C.c_void_p],
            "camera_get_digital_effect": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_set_digital_effect": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_get_video_format": [C.c_void_p, C.c_void_p],
            "camera_set_video_format": [C.c_void_p, C.c_void_p],
            "camera_start_capture": [C.c_void_p],
            "camera_get_burst_param": [C.c_void_p, C.POINTER(Burst)],
            "camera_set_burst_param": [C.c_void_p, C.POINTER(Burst)],
            "camera_start_shooting": [C.c_void_p],
            "camera_stop_shooting": [C.c_void_p],
        }.items():
            f = getattr(lib, n); f.argtypes = a; f.restype = C.c_int
        p = P(); m = C.c_void_p(); d = C.c_void_p()
        if lib.camera_manager_create(C.byref(p), C.byref(m)) != 0 or not m.value:
            return False
        amt = C.c_int(-1)
        if lib.camera_manager_get_camera_amount(m, C.byref(amt)) != 0 or amt.value != 1:
            lib.camera_manager_destroy(m); return False
        if lib.camera_manager_connect_camera(m, 0, C.byref(d)) != 0 or not d.value:
            lib.camera_manager_destroy(m); return False
        self.lib, self.manager, self.device = lib, m, d
        return True

    def close(self):
        if self.manager:
            try: self.lib.camera_manager_destroy(self.manager)
            except Exception: pass
        self.manager = self.device = None

    def profile(self):
        """读当前 topmode 档位（5=普通拍照）。rc!=0 → 连接已失效，断开待重连。"""
        if not self.device:
            return None
        v = C.c_int(-9)
        if self.lib.camera_get_mode_profile(self.device, C.byref(v)) != 0:
            self.close()
            return None
        return v.value

    def set_profile(self, profile):
        return self.lib.camera_set_mode_profile(self.device, profile)

    def picture_storage_format(self):
        value = C.c_int(-9)
        self.lib.camera_get_picture_storage_format(self.device, C.byref(value))
        return value.value

    def burst_parameters(self):
        value = Burst()
        if self.lib.camera_get_burst_param(self.device, C.byref(value)):
            raise RuntimeError("无法读取原厂定时连拍参数")
        return value.milliseconds, value.count

    def set_burst_parameters(self, parameters):
        value = Burst(*parameters)
        return self.lib.camera_set_burst_param(self.device, C.byref(value))

    def start_burst(self):
        return self.lib.camera_start_shooting(self.device)

    def stop_burst(self):
        return self.lib.camera_stop_shooting(self.device)

    def set_picture_storage_format(self, storage_format):
        return self.lib.camera_set_picture_storage_format(self.device, storage_format)

    def picture_format(self):
        value = (C.c_ubyte * 32)()
        if self.lib.camera_get_picture_format(self.device, value) == 0:
            return bytes(value)
        return None

    def set_picture_format(self, picture_format):
        value = (C.c_ubyte * 32).from_buffer_copy(picture_format)
        return self.lib.camera_set_picture_format(self.device, value)

    def capture_state(self):
        if not self.device:
            return -9
        v = C.c_int(-9)
        if self.lib.camera_get_capture_state(self.device, C.byref(v)) != 0:
            return -9
        return v.value

    def photo_idle(self):
        if self.profile() != 5:
            return False
        record = C.c_int(-1)
        return (self.lib.camera_get_record_state(self.device, C.byref(record)) == 0
                and record.value == 3 and self.capture_state() == 0)

    def exposure_mode(self):
        value = C.c_int()
        if self.lib.camera_get_expo_mode(self.device, C.byref(value)) != 0:
            raise RuntimeError("无法读取拍照曝光模式")
        return value.value

    def exposure_bias(self):
        value = C.c_int()
        if self.lib.camera_get_ev_bias(self.device, C.byref(value)) != 0:
            raise RuntimeError("无法读取曝光补偿")
        return value.value

    def set_exposure_bias(self, value):
        return self.lib.camera_set_ev_bias(self.device, value)

    def shutter_value(self):
        value = (C.c_ubyte * 64)()
        if self.lib.camera_get_shutter_value(self.device, value) != 0:
            raise RuntimeError("无法读取手动快门")
        return bytes(value[:12])

    def set_shutter_value(self, value):
        return self.lib.camera_set_shutter_value(
            self.device, (C.c_ubyte * 12).from_buffer_copy(value)
        )

    def start_capture(self):
        return self.lib.camera_start_capture(self.device)

    def idle(self):
        if not self.connect():
            return False
        try:
            for getter, expected in ((self.lib.camera_get_record_state, 3),
                                     (self.lib.camera_get_capture_state, 0)):
                value = C.c_int(-1)
                if getter(self.device, C.byref(value)) != 0 or value.value != expected:
                    return False
            return True
        finally:
            self.close()

    def video_settings(self):
        """Read color and format while idle in ordinary Video Pro."""
        if self.profile() != 1:
            raise RuntimeError("Video settings require ordinary Video Pro")
        lib, device = self.lib, self.device
        for getter, expected in ((lib.camera_get_record_state, 3),
                                 (lib.camera_get_capture_state, 0),
                                 (lib.camera_get_advance_mode, 1)):
            value = C.c_int(-1)
            if getter(device, C.byref(value)) != 0 or value.value != expected:
                raise RuntimeError("Video settings require idle Video Pro")
        color = C.c_ubyte()
        video_format = (C.c_ubyte * 64)()
        if lib.camera_get_digital_effect(device, C.byref(color)) != 0 or lib.camera_get_video_format(device, video_format) != 0:
            raise RuntimeError("无法读取录像色彩和规格")
        return color.value, bytes(video_format[:5])

    def video_format(self, profile=1):
        if self.profile() != profile:
            raise RuntimeError("拍摄模式已切换")
        for getter, expected in ((self.lib.camera_get_record_state, 3),
                                 (self.lib.camera_get_capture_state, 0)):
            value = C.c_int(-1)
            if getter(self.device, C.byref(value)) != 0 or value.value != expected:
                raise RuntimeError("录像空闲后才能切换帧率模式")
        current = (C.c_ubyte * 64)()
        if self.lib.camera_get_video_format(self.device, current) != 0:
            raise RuntimeError("无法读取录像规格")
        return bytes(current[:5])

    def set_video_format(self, value):
        return self.lib.camera_set_video_format(self.device, (C.c_ubyte * 5).from_buffer_copy(value))

    def set_video_settings(self, color, video_format):
        _, current_format = self.video_settings()
        if current_format != video_format:
            if self.set_video_format(video_format) != 0:
                raise RuntimeError("录像规格设置失败")
        deadline = time.monotonic() + 3
        while self.video_settings()[1] != video_format:
            if time.monotonic() >= deadline:
                raise RuntimeError("录像规格设置未生效")
            time.sleep(.06)
        if self.video_settings()[0] != color:
            value = C.c_ubyte(color)
            if self.lib.camera_set_digital_effect(self.device, C.byref(value)) != 0:
                raise RuntimeError("录像色彩设置失败")
        deadline = time.monotonic() + 3
        while self.video_settings() != (color, video_format):
            if time.monotonic() >= deadline:
                raise RuntimeError("录像色彩设置未生效")
            time.sleep(.06)

    def shoot_once(self, timeout=15.0):
        t0 = time.monotonic()
        rc = self.start_capture()
        if rc != 0:
            return False, rc
        busy = False
        while time.monotonic() - t0 < timeout:
            cs = self.capture_state()
            if cs < 0:
                return False, cs
            if cs != 0:
                busy = True
            if cs == 0 and busy:
                return True, 0
            time.sleep(0.05)
        return False, -1


if __name__ == "__main__":
    if sys.argv[1:] != ["--check-idle"]:
        sys.exit("Expected --check-idle")
    sys.exit(0 if Camera().idle() else "Camera is busy or its state is unavailable")
