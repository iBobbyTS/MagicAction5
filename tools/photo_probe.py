"""AC204 照片模式探针：切档 + 读 picture_storage_format / picture_format / 尺寸。

用法: python3 -I -B photo_probe.py [mode]
  mode 省略 = 只读不切档；给出数字 = 先 camera_set_mode_profile 再读。
"""
import ctypes as C
import hashlib
import json
import os
import sys

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"


class P(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


def main():
    target_mode = int(sys.argv[1]) if len(sys.argv) > 1 else None
    if hashlib.sha256(open(LIB, "rb").read()).hexdigest() != LIB_SHA:
        print(json.dumps({"status": "hash_mismatch"})); return
    lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
    for n, a in {
        "camera_manager_create": [C.POINTER(P), C.POINTER(C.c_void_p)],
        "camera_manager_destroy": [C.c_void_p],
        "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
        "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_set_mode_profile": [C.c_void_p, C.c_int],
        "camera_get_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_picture_format": [C.c_void_p, C.POINTER(C.c_ubyte)],
        "camera_get_record_state": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_capture_state": [C.c_void_p, C.POINTER(C.c_int)],
    }.items():
        f = getattr(lib, n); f.argtypes = a; f.restype = C.c_int
    p = P(); m = C.c_void_p(); d = C.c_void_p()
    lib.camera_manager_create(C.byref(p), C.byref(m))
    try:
        lib.camera_manager_connect_camera(m, 0, C.byref(d))
        out = {}
        mp = C.c_int(-9)
        lib.camera_get_mode_profile(d, C.byref(mp))
        out["mode_profile_before"] = mp.value
        if target_mode is not None and mp.value != target_mode:
            out["set_mode_rc"] = lib.camera_set_mode_profile(d, target_mode)
            import time; time.sleep(1.5)
            mp2 = C.c_int(-9)
            lib.camera_get_mode_profile(d, C.byref(mp2))
            out["mode_profile_after"] = mp2.value
        psf = C.c_int(-909)
        out["picture_storage_format_rc"] = lib.camera_get_picture_storage_format(d, C.byref(psf))
        out["picture_storage_format"] = psf.value
        buf = (C.c_ubyte * 32)()
        out["picture_format_rc"] = lib.camera_get_picture_format(d, buf)
        out["picture_format_hex"] = bytes(buf).hex()
        rs = C.c_int(-9); cs = C.c_int(-9)
        lib.camera_get_record_state(d, C.byref(rs)); lib.camera_get_capture_state(d, C.byref(cs))
        out["record_state"] = rs.value; out["capture_state"] = cs.value
        print(json.dumps(out))
    finally:
        lib.camera_manager_destroy(m)


main()
