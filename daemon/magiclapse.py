#!/usr/bin/python3
"""Serialize camera commands and schedule interval captures.

/run/magiclapse/enable.sock carries one ASCII command per datagram. The socket
name, the b"0"/b"1" enable requests and the legacy cmd file are retained for
older GUIs and diagnostics. A bound enable sender receives b"ack" after status
has been published or the request declined. While idle, the worker keeps no
Binder connection, so it does not interfere with power-off.
"""
import json
import os
import select
import struct
import sys
import threading
import time

RUN = "/run/magiclapse"
CFG_DIR = "/data/magiclapse"
PHOTO_MODE = 5
FMT_JPEG_RAW = 2

if __package__:
    from .camera_control import Camera, picture_geometry, with_picture_geometry
    from .control_socket import open_command_socket, receive_command, send_command
    from .heif_service import (DISK_CAPTURE_MEMORY, arm_native_heif, direct_app_geometry, disable_native_heif,
                               exit_direct_heif_preview, memory_available, native_capture_mode,
                               hdr_output_mode, native_heif_busy, native_heif_ready, set_hdr_output_mode,
                               refresh_native_heif_preview, watch_native_heif, write_native_capture_mode)
    from .integer_fps_profiles import RUNTIME as FPS_RUNTIME, integer_mode_selected, select_video_rate_mode
    from .live_photo_service import (ENABLE as LIVE_ENABLE, FAILED as LIVE_FAILED, HEIC_ENCODING,
                                     START_MEMORY as LIVE_START_MEMORY, WARM as LIVE_WARM, enable_live_photo,
                                     live_photo_burst_selection, live_photo_ready, prepare_photo_preview,
                                     wait_live_photo_drained, watch_live_photos)
    from .photo_bracket import RAW_PREFERENCE, confirm_computational_raw, run_bracket, select_computational_raw, settle
    from .video_color import select_dlog_color
else:
    # The service uses -I. Resolve sibling modules from its installed directory.
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
    from camera_control import Camera, picture_geometry, with_picture_geometry
    from control_socket import open_command_socket, receive_command, send_command
    from heif_service import (DISK_CAPTURE_MEMORY, arm_native_heif, direct_app_geometry, disable_native_heif,
                              exit_direct_heif_preview, memory_available, native_capture_mode,
                              hdr_output_mode, native_heif_busy, native_heif_ready, set_hdr_output_mode,
                              refresh_native_heif_preview, watch_native_heif, write_native_capture_mode)
    from integer_fps_profiles import RUNTIME as FPS_RUNTIME, integer_mode_selected, select_video_rate_mode
    from live_photo_service import (ENABLE as LIVE_ENABLE, FAILED as LIVE_FAILED, HEIC_ENCODING,
                                    START_MEMORY as LIVE_START_MEMORY, WARM as LIVE_WARM, enable_live_photo,
                                    live_photo_burst_selection, live_photo_ready, prepare_photo_preview,
                                    wait_live_photo_drained, watch_live_photos)
    from photo_bracket import RAW_PREFERENCE, confirm_computational_raw, run_bracket, select_computational_raw, settle
    from video_color import select_dlog_color


def log(msg):
    try:
        with open(CFG_DIR + "/magiclapse.log", "a") as f:
            f.write(time.strftime("[%H:%M:%S] ") + msg + "\n")
    except OSError:
        pass


def prepare_interval(camera, *, photo_only=False):
    """设置普通拍照的 JPEG&RAW、LARGE 4:3；仅手动命令允许切档。"""
    prof = camera.profile()
    if prof is None:
        return False, "读模式失败"
    if photo_only and prof != PHOTO_MODE:
        return False, "快门间隔拍摄忽略档位 %d" % prof
    if native_heif_busy():
        return False, "HEIC 上一张照片还在写入"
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


