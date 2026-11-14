"""AC204 照片模式间隔拍摄工具（RAW 序列核心）。

用法:
  python3 -I -B photo_tool.py fmt <n>          # 设照片存储格式（1=JPEG 2=JPEG+RAW 16=RAW …），读回+config同步检查
  python3 -I -B photo_tool.py cap              # 单拍一张，测耗时，列新文件
  python3 -I -B photo_tool.py seq <n> <ival>   # n 张、间隔 ival 秒（绝对时钟调度），逐帧行 JSON
依赖已验证 ABI：camera_set_picture_storage_format(int*)、camera_start_capture、
camera_get_capture_state。文件直接看 /mnt/media_rw/emulated/DCIM/DJI_001。
"""
import ctypes as C
import hashlib
import json
import os
import sys
import time

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"
DCIM = "/mnt/media_rw/emulated/DCIM/DJI_001"


class P(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


def fail(msg):
    print(json.dumps({"status": "error", "reason": msg})); sys.exit(1)


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if hashlib.sha256(open(LIB, "rb").read()).hexdigest() != LIB_SHA:
        fail("hash mismatch")
    lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
    for n, a in {
        "camera_manager_create": [C.POINTER(P), C.POINTER(C.c_void_p)],
        "camera_manager_destroy": [C.c_void_p],
        "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
        "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_set_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_get_capture_state": [C.c_void_p, C.POINTER(C.c_int)],
        "camera_start_capture": [C.c_void_p],
    }.items():
        f = getattr(lib, n); f.argtypes = a; f.restype = C.c_int
    p = P(); m = C.c_void_p(); d = C.c_void_p()
    if lib.camera_manager_create(C.byref(p), C.byref(m)) != 0:
        fail("create")
    try:
        lib.camera_manager_connect_camera(m, 0, C.byref(d))

        def snap():
            cs = C.c_int(-9)
            lib.camera_get_capture_state(d, C.byref(cs))
            return cs.value

        def dcim_files():
            try:
                out = {}
                for fn in os.listdir(DCIM):
                    st = os.stat(os.path.join(DCIM, fn))
                    out[fn] = (st.st_mtime, st.st_size)
                return out
            except Exception as ex:
                return {"__err__": (str(ex), 0)}

        if cmd == "fmt":
            val = int(sys.argv[2])
            v = C.c_int(val)
            rc = lib.camera_set_picture_storage_format(d, C.byref(v))
            time.sleep(0.5)
            g = C.c_int(-909)
            lib.camera_get_picture_storage_format(d, C.byref(g))
            print(json.dumps({"set_rc": rc, "after": g.value, "took": g.value == val}))

        elif cmd == "cap":
            before = dcim_files()
            cs0 = snap()
            t0 = time.monotonic()
            rc = lib.camera_start_capture(d)
            # 等 capture_state 离开 0 再回 0（超时 15s）
            busy_seen = None
            deadline = t0 + 15
            while time.monotonic() < deadline:
                cs = snap()
                if cs != 0 and busy_seen is None:
                    busy_seen = round(time.monotonic() - t0, 3)
                if cs == 0 and busy_seen is not None:
                    break
                time.sleep(0.05)
            # 等文件出现且尺寸稳定
            stable_t = None
            deadline = time.monotonic() + 10
            last = {}
            while time.monotonic() < deadline:
                cur = dcim_files()
                new = {k: v for k, v in cur.items() if k not in before and k != "__err__"}
                if new == last and new:
                    stable_t = round(time.monotonic() - t0, 3)
                    break
                last = new
                time.sleep(0.1)
            new = {k: v for k, v in last.items() if k != "__err__"}
            print(json.dumps({
                "start_rc": rc, "capture_state_before": cs0,
                "busy_after_s": busy_seen, "file_stable_s": stable_t,
                "new_files": {k: v[1] for k, v in new.items()},
            }, ensure_ascii=False))

        elif cmd == "seq":
            n = int(sys.argv[2]); ival = float(sys.argv[3])
            before = dcim_files()
            t0 = time.monotonic()
            misses = 0
            for i in range(n):
                deadline = t0 + i * ival
                now = time.monotonic()
                if now < deadline:
                    time.sleep(deadline - now)
                else:
                    misses += 1
                cs = snap()
                if cs != 0:  # 上一帧还没完 → 跳过本帧（不补拍）
                    print(json.dumps({"frame": i, "event": "skipped_busy", "capture_state": cs}, ensure_ascii=False))
                    continue
                rc = lib.camera_start_capture(d)
                # 等完成
                dl = time.monotonic() + 15
                busy = False
                while time.monotonic() < dl:
                    cs = snap()
                    if cs != 0:
                        busy = True
                    if cs == 0 and busy:
                        break
                    time.sleep(0.05)
                print(json.dumps({"frame": i, "t": round(time.monotonic() - t0, 2), "rc": rc,
                                  "done": busy}, ensure_ascii=False))
            # 收尾：文件统计
            time.sleep(1.5)
            cur = dcim_files()
            new = {k: v[1] for k, v in cur.items() if k not in before and k != "__err__"}
            print(json.dumps({"summary": {"requested": n, "missed_deadlines": misses,
                                          "files": new}}, ensure_ascii=False))
        else:
            fail("usage: fmt|cap|seq")
    finally:
        lib.camera_manager_destroy(m)


main()
