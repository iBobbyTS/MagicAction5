"""AC204 延时模式程序化开录 v2：camera_start_capture 启动 / camera_stop_shooting 停止。

依据：dji_cst 内部使用 _hyperlapse_start_capture() / "first timelapse capture stop timeout"，
延时档的快门语义走 capture 入口，通用停止走 stop_shooting。
用法: python3 -I -B shoot_control.py test|start|stop
"""
import ctypes as C
import hashlib
import json
import os
import platform
import sys
import time

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"


class P(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


def fail(msg):
    print(json.dumps({"status": "error", "reason": msg}))
    sys.exit(1)


def main():
    action = sys.argv[1] if len(sys.argv) > 1 else "test"
    if hashlib.sha256(open(LIB, "rb").read()).hexdigest() != LIB_SHA:
        fail("lib hash mismatch")
    lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
    for n, a in {
        "camera_manager_create": [C.POINTER(P), C.POINTER(C.c_void_p)],
        "camera_manager_destroy": [C.c_void_p],
        "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
        "camera_get_record_state": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_capture_state": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_start_capture": [C.c_void_p],
        "camera_stop_shooting": [C.c_void_p],
        "camera_stop_recording": [C.c_void_p],
    }.items():
        f = getattr(lib, n)
        f.argtypes = a
        f.restype = C.c_int

    p = P()
    m = C.c_void_p()
    d = C.c_void_p()
    if lib.camera_manager_create(C.byref(p), C.byref(m)) != 0:
        fail("create")
    try:
        lib.camera_manager_connect_camera(m, 0, C.byref(d))

        def states():
            rs, cs, mp = C.c_int(-9), C.c_int(-9), C.c_int(-9)
            lib.camera_get_record_state(d, C.byref(rs))
            lib.camera_get_capture_state(d, C.byref(cs))
            lib.camera_get_mode_profile(d, C.byref(mp))
            return {"record": rs.value, "capture": cs.value, "profile": mp.value}

        out = {"before": states()}
        if action == "start":
            out["start_capture_rc"] = lib.camera_start_capture(d)
        elif action == "stop":
            out["stop_shooting_rc"] = lib.camera_stop_shooting(d)
        else:
            out["start_capture_rc"] = lib.camera_start_capture(d)
            for i, t in enumerate((1.0, 3.0, 5.0)):
                time.sleep(t if i == 0 else t - (1.0 if i == 1 else 3.0) + (1.0 if i == 2 else 0))
                out.setdefault("during", []).append(states())
            time.sleep(3.0)
            out["stop_shooting_rc"] = lib.camera_stop_shooting(d)
        time.sleep(2.0)
        out["after"] = states()
        out["status"] = "ok"
        print(json.dumps(out))
    finally:
        lib.camera_manager_destroy(m)


main()
