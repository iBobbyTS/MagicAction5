#!/usr/bin/python3
"""Serialize camera commands and schedule interval captures.

/run/magicaction5/command.sock carries one ASCII command per datagram. The GUI
receives b"ack" after a setting is processed, then reads the resulting state.
While idle, the worker closes its Binder connection to allow power-off.
"""
import json
import os
import select
import signal
import sys
import threading
import time

RUN = "/run/magicaction5"
CFG_DIR = "/data/magicaction5"

if __package__:
    from .camera_control import Camera
    from .control_socket import open_command_socket, receive_command
    from .photo.bracket.photo_bracket import run_bracket
    from .photo.heic.heif_service import (HEIC_QP, hdr_output_mode, native_heif_busy, native_heif_ready,
                                          set_photo_encoding, watch_native_heif)
    from .photo.interval import PHOTO_MODE, key_monitor, prepare_interval
    from .photo.interval_power import IntervalPower, IntervalPreview
    from .photo.live_photo.live_photo_service import (
        ENABLE as LIVE_ENABLE, FAILED as LIVE_FAILED, HEIC_ENCODING, WARM as LIVE_WARM,
        enable_live_photo, live_photo_ready, watch_live_photos,
    )
    from .photo.raw.selection import confirm_raw_only, select_raw_only
    from .photo.session import PhotoSession, read_burst_selection
    from .video.color.preview_lut import watch_preview_lut
    from .video.color.video_color import select_video_color
    from .video.frame_rate.integer_fps_profiles import RUNTIME as FPS_RUNTIME, integer_mode_selected, select_video_rate_mode
else:
    # The service uses -I. Resolve sibling modules from its installed directory.
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
    from camera_control import Camera
    from control_socket import open_command_socket, receive_command
    from photo.bracket.photo_bracket import run_bracket
    from photo.heic.heif_service import (HEIC_QP, hdr_output_mode, native_heif_busy, native_heif_ready,
                                          set_photo_encoding, watch_native_heif)
    from photo.interval import PHOTO_MODE, key_monitor, prepare_interval
    from photo.interval_power import IntervalPower, IntervalPreview
    from photo.live_photo.live_photo_service import (
        ENABLE as LIVE_ENABLE, FAILED as LIVE_FAILED, HEIC_ENCODING, WARM as LIVE_WARM,
        enable_live_photo, live_photo_ready, watch_live_photos,
    )
    from photo.raw.selection import confirm_raw_only, select_raw_only
    from photo.session import PhotoSession, read_burst_selection
    from video.color.preview_lut import watch_preview_lut
    from video.color.video_color import select_video_color
    from video.frame_rate.integer_fps_profiles import RUNTIME as FPS_RUNTIME, integer_mode_selected, select_video_rate_mode


def log(msg):
    try:
        with open(CFG_DIR + "/magicaction5.log", "a") as f:
            f.write(time.strftime("[%H:%M:%S] ") + msg + "\n")
    except OSError:
        pass


PROXY_RESTORE = "/run/magicaction5-video-log/proxy-restore"
PROXY_RECORD = "/run/magicaction5-video-log/proxy-record"


def publish_proxy_restore(enabled):
    """The camera process latches this marker when each Log recording starts."""
    publish_marker(PROXY_RESTORE, enabled, "代理还原开关未发布")


def publish_proxy_record(enabled):
    """Independent of restoration: 0 makes the camera-side hook hand the stock
    engine a recording mode without its proxy stream the next time the engine is
    created (camera-service start), so no low-rate video file is written."""
    publish_marker(PROXY_RECORD, enabled, "代理录制开关未发布")


def publish_video_settings(cfg):
    """Both markers from the saved configuration."""
    publish_proxy_restore(cfg["proxy_restore"] == 1)
    publish_proxy_record(cfg["proxy_record"] == 1)


def video_settings_present():
    return os.path.exists(PROXY_RESTORE) and os.path.exists(PROXY_RECORD)


def publish_marker(path, enabled, message):
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w") as stream:
            stream.write("1" if enabled else "0")
        os.chmod(tmp, 0o600)
        os.rename(tmp, path)
    except OSError as exc:
        log(f"{message}: {exc}")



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


def main():
    os.makedirs(RUN, exist_ok=True)
    os.makedirs(CFG_DIR, exist_ok=True)
    with open_command_socket(RUN) as control_sock:
        # The old service and its encoder subprocess have exited before restart.
        HEIC_ENCODING.unlink(missing_ok=True)
        stop = threading.Event()
        display = threading.Thread(target=watch_preview_lut, args=(stop, log), daemon=True)
        display.start()
        try:
            run(control_sock)
        finally:
            stop.set()
            display.join(timeout=3)


