#!/usr/bin/python3
"""MagicLapse daemon — 40MP RAW 间隔拍摄引擎（Binder 直调，systemd 常驻）。

协议（/run/magiclapse/）:
  cmd          ← GUI 写（原子改名）: "start <秒>" / "stop" / "interval <秒>" / "profile"
  enable.sock  ← 开关 Unix 数据报 b"0" / b"1"；b"ack" 通知 GUI 重读状态
  status.json  → {"running":.., "frames":.., "interval":.., "profile":.., "profile_at":..,
                  "state":"..."}
                 profile=当前 topmode 档位（5=普通拍照）；profile_at=该档位实读时的
                 monotonic 秒。档位只在拍摄期间随连接轮询、或 GUI 参数面板打开时
                 按 "profile" 指令一次性短连接实读。
                 空闲时零 dcam 连接：常连+常轮询会让关机流程被相机服务逆转
                 （2026-11-14 回归：长按电源只见关机动画又回到拍摄页）。
配置持久化: /data/magiclapse/config.json {"interval": 秒}
日志: /data/magiclapse/magiclapse.log
"""
import ctypes as C
import hashlib
import json
import os
import select
import socket
import struct
import threading
import time

LIB = "/usr/lib/libdcam_camera_service_client.so"
LIB_SHA = "98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa"
RUN = "/run/magiclapse"
CFG_DIR = "/data/magiclapse"
DLOG_RUN = "/run/magiclapse-dlog"
DLOG_FORMAT = bytes.fromhex("1006000000")
DLOG_SOURCE = (61, DLOG_FORMAT)
STOCK_VIDEO_COLORS = (0, 60, 61, 63)
PHOTO_MODE = 5
FMT_JPEG_RAW = 2


class P(C.Structure):
    _fields_ = [("user_data", C.c_void_p), ("on_disconnect", C.c_void_p)]


def log(msg):
    try:
        with open(CFG_DIR + "/magiclapse.log", "a") as f:
            f.write(time.strftime("[%H:%M:%S] ") + msg + "\n")
    except OSError:
        pass


