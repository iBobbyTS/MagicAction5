"""AC204 延时格式 setter 实验：camera_get_lapse_param → 改 fmt 字节 → camera_set_lapse_param → 读回。

用法: python3 -I -B lapse_set.py <fmt>
  fmt ∈ {0,1,2,3,4,5}（0=视频 1=仅JPEG 2=+JPEG 3=+RAW 4=JLS+视频 5=JPEG+RAW+视频）
只动 timelapse_param 结构体的 fmt 字节，其余字节原样保留。输出 JSON。
"""
import ctypes as C
import hashlib
import json
import os
import platform
import sys

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"
SRV = "/usr/lib/libdcam_camera_service_server.so"
SRV_SHA = "da7713234f19353054fd9faede2fa9feb211a99564ba4352d796d538cf9c859f"
BUF_SIZE = 64
FMT_OFFSET = 2  # 探针实测：[04 00][fmt]…


class CreateParams(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


def fail(status, reason):
    print(json.dumps({"status": status, "reason": reason}))
    sys.exit(1)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(65536), b""):
            h.update(block)
    return h.hexdigest()


def main():
    target = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    if target not in (0, 1, 2, 3, 4, 5):
        fail("bad_arg", "fmt must be 0..5")
    if sys.platform != "linux" or platform.machine() != "aarch64" or os.geteuid() != 0:
        fail("unavailable", "needs on-camera root aarch64")
    if sha(LIB) != LIB_SHA or sha(SRV) != SRV_SHA:
        fail("unsupported_firmware", "lib hash mismatch")

    lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
    sigs = {
        "camera_manager_create": [C.POINTER(CreateParams), C.POINTER(C.c_void_p)],
        "camera_manager_destroy": [C.c_void_p],
        "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
        "camera_get_lapse_param": [C.c_void_p, C.POINTER(C.c_ubyte)],
        "camera_set_lapse_param": [C.c_void_p, C.POINTER(C.c_ubyte)],
    }
    for name, args in sigs.items():
        fn = getattr(lib, name)
        fn.argtypes = args
        fn.restype = C.c_int

    params = CreateParams()
    manager = C.c_void_p()
    device = C.c_void_p()
    if lib.camera_manager_create(C.byref(params), C.byref(manager)) != 0 or not manager.value:
        fail("error", "create failed")
    try:
        amount = C.c_int(-1)
        if lib.camera_manager_get_camera_amount(manager, C.byref(amount)) != 0 or amount.value != 1:
            fail("error", "amount=%r" % amount.value)
        if lib.camera_manager_connect_camera(manager, 0, C.byref(device)) != 0 or not device.value:
            fail("error", "connect failed")

        buf = (C.c_ubyte * BUF_SIZE)()
        rc_get1 = lib.camera_get_lapse_param(device, buf)
        before = bytes(buf)
        if rc_get1 != 0:
            fail("error", "get before rc=%d" % rc_get1)
        if before[0] != 0x04 or before[1] != 0x00:
            fail("unexpected", "struct header not 04 00: %s" % before[:4].hex())

        patched = bytearray(before)
        patched[FMT_OFFSET] = target
        buf2 = (C.c_ubyte * BUF_SIZE).from_buffer_copy(bytes(patched))
        rc_set = lib.camera_set_lapse_param(device, buf2)

        buf3 = (C.c_ubyte * BUF_SIZE)()
        rc_get2 = lib.camera_get_lapse_param(device, buf3)
        after = bytes(buf3)

        print(json.dumps({
            "status": "ok",
            "target_fmt": target,
            "before_hex": before[:24].hex(),
            "set_rc": rc_set,
            "after_rc": rc_get2,
            "after_hex": after[:24].hex(),
            "fmt_after": after[FMT_OFFSET],
            "took_effect": after[FMT_OFFSET] == target,
        }))
    finally:
        lib.camera_manager_destroy(manager)


main()