def run(control_sock):
    cfg = {"interval": 5, "enabled": 0, "interval_power": 0, "computational_photo": 0, "live_photo": 0,
           "heic_quality": len(HEIC_QP) - 1, "raw_lossless": 1, "proxy_restore": 1, "proxy_record": 1}
    try:
        with open(CFG_DIR + "/config.json") as stream:
            stored = json.load(stream)
        if isinstance(stored, dict):
            for key in cfg:
                if key in stored:
                    cfg[key] = stored[key]
    except (OSError, ValueError):
        pass
    cfg["heic_quality"], cfg["raw_lossless"] = set_photo_encoding(cfg["heic_quality"], cfg["raw_lossless"])
    cfg["proxy_restore"] = int(cfg["proxy_restore"] == 1)
    cfg["proxy_record"] = int(cfg["proxy_record"] == 1)
    publish_video_settings(cfg)
    interval = cfg["interval"]
    interval_power = cfg["interval_power"] == 1
    power_session = IntervalPower(RUN, log)
    interval_preview = IntervalPreview(RUN, log)
    photo = PhotoSession(cfg, log)
    bracket = {"bracket_running": 0, "bracket_frames": 0, "bracket_result": 0}
    live_worker = None
    burst_selection_probed = False
    hdr_retry_at = 0
    raw_retry_at = 0
    raw_interval = False
    first_raw_pending = False
    native_worker = None
    photo_format_target = -1
    bracket_finished = 0
    cam = Camera(log)
    if power_session.lease.exists():
        power_session.restore(cam)
        cam.close()
    if interval_preview.ownership.exists():
        interval_preview.finish(cam)
        cam.close()
    running = False
    frames = 0
    next_deadline = 0.0
    last_status = 0.0
    next_at = 0.0
    profile = -1          # 当前 topmode 档位（5=普通拍照）；-1=未知（GUI 侧隐藏选项）
    profile_at = 0.0      # 档位实读时的 monotonic 秒（GUI 采纳判定用）
    last_profile_poll = 0.0

    def stop_power_session():
        power_session.restore(cam)
        interval_preview.finish(cam)

    def save_cfg():
        cfg["interval"], cfg["enabled"] = interval, int(photo.interval_enabled)
        cfg["interval_power"] = int(interval_power)
        cfg["computational_photo"] = int(photo.bracket_requested)
        cfg["live_photo"] = int(photo.live_requested)
        with open(CFG_DIR + "/config.json.tmp", "w") as f:
            json.dump(cfg, f)
        os.replace(CFG_DIR + "/config.json.tmp", CFG_DIR + "/config.json")

    def publish(running, frames, interval, message, enabled, *args, **kwargs):
        # The display service owns the runtime directory and may recreate it.
        if not os.path.isfile(PROXY_RESTORE):
            publish_proxy_restore(cfg["proxy_restore"] == 1)
        if not os.path.isfile(PROXY_RECORD):
            publish_proxy_record(cfg["proxy_record"] == 1)
        ready = live_photo_ready()
        single = read_burst_selection() is False
        effective_live = photo.live_available(ready, single)
        if photo.transition_failed:
            message = "照片设置恢复失败"
        write_status(running, frames, interval, message, enabled, *args, **kwargs, bracket={
            **bracket, "bracket_enabled": int(photo.bracket_requested and not photo.transition_failed),
            "interval_power": int(interval_power),
            "burst_blocked": int(not single),
            "live_ready": int(ready), "live_blocked": int(ready and not single),
            "live_photo": int(effective_live),
            "live_warm": int(effective_live and LIVE_WARM.is_file()),
            "live_failed": int(effective_live and LIVE_FAILED.is_file()),
            "native_heif_ready": int(native_heif_ready()), "native_heif": 0 if photo.transition_failed else photo.heic,
            "native_heif_busy": int(native_heif_busy()),
            "photo_hdr": int(not photo.transition_failed and bool(hdr_output_mode())),
            "photo_transition_failed": int(photo.transition_failed),
            "photo_format_target": photo_format_target,
            "heic_quality": cfg["heic_quality"], "raw_lossless": cfg["raw_lossless"], "proxy_restore": cfg["proxy_restore"], "proxy_record": cfg["proxy_record"],
            "fps_ready": int((FPS_RUNTIME / "current-usf-candidate.json").is_file()),
            "integer_fps": int(integer_mode_selected()),
        })

    def sync_live():
        nonlocal live_worker, burst_selection_probed
        try:
            ready = live_photo_ready()
            if not ready:
                burst_selection_probed = False
            elif read_burst_selection() is None and not burst_selection_probed:
                burst_selection_probed = True
                # Seed the stock notification state after boot without holding
                # a Binder connection between status updates.
                probe = Camera(log)
                try:
                    if probe.connect():
                        probe.burst_parameters()
                finally:
                    probe.close()
            if photo.live_available(ready, photo.single_shot()):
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
        if (photo.heic or photo.raw_requested()) and native_worker is None:
            native_worker = threading.Thread(target=watch_native_heif, args=(log,), daemon=True)
            native_worker.start()

    def bracket_progress(shot, paths):
        bracket["bracket_frames"] = shot
        log("bracket %d %s" % (shot, ", ".join(path.name for path in paths)))
        publish(running, frames, interval, "计算摄影", photo.interval_enabled, profile=profile, profile_at=profile_at)

    log("daemon start, interval=%d enabled=%d" % (interval, photo.interval_enabled))
    sync_heif()
    publish(False, 0, interval, "就绪", photo.interval_enabled, 0.0, profile)   # 清残留：重启后立即归零
    state = {"enabled": photo.interval_enabled, "running": False}
    threading.Thread(target=key_monitor, args=(state, RUN, CFG_DIR, log), daemon=True).start()
    fps_sync_profile = -1
    fps_sync_deadline = fps_sync_retry = 0.0
    while True:
        now = time.monotonic()
        cmd, reply_peer = receive_command(control_sock)
        # The runtime directory belongs to qmmf-server and is emptied whenever it
        # stops; the camera-side hooks would fall back to their defaults.
        if not video_settings_present():
            publish_video_settings(cfg)
        if cmd.startswith("interval "):
            try:
                v = int(cmd.split()[1])
                if 1 <= v <= 3600:
                    interval = v
                    save_cfg()
            except ValueError:
                pass
        elif cmd.startswith(("heic-quality ", "raw-lossless ", "proxy-restore ", "proxy-record ")):
            key, _, value = cmd.partition(" ")
            key = key.replace("-", "_")
            limit = len(HEIC_QP) if key == "heic_quality" else 2
            if (len(value) == 1 and value.isdecimal() and int(value) < limit
                    and not running and not bracket["bracket_running"] and not native_heif_busy()):
                previous = cfg[key]
                cfg[key] = int(value)
                try:
                    save_cfg()
                except OSError as exc:
                    cfg[key] = previous
                    log(f"照片编码设置未保存: {exc}")
                else:
                    set_photo_encoding(cfg["heic_quality"], cfg["raw_lossless"])
                    publish_video_settings(cfg)
            publish(running, frames, interval, "拍摄中" if running else "就绪",
                    photo.interval_enabled, next_at, profile, profile_at)
            last_status = time.monotonic()
        elif cmd.startswith("interval-settings "):
            try:
                _, enable, seconds, power = cmd.split()
                seconds = int(seconds)
                if enable not in ("0", "1") or power not in ("0", "1") or not 1 <= seconds <= 3600:
                    raise ValueError("无效的间隔设置")
                if running or bracket["bracket_running"] or native_heif_busy():
                    raise RuntimeError("相机还在拍摄或写入")
                enabled = enable == "1"
                if enabled != photo.interval_enabled:
                    photo.set_interval(cam, enabled)
                interval = seconds
                interval_power = power == "1"
                state["enabled"] = photo.interval_enabled
                save_cfg()
                sync_live()
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"间隔拍摄: {exc}")
            publish(running, frames, interval, "拍摄中" if running else "已停止" if frames else "就绪",
                    photo.interval_enabled, next_at, profile, profile_at)
            last_status = time.monotonic()
        elif (cmd in ("enable 1", "bracket-enable 1", "live-enable 0", "live-enable 1")
              and native_heif_busy()):
            log("HEIC: 上一张照片还在写入")
        # GUI 状态轮询有延迟；运行中的配置变更由 daemon 最终拒绝。
        elif cmd in ("enable 0", "enable 1") and not running:
            try:
                photo.set_interval(cam, cmd.endswith("1"))
                state["enabled"] = photo.interval_enabled
                save_cfg()
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"间隔拍摄: {exc}")
            finally:
                sync_live()
            publish(running, frames, interval, "已停止" if frames else "就绪",
                    photo.interval_enabled, profile=profile, profile_at=profile_at)
            last_status = time.monotonic()
        elif (cmd in ("bracket-enable 0", "bracket-enable 1") and not running):
            bracket["bracket_result"] = bracket["bracket_frames"] = 0
            try:
                photo.set_bracket(cam, cmd.endswith("1"))
                state["enabled"] = photo.interval_enabled
                save_cfg()
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"计算摄影: {exc}")
            finally:
                cam.close()
                sync_live()
            publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
        elif cmd in ("live-enable 0", "live-enable 1") and not running and not photo.bracket_requested:
            try:
                photo.set_live(cmd.endswith("1"))
                state["enabled"] = photo.interval_enabled
                save_cfg()
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"live photo: {exc}")
            sync_live()
            publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
        elif cmd in ("photo-hdr 0", "photo-hdr 1"):
            try:
                requested = cmd.endswith("1")
                if running or bracket["bracket_running"] or photo.interval_enabled:
                    raise RuntimeError("相机拍摄中")
                if requested != bool(hdr_output_mode()) or photo.transition_failed:
                    photo.set_hdr(cam, requested)
                photo.hdr_requested = requested
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"HDR HEIC: {exc}")
            finally:
                cam.close()
                sync_live()
            publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
        elif (cmd in ("photo-format 0", "photo-format 1", "photo-format 2", "photo-format 3", "photo-format 4")
              and not running and not photo.bracket_requested):
            selected = int(cmd[-1])
            try:
                if not native_heif_busy():
                    photo_format_target = selected
                    publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
                photo.set_format(cam, selected)
                sync_heif()
                save_cfg()
            except (OSError, RuntimeError, ValueError) as exc:
                log(f"HEIC: {exc}")
            finally:
                cam.close()
                photo_format_target = -1
                sync_live()
            publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
        elif cmd.startswith("bracket ") and photo.bracket_available() and not running:
            stamp = cmd[8:]
            now_us = time.monotonic_ns() // 1_000
            if stamp.isascii() and stamp.isdecimal():
                shutter_us = int(stamp)
                if bracket_finished < shutter_us <= now_us and now_us - shutter_us < 1_500_000:
                    bracket.update(bracket_running=1, bracket_frames=0, bracket_result=0)
                    publish(running, frames, interval, "计算摄影", photo.interval_enabled, profile=profile, profile_at=profile_at)
                    try:
                        if not cam.connect():
                            raise RuntimeError("连接相机失败")
                        if cam.burst_parameters() != (0, 1):
                            raise RuntimeError("当前连拍档位下计算摄影不可用")
                        try:
                            confirm_raw_only(cam)
                        except RuntimeError:
                            select_raw_only(cam)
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
                        publish(running, frames, interval, message, photo.interval_enabled, profile=profile, profile_at=profile_at)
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
            publish(running, frames, interval, "就绪", photo.interval_enabled, profile=profile, profile_at=profile_at)
        elif cmd.startswith("fps-sync ") and not running:
            try:
                fps_sync_profile = int(cmd.split()[1])
                fps_sync_retry, fps_sync_deadline = now + 0.35, now + 3.0
            except (ValueError, IndexError):
                pass
        elif cmd.startswith("video-color ") and not running:
            try:
                if cam.connect():
                    select_video_color(cam, cmd.split(" ", 1)[1], CFG_DIR)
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
                         photo.interval_enabled, next_at, profile, profile_at)
        elif cmd in ("startphoto", "startdelay") or cmd == "start" or cmd.startswith("start "):
            shutter = cmd in ("startphoto", "startdelay")
            if shutter and not photo.interval_enabled:
                continue
            if not shutter:
                try:
                    v = int(cmd.split()[1])
                    if 1 <= v <= 3600:
                        interval = v
                except (ValueError, IndexError):
                    pass
            if not running:
                if not photo.interval_available():
                    why = "间隔拍摄需要退出当前拍照功能"
                    log("%s ignored: %s" % (cmd, why))
                    if not shutter:
                        publish(False, frames, interval, why, photo.interval_enabled, 0.0, profile)
                    continue
                if not cam.connect():
                    cam.close(); publish(False, frames, interval, "camera连接失败", photo.interval_enabled, 0.0, profile)
                    time.sleep(1); continue
                raw_only = photo.raw_requested()
                ok, why = prepare_interval(cam, log, photo_only=shutter, raw_only=raw_only)
                if not ok:
                    cam.close()
                    log("%s ignored: %s" % (cmd, why))
                    if not shutter:
                        publish(False, frames, interval, why, photo.interval_enabled, 0.0, profile)
                    continue
                # 物理快门由原厂拍第一张，其余入口由间隔拍摄引擎拍第一张。
                native_first_shot = cmd == "startdelay"
                raw_interval = raw_only
                first_raw_pending = native_first_shot and raw_only
                running = True; frames = int(native_first_shot and not raw_only); state["running"] = True
                profile, profile_at = PHOTO_MODE, time.monotonic()
                next_deadline = profile_at + (interval if native_first_shot else 0.5)
                next_at = next_deadline
                if interval_power or raw_interval:
                    interval_preview.begin(raw_only=raw_only)
                if interval_power:
                    power_session.start(cam)
                log("%s interval=%d" % (cmd, interval))
        elif cmd == "stop":
            if running:
                running = False; state["running"] = False
                log("stop frames=%d" % frames)
            stop_power_session()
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
            if first_raw_pending and interval_preview.capture_written():
                frames += 1
                first_raw_pending = False
            if interval_power and profile == PHOTO_MODE:
                try:
                    interval_preview.tick(cam, next_deadline)
                except (OSError, RuntimeError, ValueError) as exc:
                    log(f"间隔拍摄取景: {exc}")
                    running = state["running"] = False
                    stop_power_session()
                    cam.close()
                    publish(False, frames, interval, "取景未恢复", photo.interval_enabled, 0.0, profile)
                    continue
            elif interval_power and (profile >= 0 or interval_preview.ownership.exists()):
                running = state["running"] = False
                stop_power_session()
                cam.close()
                publish(False, frames, interval, "已离开照片模式" if profile >= 0 else "读取拍摄模式失败",
                        photo.interval_enabled, profile=profile, profile_at=profile_at)
                continue
            now = time.monotonic()
            if now >= next_deadline:
                if not cam.connect():
                    cam.close(); running = False; state["running"] = False
                    stop_power_session()
                    publish(False, frames, interval, "camera连接失败", photo.interval_enabled, 0.0, profile)
                    continue
                profile = cam.profile()
                profile_at = time.monotonic()
                if profile != PHOTO_MODE:
                    cam.close()
                    running = state["running"] = False
                    stop_power_session()
                    publish(False, frames, interval, "已离开照片模式" if profile is not None else "读取拍摄模式失败",
                            photo.interval_enabled, profile=profile if profile is not None else -1, profile_at=profile_at)
                    profile = profile if profile is not None else -1
                    continue
                cs = cam.capture_state()
                if cs != 0:
                    next_deadline = now + 0.5  # 忙：半秒后重试，不补拍
                else:
                    if interval_power or raw_interval:
                        interval_preview.before_shot()
                    first_raw_pending = False
                    ok, rc = cam.shoot_once()
                    if ok and raw_interval and not interval_preview.capture_written():
                        ok, rc = False, "DNG 未发布"
                    if ok:
                        frames += 1
                        next_deadline += interval
                        if next_deadline < time.monotonic():
                            next_deadline = time.monotonic() + interval
                        next_at = next_deadline
                        publish(running, frames, interval, "拍摄中", photo.interval_enabled, next_at, profile,
                                     profile_at)
                        last_status = time.monotonic()
                    else:
                        log("shoot fail rc=%s state=%s" % (rc, cam.capture_state()))
                        next_deadline = time.monotonic() + 2.0
        if time.monotonic() - last_status >= (0.25 if running else 0.5):
            if not running and photo.raw_requested() and not cam.device and now >= raw_retry_at:
                raw_retry_at = now + 3
                try:
                    photo.restore_raw(cam)
                    sync_heif()
                except (OSError, RuntimeError, ValueError) as exc:
                    log(f"仅 RAW 恢复: {exc}")
                finally:
                    cam.close()
            if photo.heic and photo.hdr_requested and not running and now >= hdr_retry_at:
                selection = read_burst_selection()
                if selection is not None and bool(hdr_output_mode()) != (not selection):
                    hdr_retry_at = now + 2
                    if not native_heif_busy():
                        try:
                            if cam.connect() and cam.photo_idle():
                                photo.set_hdr(cam, not selection)
                        except (OSError, RuntimeError, ValueError) as exc:
                            log(f"HDR HEIC 切换单拍/连拍: {exc}")
                        finally:
                            cam.close()
            sync_live()
            publish(running, frames, interval,
                         "拍摄中" if running else ("已停止" if frames else "就绪"),
                         photo.interval_enabled, next_at, profile, profile_at)
            last_status = time.monotonic()
        select.select([control_sock], [], [], 0.1 if running else 0.25)


if __name__ == "__main__":
    if sys.argv[1:] == ["--check-idle"]:
        sys.exit(0 if Camera().idle() else "Camera is busy or its state is unavailable")
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    main()