def write_status(running, frames, interval, state, enabled, next_at=0.0, profile=-1,
                 profile_at=0.0, *, bracket=None):
    tmp = RUN + "/status.tmp"
    deadline = next_at if running else 0.0
    snapshot = {"control": 1, "running": int(running), "frames": frames,
                "interval": interval, "enabled": int(enabled),
                "next_at": deadline,
                "next_in": round(deadline - time.monotonic(), 3) if deadline else 0.0,
                "profile": profile, "profile_at": round(profile_at, 3),
                "state": state}
    if bracket is not None:
        snapshot.update(bracket)
    data = json.dumps(snapshot)
    try:
        with open(tmp, "w") as f:
            f.write(data)
        os.rename(tmp, RUN + "/status.json")
    except OSError:
        pass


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
                try:
                    send_command(RUN, cmd)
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


def main():
    os.makedirs(RUN, exist_ok=True)
    os.makedirs(CFG_DIR, exist_ok=True)
    with open_command_socket(RUN) as control_sock:
        # The old service and its encoder subprocess have exited before restart.
        HEIC_ENCODING.unlink(missing_ok=True)
        run(control_sock)


def run(control_sock):
    cfg = {"interval": 5, "enabled": 0, "computational_photo": 0, "live_photo": 0}
    try:
        cfg.update(json.load(open(CFG_DIR + "/config.json")))
    except Exception:
        pass
    interval = cfg["interval"]
    enabled = bool(cfg["enabled"])   # 配置开关：原生快门接管间隔拍摄
    bracket = {"bracket_enabled": int(bool(cfg["computational_photo"]) and not enabled),
               "bracket_running": 0, "bracket_frames": 0, "bracket_result": 0}
    live_photo = bool(cfg["live_photo"]) and not enabled and not bracket["bracket_enabled"]
    live_worker = None
    burst_selection_probed = False
    native_heif = 0
    hdr_selected = False
    hdr_retry_at = 0
    native_worker = None
    photo_format_target = -1
    if not (enabled or bracket["bracket_enabled"] or RAW_PREFERENCE.exists()):
        try:
            _, _, _, native_heif = native_capture_mode()
            if hdr_output_mode() and native_heif == 2:
                native_heif = hdr_output_mode()
                hdr_selected = True
        except FileNotFoundError:
            pass
        except (OSError, ValueError) as exc:
            log(f"HEIC: 无法恢复本次开机的照片格式 ({exc})")
    if not native_heif:
        disable_native_heif()
    bracket_finished = 0
    cam = Camera(log)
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
        cfg["computational_photo"] = bracket["bracket_enabled"]
        cfg.pop("bracket_enabled", None)
        cfg["live_photo"] = int(live_photo)
        cfg.pop("heif", None)
        with open(CFG_DIR + "/config.json.tmp", "w") as f:
            json.dump(cfg, f)
        os.replace(CFG_DIR + "/config.json.tmp", CFG_DIR + "/config.json")

    def publish(*args, **kwargs):
        ready = live_photo_ready()
        single = live_photo_burst_selection() is False
        effective_live = live_photo and ready and single
        write_status(*args, **kwargs, bracket={
            **bracket, "burst_blocked": int(not single),
            "live_ready": int(ready), "live_blocked": int(ready and not single),
            "live_photo": int(effective_live),
            "live_warm": int(effective_live and LIVE_WARM.is_file()),
            "live_failed": int(effective_live and LIVE_FAILED.is_file()),
            "native_heif_ready": int(native_heif_ready()), "native_heif": native_heif,
            "native_heif_busy": int(native_heif_busy()),
            "photo_hdr": int(bool(hdr_output_mode())),
            "photo_format_target": photo_format_target,
            "fps_ready": int((FPS_RUNTIME / "current-usf-candidate.json").is_file()),
            "integer_fps": int(integer_mode_selected()),
        })

    def sync_live():
        nonlocal live_worker, burst_selection_probed
        try:
            ready = live_photo_ready()
            if not ready:
                burst_selection_probed = False
            elif live_photo_burst_selection() is None and not burst_selection_probed:
                burst_selection_probed = True
                # Seed the stock notification state after boot without holding
                # a Binder connection between status updates.
                probe = Camera(log)
                try:
                    if probe.connect():
                        probe.burst_parameters()
                finally:
                    probe.close()
            if live_photo and ready and live_photo_burst_selection() is False:
                if not live_worker:
                    live_worker = threading.Thread(target=watch_live_photos, args=(log,), daemon=True)
                    live_worker.start()
                if not LIVE_ENABLE.is_file() and not native_heif_busy():
                    enable_live_photo(True)
            elif LIVE_ENABLE.exists():
                enable_live_photo(False)
        except (OSError, RuntimeError) as exc:
            log(f"live photo: {exc}")

    def sync_heif():
        nonlocal native_worker
        if native_heif and native_worker is None:
            native_worker = threading.Thread(target=watch_native_heif, args=(log,), daemon=True)
            native_worker.start()

    def select_hdr_capture(target):
        if not native_heif or native_heif_busy() or not cam.connect() or not cam.photo_idle():
            raise RuntimeError("HDR 需要空闲的 HEIC 照片模式")
        old_mode = native_capture_mode()
        old_hdr = hdr_output_mode()
        old_storage = cam.picture_storage_format()
        burst = cam.burst_parameters()
        if target and burst != (0, 1):
            raise RuntimeError("连拍时 HDR 不可用")
        if old_storage not in (1, 2) or old_mode[2] != 2:
            raise RuntimeError("HDR 需要同帧 RAW 磁盘暂存")
        storage = 2 if target else native_heif
        enable_live_photo(False)
        wait_live_photo_drained()
        try:
            prepare_photo_preview(log, DISK_CAPTURE_MEMORY, "HDR HEIC", heic=True)
            arm_native_heif(cam.picture_format(), storage, live=live_photo)
            settle(cam, cam.picture_storage_format, cam.set_picture_storage_format, storage)
            settle(cam, cam.burst_parameters, cam.set_burst_parameters, burst)
            refresh_native_heif_preview(cam)
            if target and direct_app_geometry() is None:
                raise RuntimeError("HDR 未接入照片 RAW 管线")
            set_hdr_output_mode(native_heif if target else 0)
        except (OSError, RuntimeError, ValueError):
            write_native_capture_mode(*old_mode)
            set_hdr_output_mode(old_hdr)
            settle(cam, cam.picture_storage_format, cam.set_picture_storage_format, old_storage)
            settle(cam, cam.burst_parameters, cam.set_burst_parameters, burst)
            refresh_native_heif_preview(cam)
            raise

    def bracket_progress(shot, paths):
        bracket["bracket_frames"] = shot
        log("bracket %d %s" % (shot, ", ".join(path.name for path in paths)))
        publish(running, frames, interval, "计算摄影", enabled, profile=profile, profile_at=profile_at)

    log("daemon start, interval=%d enabled=%d" % (interval, enabled))
    sync_heif()
    publish(False, 0, interval, "就绪", enabled, 0.0, profile)   # 清残留：重启后立即归零
    state = {"enabled": enabled, "running": False}
    threading.Thread(target=key_monitor, args=(state,), daemon=True).start()
    fps_sync_profile = -1
    fps_sync_deadline = fps_sync_retry = 0.0
    while True:
        now = time.monotonic()
        cmd, reply_peer = receive_command(control_sock, RUN)
        if cmd.startswith("interval "):
            try:
                v = int(cmd.split()[1])
                if 1 <= v <= 3600:
                    interval = v
                    save_cfg()
            except ValueError:
                pass
        elif (cmd in ("enable", "enable 1", "bracket-enable 1", "live-enable 0", "live-enable 1")
              and native_heif_busy()):
            log("HEIC: 上一张照片还在写入")
        # GUI 状态轮询有延迟；运行中的配置变更由 daemon 最终拒绝。
        elif cmd.startswith("enable") and not running:
            try:
                chosen = int(cmd.split()[1]) != 0
            except (ValueError, IndexError):
                chosen = not enabled
            if chosen and direct_app_geometry() is not None:
                try:
                    enable_live_photo(False)
                    wait_live_photo_drained()
                    exit_direct_heif_preview(cam)
                except (OSError, RuntimeError, ValueError) as exc:
                    log(f"间隔拍摄: {exc}")
                    sync_live()
                    chosen = enabled
                finally:
                    cam.close()
            enabled = chosen
            if enabled:
                bracket["bracket_enabled"] = 0
                live_photo = False
                disable_native_heif()
                native_heif = 0
                sync_live()
            state["enabled"] = enabled
            save_cfg()
            publish(running, frames, interval, "已停止" if frames else "就绪",
                         enabled, profile=profile, profile_at=profile_at)
            last_status = time.monotonic()
            log("enable=%d" % enabled)
        elif (cmd in ("bracket-enable 0", "bracket-enable 1") and not running
              and live_photo_burst_selection() is False):
            bracket["bracket_result"] = bracket["bracket_frames"] = 0
            chosen = cmd.endswith("1")
            try:
                if chosen:
                    if not cam.connect():
                        raise RuntimeError("连接相机失败")
                    if cam.burst_parameters() != (0, 1):
                        raise RuntimeError("当前连拍档位下计算摄影不可用")
                    enable_live_photo(False)
                    wait_live_photo_drained()
                    exit_direct_heif_preview(cam)
                    select_computational_raw(cam)
                    enabled = state["enabled"] = False
                    live_photo = False
                    disable_native_heif()
                    native_heif = 0
                    sync_live()
                bracket["bracket_enabled"] = int(chosen)
                save_cfg()
            except (OSError, RuntimeError) as exc:
                log(f"计算摄影: {exc}")
                sync_live()
            finally:
                cam.close()
            publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
        elif cmd in ("live-enable 0", "live-enable 1") and not running and not bracket["bracket_enabled"]:
            try:
                if live_photo_burst_selection() is not False:
                    raise RuntimeError("当前连拍档位下 Live Photo 不可用")
                chosen = cmd.endswith("1")
                if chosen and not live_photo and live_photo_ready():
                    if native_heif and native_capture_mode()[2] != 2:
                        raise RuntimeError("HEIC Live Photo 的磁盘暂存尚未就绪")
                    try:
                        prepare_photo_preview(log, DISK_CAPTURE_MEMORY if native_heif else LIVE_START_MEMORY,
                                              "Live Photo", heic=bool(native_heif))
                    except (OSError, RuntimeError, ValueError) as exc:
                        log(f"Live Photo 准备缓冲: {exc}")
                enable_live_photo(chosen)
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"live photo: {exc}")
            else:
                live_photo = chosen
                if live_photo:
                    enabled = state["enabled"] = False
                    bracket["bracket_enabled"] = 0
                sync_live()
                save_cfg()
            publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
        elif cmd in ("photo-hdr 0", "photo-hdr 1"):
            try:
                requested = cmd.endswith("1")
                if running or bracket["bracket_running"] or enabled:
                    raise RuntimeError("相机拍摄中")
                if requested != bool(hdr_output_mode()):
                    select_hdr_capture(requested)
                hdr_selected = requested
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"HDR HEIC: {exc}")
            finally:
                cam.close()
            sync_live()
            publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
        elif (cmd in ("photo-heif 0", "photo-heif 1", "photo-heif 2",
                      "photo-format 0", "photo-format 1", "photo-format 2", "photo-format 3", "photo-format 4")
              and not running and not bracket["bracket_enabled"]):
            selected = int(cmd[-1]) if cmd.startswith("photo-format ") else None
            requested = int(cmd[-1]) if selected is None else (1 if selected == 1 else 2 if selected == 4 else 0)
            if native_heif_busy():
                log("HEIC: 上一张照片还在写入")
            elif requested == 0 and selected is None and direct_app_geometry() is None:
                disable_native_heif()
                native_heif = 0
            else:
                original_storage = None
                original_mode = None
                original_hdr = hdr_output_mode()
                selection_changed = False
                if selected is not None:
                    photo_format_target = selected
                    publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
                try:
                    if enabled or not cam.connect() or not cam.photo_idle():
                        raise RuntimeError("HEIC 需要空闲的普通照片模式")
                    original_storage = cam.picture_storage_format()
                    if original_storage not in (1, 2):
                        raise RuntimeError("无法确认原厂照片格式")
                    try:
                        original_mode = native_capture_mode()
                    except FileNotFoundError:
                        pass
                    storage = 2 if selected in (2, 3) else 1
                    if selected is None:
                        storage = original_storage
                    if requested:
                        storage = requested
                    selected_hdr = requested and hdr_selected and live_photo_burst_selection() is False
                    if selected_hdr:
                        storage = 2
                    # A change between JPEG and JPEG+RAW rebuilds liveview.
                    # Return preview samples before the stock graph stops.
                    if requested or storage != original_storage or direct_app_geometry() is not None:
                        enable_live_photo(False)
                        wait_live_photo_drained()
                    if requested:
                        if not native_heif_ready():
                            raise RuntimeError("HEIC 未压缩取帧模块未就绪")
                        settle(cam, cam.picture_storage_format, cam.set_picture_storage_format, storage)
                        prepare_photo_preview(log, DISK_CAPTURE_MEMORY, "HEIC", heic=True)
                        if memory_available() < DISK_CAPTURE_MEMORY:
                            raise RuntimeError("HEIC 暂存所需内存尚未恢复")
                        selection_changed = True
                        arm_native_heif(cam.picture_format(), storage,
                                        live=live_photo and live_photo_burst_selection() is False)
                    else:
                        selection_changed = True
                        disable_native_heif()
                        if selected == 2:
                            select_computational_raw(cam)
                        else:
                            settle(cam, cam.picture_storage_format, cam.set_picture_storage_format, storage)
                    refresh_native_heif_preview(cam)
                    if selected is not None and selected != 2:
                        RAW_PREFERENCE.unlink(missing_ok=True)
                    native_heif = requested
                    set_hdr_output_mode(requested if selected_hdr else 0)
                    if not requested:
                        hdr_selected = False
                    sync_heif()
                    save_cfg()
                except (OSError, RuntimeError, ValueError) as exc:
                    log(f"HEIC: {exc}")
                    if original_storage and cam.photo_idle():
                        try:
                            if selection_changed:
                                if original_mode is None:
                                    disable_native_heif()
                                else:
                                    write_native_capture_mode(*original_mode)
                                    set_hdr_output_mode(original_hdr)
                            settle(cam, cam.picture_storage_format, cam.set_picture_storage_format, original_storage)
                            if selection_changed:
                                refresh_native_heif_preview(cam)
                        except (OSError, RuntimeError, ValueError) as restore:
                            log(f"HEIC 恢复照片设置: {restore}")
                finally:
                    cam.close()
                    photo_format_target = -1
                    sync_live()
            publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
        elif (cmd.startswith("bracket ") and bracket["bracket_enabled"] and not running
              and live_photo_burst_selection() is False):
            stamp = cmd[8:]
            now_us = time.monotonic_ns() // 1_000
            if stamp.isascii() and stamp.isdecimal():
                shutter_us = int(stamp)
                if bracket_finished < shutter_us <= now_us and now_us - shutter_us < 1_500_000:
                    bracket.update(bracket_running=1, bracket_frames=0, bracket_result=0)
                    publish(running, frames, interval, "计算摄影", enabled, profile=profile, profile_at=profile_at)
                    try:
                        if not cam.connect():
                            raise RuntimeError("连接相机失败")
                        if cam.burst_parameters() != (0, 1):
                            raise RuntimeError("当前连拍档位下计算摄影不可用")
                        try:
                            confirm_computational_raw(cam)
                        except RuntimeError:
                            select_computational_raw(cam)
                        run_bracket(cam, bracket_progress)
                        bracket["bracket_result"] = 1
                    except (OSError, RuntimeError, ValueError) as exc:
                        log(f"bracket stopped: {exc}")
                        bracket["bracket_result"] = -1
                    finally:
                        cam.close()
                        bracket_finished = time.monotonic_ns() // 1_000
                        bracket["bracket_running"] = 0
                        message = "计算摄影完成" if bracket["bracket_result"] == 1 else "计算摄影中止"
                        publish(running, frames, interval, message, enabled, profile=profile, profile_at=profile_at)
        elif cmd in ("fps-mode 0", "fps-mode 1") and not running:
            try:
                if not cam.connect():
                    raise RuntimeError("连接相机失败")
                chosen = cmd.endswith("1")
                select_video_rate_mode(cam, chosen)
            except (OSError, ValueError, RuntimeError) as exc:
                log(f"{cmd}: {exc}")
            finally:
                cam.close()
            publish(running, frames, interval, "就绪", enabled, profile=profile, profile_at=profile_at)
        elif cmd.startswith("fps-sync ") and not running:
            try:
                fps_sync_profile = int(cmd.split()[1])
                fps_sync_retry, fps_sync_deadline = now + 0.35, now + 3.0
            except (ValueError, IndexError):
                pass
        elif (cmd == "dlog" or cmd.startswith("dlog ")) and not running:
            try:
                if cam.connect():
                    selection = cmd[5:] if cmd.startswith("dlog ") else "toggle"
                    select_dlog_color(cam, selection, CFG_DIR)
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
            publish(running, frames, interval,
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
                if live_photo or native_heif or bracket["bracket_enabled"]:
                    why = "间隔拍摄需要退出当前拍照功能"
                    log("%s ignored: %s" % (cmd, why))
                    if not shutter:
                        publish(False, frames, interval, why, enabled, 0.0, profile)
                    continue
                if not cam.connect():
                    cam.close(); publish(False, frames, interval, "camera连接失败", enabled, 0.0, profile)
                    time.sleep(1); continue
                ok, why = prepare_interval(cam, photo_only=shutter)
                if not ok:
                    cam.close()
                    log("%s ignored: %s" % (cmd, why))
                    if not shutter:
                        publish(False, frames, interval, why, enabled, 0.0, profile)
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
        if reply_peer:
            # 命令处理完成后，通知 GUI 读取实际状态。拒绝时也回复。
            try:
                control_sock.sendto(b"ack", reply_peer)
            except OSError:
                pass  # GUI 可能已超时关闭自己的 socket，常规状态轮询仍有效
        if not running and not cam.device and fps_sync_retry <= now < fps_sync_deadline:
            fps_sync_retry = now + 0.5
            try:
                if cam.connect() and cam.profile() == fps_sync_profile:
                    select_video_rate_mode(cam, integer_mode_selected())
                    fps_sync_deadline = 0.0
            except (OSError, ValueError, RuntimeError):
                pass  # 原厂还在切模式时，等取景稳定后重试。
            finally:
                cam.close()
        # 档位轮询仅在有连接时进行（拍摄期间）；空闲零连接，不在此处 connect
        if cam.device and now - last_profile_poll >= 0.5 and not (running and now >= next_deadline):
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
                    publish(False, frames, interval, "camera连接失败", enabled, 0.0, profile)
                    continue
                profile = cam.profile()
                profile_at = time.monotonic()
                if profile != PHOTO_MODE:
                    cam.close()
                    running = state["running"] = False
                    publish(False, frames, interval, "已离开照片模式" if profile is not None else "读取拍摄模式失败",
                            enabled, profile=profile if profile is not None else -1, profile_at=profile_at)
                    profile = profile if profile is not None else -1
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
                        publish(running, frames, interval, "拍摄中", enabled, next_at, profile,
                                     profile_at)
                        last_status = time.monotonic()
                    else:
                        log("shoot fail rc=%s state=%s" % (rc, cam.capture_state()))
                        next_deadline = time.monotonic() + 2.0
        if time.monotonic() - last_status >= (0.25 if running else 0.5):
            if native_heif and hdr_selected and not running and now >= hdr_retry_at:
                selection = live_photo_burst_selection()
                if selection is not None and bool(hdr_output_mode()) != (not selection):
                    hdr_retry_at = now + 2
                    if not native_heif_busy():
                        try:
                            if cam.connect() and cam.photo_idle():
                                select_hdr_capture(not selection)
                        except (OSError, RuntimeError, ValueError) as exc:
                            log(f"HDR HEIC 切换单拍/连拍: {exc}")
                        finally:
                            cam.close()
            sync_live()
            publish(running, frames, interval,
                         "拍摄中" if running else ("已停止" if frames else "就绪"),
                         enabled, next_at, profile, profile_at)
            last_status = time.monotonic()
        select.select([control_sock], [], [], 0.1 if running else 0.25)


if __name__ == "__main__":
    if sys.argv[1:] == ["--check-idle"]:
        sys.exit(0 if Camera().idle() else "Camera is busy or its state is unavailable")
    main()