class Camera:
    def __init__(self):
        self.lib = None
        self.manager = None
        self.device = None

    def connect(self):
        if self.device:
            return True
        if hashlib.sha256(open(LIB, "rb").read()).hexdigest() != LIB_SHA:
            log("lib hash mismatch"); return False
        lib = C.CDLL(LIB, mode=os.RTLD_NOW | os.RTLD_LOCAL)
        for n, a in {
            "camera_manager_create": [C.POINTER(P), C.POINTER(C.c_void_p)],
            "camera_manager_destroy": [C.c_void_p],
            "camera_manager_get_camera_amount": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_manager_connect_camera": [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)],
            "camera_get_mode_profile": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_set_mode_profile": [C.c_void_p, C.c_int],
            "camera_get_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_set_picture_storage_format": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_picture_format": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_set_picture_format": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_get_capture_state": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_record_state": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_advance_mode": [C.c_void_p, C.POINTER(C.c_int)],
            "camera_get_digital_effect": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_set_digital_effect": [C.c_void_p, C.POINTER(C.c_ubyte)],
            "camera_get_video_format": [C.c_void_p, C.c_void_p],
            "camera_set_video_format": [C.c_void_p, C.c_void_p],
            "camera_start_capture": [C.c_void_p],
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
        v = C.c_int(-9)
        if self.lib.camera_get_mode_profile(self.device, C.byref(v)) != 0:
            self.close()
            return None
        return v.value

    def prepare(self, *, photo_only=False):
        """设置普通拍照的 JPEG&RAW、LARGE 4:3；仅手动命令允许切档。"""
        lib, d = self.lib, self.device
        prof = self.profile()
        if prof is None:
            return False, "读模式失败"
        if prof != PHOTO_MODE:
            if photo_only:
                return False, "快门间隔拍摄忽略档位 %d" % prof
            rc = lib.camera_set_mode_profile(d, PHOTO_MODE)
            if rc != 0:
                return False, "切拍照模式失败 rc=%d" % rc
            time.sleep(1.5)
            if self.profile() != PHOTO_MODE:
                return False, "模式未生效"
        f = C.c_int(FMT_JPEG_RAW)
        for attempt in range(3):   # 相机状态机忙时 set 可能被吞，重试
            lib.camera_set_picture_storage_format(d, C.byref(f))
            time.sleep(0.6)
            g = C.c_int(-9)
            lib.camera_get_picture_storage_format(d, C.byref(g))
            if g.value == FMT_JPEG_RAW:
                break
            log("set format attempt %d readback=%s" % (attempt, g.value))
        else:
            return False, "照片格式设置失败=%s" % g.value
        buf = (C.c_ubyte * 32)()
        if lib.camera_get_picture_format(d, buf) == 0:
            cur = bytearray(buf)
            if cur[8] != 0x04 or cur[9] != 0x00:  # LARGE + 4:3
                cur[8], cur[9] = 0x04, 0x00
                lib.camera_set_picture_format(d, (C.c_ubyte * 32).from_buffer_copy(bytes(cur)))
        return True, "ok"

    def capture_state(self):
        v = C.c_int(-9)
        self.lib.camera_get_capture_state(self.device, C.byref(v))
        return v.value

    def video_dlog_settings(self):
        if self.profile() != 1:
            raise RuntimeError("D-Log requires ordinary Video Pro")
        lib, device = self.lib, self.device
        for getter, expected in ((lib.camera_get_record_state, 3),
                                 (lib.camera_get_capture_state, 0),
                                 (lib.camera_get_advance_mode, 1)):
            value = C.c_int(-1)
            if getter(device, C.byref(value)) != 0 or value.value != expected:
                raise RuntimeError("D-Log requires idle Video Pro")
        color = C.c_ubyte()
        video_format = (C.c_ubyte * 64)()
        if lib.camera_get_digital_effect(device, C.byref(color)) != 0 or lib.camera_get_video_format(device, video_format) != 0:
            raise RuntimeError("无法读取录像色彩和规格")
        return color.value, bytes(video_format[:5])

    def set_video_dlog_settings(self, color, video_format):
        _, current_format = self.video_dlog_settings()
        if current_format != video_format:
            value = (C.c_ubyte * 5).from_buffer_copy(video_format)
            if self.lib.camera_set_video_format(self.device, value) != 0:
                raise RuntimeError("录像规格设置失败")
        deadline = time.monotonic() + 3
        while self.video_dlog_settings()[1] != video_format:
            if time.monotonic() >= deadline:
                raise RuntimeError("录像规格设置未生效")
            time.sleep(.06)
        if self.video_dlog_settings()[0] != color:
            value = C.c_ubyte(color)
            if self.lib.camera_set_digital_effect(self.device, C.byref(value)) != 0:
                raise RuntimeError("录像色彩设置失败")
        deadline = time.monotonic() + 3
        while self.video_dlog_settings() != (color, video_format):
            if time.monotonic() >= deadline:
                raise RuntimeError("录像色彩设置未生效")
            time.sleep(.06)

    def select_dlog_color(self, selection):
        ready = os.path.join(DLOG_RUN, "ready")
        armed = os.path.join(DLOG_RUN, "armed")
        pending = os.path.join(DLOG_RUN, "pending")
        with open(ready) as f:
            pid = int(f.read().strip())
        if pid <= 1 or os.readlink(f"/proc/{pid}/exe") != "/usr/bin/qmmf-server":
            raise RuntimeError("D-Log recorder unavailable")
        before = self.video_dlog_settings()
        try:
            with open(armed) as f:
                previous = json.load(f)
        except FileNotFoundError:
            previous = None
        active = previous is not None and before == DLOG_SOURCE
        if selection == "toggle":  # 已安装旧版 GUI 仍可使用
            selection = str(previous[0]) if active else "on"
        if selection != "on":
            color = int(selection)
            if color not in STOCK_VIDEO_COLORS:
                raise ValueError("unsupported stock video color")
            if not active:
                self.set_video_dlog_settings(color, before[1])
                if previous is not None:
                    os.unlink(armed)
                return
            restore_format = bytes.fromhex(previous[1])
            os.unlink(armed)
            try:
                self.set_video_dlog_settings(color, restore_format)
            except Exception:
                self.set_video_dlog_settings(*before)
                with open(pending, "x") as f:
                    json.dump(previous, f)
                os.replace(pending, armed)
                raise
            return
        if active:
            return
        with open("/proc/meminfo") as memory:
            available = next((int(line.split()[1]) for line in memory if line.startswith("MemAvailable:")), 0)
        if available < 850_000:
            raise RuntimeError("可用内存不足，未启用 D-Log")
        if previous is not None:
            os.unlink(armed)
        try:
            with open(pending, "x") as f:
                json.dump((before[0], before[1].hex()), f)
            if before != DLOG_SOURCE:
                self.set_video_dlog_settings(*DLOG_SOURCE)
            os.replace(pending, armed)
        except Exception:
            if os.path.isfile(pending):
                os.unlink(pending)
            self.set_video_dlog_settings(*before)
            raise

    def shoot_once(self, timeout=15.0):
        t0 = time.monotonic()
        rc = self.lib.camera_start_capture(self.device)
        if rc != 0:
            return False, rc
        busy = False
        while time.monotonic() - t0 < timeout:
            cs = self.capture_state()
            if cs != 0:
                busy = True
            if cs == 0 and busy:
                return True, 0
            time.sleep(0.05)
        return busy, -1


def write_status(running, frames, interval, state, enabled, next_at=0.0, profile=-1,
                 profile_at=0.0):
    tmp = RUN + "/status.tmp"
    deadline = next_at if running else 0.0
    data = json.dumps({"running": int(running), "frames": frames,
                       "interval": interval, "enabled": int(enabled),
                       "next_at": deadline,
                       "next_in": round(deadline - time.monotonic(), 3) if deadline else 0.0,
                       "profile": profile, "profile_at": round(profile_at, 3),
                       "state": state})
    try:
        with open(tmp, "w") as f:
            f.write(data)
        os.rename(tmp, RUN + "/status.json")
    except OSError:
        pass


def read_cmd():
    try:
        with open(RUN + "/cmd") as f:
            raw = f.read().strip()
        os.unlink(RUN + "/cmd")
        return raw
    except OSError:
        return ""


def key_monitor(state):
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
                with open(CFG_DIR + "/keys.log", "a") as f:
                    f.write("%.3f %s code=%#x\n" % (time.time(), path, code))
                if code != 0x163 or now - last_press <= 1.0:
                    continue
                running = state["running"]
                if not running and not state["enabled"]:
                    continue
                last_press = now
                cmd = "stop" if running else "startdelay"
                tmp = RUN + "/cmd.tmp"
                with open(tmp, "w") as f:
                    f.write(cmd)
                os.rename(tmp, RUN + "/cmd")
                log("KEY_RECORD -> %s" % cmd)
        except BlockingIOError:
            continue
        except OSError as e:
            log("key monitor err: %s" % e)
            if fd is not None:
                os.close(fd)
                fd = None
            time.sleep(1)


def main():
    os.makedirs(RUN, exist_ok=True)
    os.makedirs(CFG_DIR, exist_ok=True)
    path = RUN + "/enable.sock"
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as enable_sock:
        try:
            os.unlink(path)  # 清理上次进程退出留下的 socket 路径
        except FileNotFoundError:
            pass
        enable_sock.bind(path)
        os.chmod(path, 0o600)
        enable_sock.setblocking(False)
        run(enable_sock)


def run(enable_sock):
    cfg = {"interval": 5, "enabled": 0}
    try:
        cfg.update(json.load(open(CFG_DIR + "/config.json")))
    except Exception:
        pass
    interval = cfg["interval"]
    enabled = bool(cfg["enabled"])   # 配置开关：原生快门接管间隔拍摄
    cam = Camera()
    running = False
    frames = 0
    next_deadline = 0.0
    last_status = 0.0
    next_at = 0.0
    profile = -1          # 当前 topmode 档位（5=普通拍照）；-1=未知（GUI 侧隐藏选项）
    profile_at = 0.0      # 档位实读时的 monotonic 秒（GUI 采纳判定用）
    last_profile_poll = 0.0

    def save_cfg():
        cfg["interval"], cfg["enabled"] = interval, int(enabled)
        with open(CFG_DIR + "/config.json", "w") as f:
            json.dump(cfg, f)

    log("daemon start, interval=%d enabled=%d" % (interval, enabled))
    write_status(False, 0, interval, "就绪", enabled, 0.0, profile)   # 清残留：重启后立即归零
    state = {"enabled": enabled, "running": False}
    threading.Thread(target=key_monitor, args=(state,), daemon=True).start()
    while True:
        now = time.monotonic()
        cmd = read_cmd()
        enable_peer = None
        if not cmd:
            try:
                payload, peer = enable_sock.recvfrom(16)
                if payload in (b"0", b"1"):
                    cmd = "enable " + payload.decode("ascii")
                    enable_peer = peer
            except BlockingIOError:
                pass
        if cmd.startswith("interval "):
            try:
                v = int(cmd.split()[1])
                if 1 <= v <= 3600:
                    interval = v
                    save_cfg()
            except ValueError:
                pass
        # GUI 状态轮询有延迟；运行中的配置变更由 daemon 最终拒绝。
        elif cmd.startswith("enable") and not running:
            try:
                enabled = int(cmd.split()[1]) != 0
            except (ValueError, IndexError):
                enabled = not enabled
            state["enabled"] = enabled
            save_cfg()
            write_status(running, frames, interval, "已停止" if frames else "就绪",
                         enabled, profile=profile, profile_at=profile_at)
            last_status = time.monotonic()
            log("enable=%d" % enabled)
        elif (cmd == "dlog" or cmd.startswith("dlog ")) and not running:
            try:
                if cam.connect():
                    selection = cmd[5:] if cmd.startswith("dlog ") else "toggle"
                    cam.select_dlog_color(selection)
            except (OSError, ValueError, RuntimeError) as exc:
                log("%s: %s" % (cmd, exc))
            finally:
                cam.close()
        elif cmd == "profile":
            # GUI 参数面板打开 → 按需一次性实读档位：短连接，取完即断。
            # 空闲常态是零 dcam 连接（关机回归修复），不能靠常连轮询档位。
            held = cam.device is not None
            if not held:
                cam.connect()          # 失败时内部已清理
            if cam.device:
                p = cam.profile()      # 读失败内部已 close → None
                profile = -1 if p is None else p
            else:
                profile = -1
            profile_at = time.monotonic()
            if not held:
                cam.close()
            log("profile oneshot=%d held=%d" % (profile, held))
            write_status(running, frames, interval,
                         "拍摄中" if running else ("已停止" if frames else "就绪"),
                         enabled, next_at, profile, profile_at)
        elif cmd in ("startphoto", "startdelay") or cmd == "start" or cmd.startswith("start "):
            shutter = cmd in ("startphoto", "startdelay")
            if shutter and not enabled:
                continue
            if not shutter:
                try:
                    v = int(cmd.split()[1])
                    if 1 <= v <= 3600:
                        interval = v
                except (ValueError, IndexError):
                    pass
            if not running:
                if not cam.connect():
                    cam.close(); write_status(False, frames, interval, "camera连接失败", enabled, 0.0, profile)
                    time.sleep(1); continue
                ok, why = cam.prepare(photo_only=shutter)
                if not ok:
                    cam.close()
                    log("%s ignored: %s" % (cmd, why))
                    if not shutter:
                        write_status(False, frames, interval, why, enabled, 0.0, profile)
                    continue
                # 物理快门由原厂拍第一张，其余入口由间隔拍摄引擎拍第一张。
                native_first_shot = cmd == "startdelay"
                running = True; frames = int(native_first_shot); state["running"] = True
                next_deadline = time.monotonic() + (interval if native_first_shot else 0.5)
                next_at = next_deadline
                log("%s interval=%d" % (cmd, interval))
        elif cmd == "stop":
            if running:
                running = False; state["running"] = False
                log("stop frames=%d" % frames)
            # 空闲即断开：保持零 dcam 连接，关机流程不被相机服务逆转
            cam.close()
        if enable_peer:
            # 只通知 GUI 重读已发布状态；拍摄中拒绝时状态保持原样。
            try:
                enable_sock.sendto(b"ack", enable_peer)
            except OSError:
                pass  # GUI 可能已超时关闭自己的 socket，常规状态轮询仍有效
        # 档位轮询仅在有连接时进行（拍摄期间）；空闲零连接，不在此处 connect
        if cam.device and now - last_profile_poll >= 0.5:
            last_profile_poll = now
            p = cam.profile()
            if p is None:
                profile = -1   # 读失败（连接断）→ 未知，拍摄循环自会重连
            elif p != profile:
                log("profile %s -> %s" % (profile, p))
                profile = p
            profile_at = time.monotonic()
        if running:
            if now >= next_deadline:
                if not cam.connect():
                    cam.close(); running = False; state["running"] = False
                    write_status(False, frames, interval, "camera连接失败", enabled, 0.0, profile)
                    continue
                cs = cam.capture_state()
                if cs != 0:
                    next_deadline = now + 0.5  # 忙：半秒后重试，不补拍
                else:
                    ok, rc = cam.shoot_once()
                    if ok:
                        frames += 1
                        next_deadline += interval
                        if next_deadline < time.monotonic():
                            next_deadline = time.monotonic() + interval
                        next_at = next_deadline
                        write_status(running, frames, interval, "拍摄中", enabled, next_at, profile,
                                     profile_at)
                        last_status = time.monotonic()
                    else:
                        log("shoot fail rc=%s state=%s" % (rc, cam.capture_state()))
                        next_deadline = time.monotonic() + 2.0
        if time.monotonic() - last_status >= (0.25 if running else 0.5):
            write_status(running, frames, interval,
                         "拍摄中" if running else ("已停止" if frames else "就绪"),
                         enabled, next_at, profile, profile_at)
            last_status = time.monotonic()
        select.select([enable_sock], [], [], 0.1 if running else 0.25)


if __name__ == "__main__":
    main()
