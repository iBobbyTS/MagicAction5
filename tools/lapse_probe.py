"""AC204 延时参数只读探针（继承 action-control 已验证的 ABI 闸与连接模式）。

只调用 getter（camera_get_lapse_param / camera_get_mode_profile），无任何 setter、
无拍摄、无模式切换。输出 JSON 到 stdout。
ABI 依据：docs/NATIVE_CAMERA_REUSE.md（客户端/服务端库哈希一致的固件）。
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


class CreateParams(C.Structure):
    # 与 action-control 验证的 16 字节创建参数一致；两个回调指针都置空。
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
        "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
        # 结构体 getter：64 字节缓冲（action-control 的栈溢出教训）
        "camera_get_lapse_param": [C.c_void_p, C.POINTER(C.c_ubyte)],
    }
    for name, args in sigs.items():
        fn = getattr(lib, name)
        fn.argtypes = args
        fn.restype = C.c_int

    params = CreateParams()
    manager = C.c_void_p()
    device = C.c_void_p()
    rc = lib.camera_manager_create(C.byref(params), C.byref(manager))
    if rc != 0 or not manager.value:
        fail("error", "create rc=%d" % rc)
    try:
        amount = C.c_int(-1)
        if lib.camera_manager_get_camera_amount(manager, C.byref(amount)) != 0 or amount.value != 1:
            fail("error", "amount=%r" % amount.value)
        if lib.camera_manager_connect_camera(manager, 0, C.byref(device)) != 0 or not device.value:
            fail("error", "connect failed")

        out = {"status": "ok"}
        profile = C.c_int(-1)
        out["mode_profile_rc"] = lib.camera_get_mode_profile(device, C.byref(profile))
        out["mode_profile"] = profile.value

        buf = (C.c_ubyte * 64)()
        out["lapse_param_rc"] = lib.camera_get_lapse_param(device, buf)
        raw = bytes(buf)
        out["lapse_param_hex"] = raw.hex()
        # 计算结构体有效长度（到最后一个非零字节；全零则记 0）
        last = max((i for i, b in enumerate(raw) if b), default=-1)
        out["lapse_param_len_nonzero"] = last + 1
        print(json.dumps(out))
    finally:
        lib.camera_manager_destroy(manager)


main()
