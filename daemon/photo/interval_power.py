"""Own device power settings changed during a photo interval session."""
import json
import os
from pathlib import Path
import struct
import tempfile
import time

from .media import ShotFiles
from .preview import wait_for_photo_preview

if __package__ == "photo":
    from camera_control import picture_geometry
else:
    from ..camera_control import picture_geometry


PANEL_POWER = tuple(Path(f"/sys/class/backlight/panel{index}-backlight/bl_power")
                    for index in range(2))
WIFI_FLAGS = Path("/sys/class/net/wlan0/flags")
RFKILL = Path("/sys/class/rfkill")
WIFI_NAMES = {"phy0", "brcmfmac-wifi"}
RECORDING_LEASE = "native-audio"
USB_MODE = Path("/sys/devices/platform/soc/a600000.ssusb/mode")
USB_ONLINE = Path("/sys/class/power_supply/usb/online")
USB_CONFIG = Path("/sys/kernel/config/usb_gadget/g1/configs/c.1")
USB_CHARGING_FUNCTIONS = {"ffs.adb", "ffs.bulk", "ffs.bulk1", "ffs.bulk4", "ffs.bulk5"}
USB_LEASE = "usb-mode"
CAMERA_RUNTIME = Path("/run/magicaction5-photo")
START_BEFORE_SHOT = 1.8
MIN_OFF_TIME = 5.0
# 距唤醒大于 5 秒，等价于当前时间早于下一张快门前 6.8 秒。
MIN_PAUSE_LEAD = START_BEFORE_SHOT + MIN_OFF_TIME


class IntervalPreview:
    """Pause between stills after the selected format has published its outputs."""

    def __init__(self, runtime, log):
        self.ownership = Path(runtime) / "interval-preview-owner"
        self.request = CAMERA_RUNTIME / "interval-preview"
        self.log = log
        self.files = None
        self.writes = {}
        self.required = {".JPG", ".DNG"}
        self.preparing_shot = True

    def producer(self):
        pid = int((CAMERA_RUNTIME / "live.pid").read_text())
        if pid <= 1 or os.readlink(f"/proc/{pid}/exe") != "/usr/bin/dji_camera3":
            raise RuntimeError("取景进程尚未就绪")
        return pid

    def begin(self, *, raw_only=False):
        self.preparing_shot = False
        self.required = {".DNG"} if raw_only else {".JPG", ".DNG"}
        try:
            self.files = ShotFiles()
        except (OSError, RuntimeError) as exc:
            self.log(f"间隔拍摄保持取景: {exc}")

    def before_shot(self):
        self.take_file_events()
        self.writes.clear()
        self.preparing_shot = False

    def take_file_events(self):
        if self.files is None:
            return ()
        try:
            return tuple(self.files.drain())
        except (OSError, RuntimeError) as exc:
            self.files.close()
            self.files = None
            self.log(f"间隔拍摄保持取景: {exc}")
            return ()

    def capture_written(self):
        for path in self.take_file_events():
            self.writes.setdefault(path.with_suffix(""), set()).add(path.suffix.upper())
        return any(self.required <= suffixes for suffixes in self.writes.values())

    def tick(self, camera, shot_deadline):
        if self.ownership.exists():
            if time.monotonic() >= shot_deadline - START_BEFORE_SHOT:
                self.resume(camera)
                self.preparing_shot = True
            return
        if self.files is None or self.preparing_shot:
            return
        pause_by = shot_deadline - MIN_PAUSE_LEAD
        if not self.capture_written() or time.monotonic() >= pause_by:
            return
        if not camera.photo_idle() or time.monotonic() >= pause_by:
            return
        self.preparing_shot = True
        try:
            self.pause(camera)
        except (OSError, RuntimeError, ValueError) as exc:
            self.log(f"间隔拍摄保持取景: {exc}")

    def pause(self, camera):
        pid = self.producer()
        picture = camera.picture_format()
        geometry = picture_geometry(picture)
        if geometry is None:
            raise RuntimeError("照片尺寸未知")
        size, aspect = geometry
        request = struct.pack("<QQII", pid, time.monotonic_ns() + 2_000_000_000, size, aspect)
        # Journal before handing ownership to the camera app, so daemon restart
        # can recover even if it occurs while the Binder request is in flight.
        owner = self.ownership.with_suffix(".tmp")
        owner.write_text(str(pid))
        owner.replace(self.ownership)
        try:
            with tempfile.NamedTemporaryFile(dir=self.request.parent, delete=False) as pending:
                staged = Path(pending.name)
                pending.write(request)
            try:
                staged.replace(self.request)
                if camera.set_picture_format(picture) or self.request.exists():
                    raise RuntimeError("原厂取景暂停请求未生效")
            finally:
                staged.unlink(missing_ok=True)
                self.request.unlink(missing_ok=True)
        except (OSError, RuntimeError, ValueError):
            self.resume(camera)
            raise

    def resume(self, camera, *, verify=True):
        try:
            pid = int(self.ownership.read_text())
        except FileNotFoundError:
            return
        if self.producer() == pid:
            if not camera.connect():
                raise RuntimeError("连接相机以恢复取景失败")
            profile = camera.profile()
            if profile is None:
                raise RuntimeError("读取取景模式失败")
            if profile == 5:
                picture = camera.picture_format()
                if picture is None or camera.set_picture_format(picture):
                    raise RuntimeError("相机取景恢复失败")
                if verify:
                    wait_for_photo_preview(pid)
        self.ownership.unlink(missing_ok=True)

    def finish(self, camera):
        if self.files is not None:
            self.files.close()
            self.files = None
        self.writes.clear()
        try:
            self.resume(camera, verify=False)
        except (OSError, RuntimeError, ValueError) as exc:
            self.log(f"间隔拍摄取景恢复: {exc}")


class IntervalPower:
    """Suspend display, idle Wi-Fi, microphone and USB data for the whole session."""

    def __init__(self, runtime, log):
        self.lease = Path(runtime) / "interval-power.json"
        self.audio_lease = CAMERA_RUNTIME / "interval-audio"
        self.log = log

    def apply_audio(self, camera, pause):
        if pause:
            with tempfile.NamedTemporaryFile(dir=self.audio_lease.parent, delete=False) as pending:
                staged = Path(pending.name)
            try:
                staged.replace(self.audio_lease)
            finally:
                staged.unlink(missing_ok=True)
        else:
            self.audio_lease.unlink(missing_ok=True)

        if not camera.connect():
            raise RuntimeError("连接相机失败")
        profile = camera.profile()
        if profile is None:
            raise RuntimeError("相机模式未知")
        # A mode switch already restores the original audio path natively.
        if profile == 5:
            picture = camera.picture_format()
            if picture is None or camera.set_picture_format(picture):
                raise RuntimeError("音频状态未应用")

    def switches(self):
        switches = {panel: "4" for panel in PANEL_POWER}
        try:
            if not (int(WIFI_FLAGS.read_text(), 16) & 1):
                switches.update({p / "soft": "1" for p in self.wifi_radios()})
        except (OSError, ValueError):
            pass
        return switches

    def wifi_radios(self):
        for radio in RFKILL.glob("rfkill*"):
            try:
                if ((radio / "type").read_text().strip() == "wlan"
                        and (radio / "name").read_text().strip() in WIFI_NAMES):
                    yield radio
            except OSError:
                continue

    def save_lease(self, entries):
        staged = self.lease.with_suffix(".tmp")
        staged.write_text(json.dumps(entries))
        staged.replace(self.lease)

    def pause_usb(self, entries):
        if USB_MODE.read_text().strip() != "peripheral" or USB_ONLINE.read_text().strip() != "1":
            return
        functions = {Path(os.readlink(path)).name for path in USB_CONFIG.iterdir() if path.is_symlink()}
        # Keep storage, MTP and webcam sessions attached. Stock timelapse
        # enters DWC3 runtime suspend by switching the charging link to none.
        if functions and functions <= USB_CHARGING_FUNCTIONS:
            entries[USB_LEASE] = "peripheral"
            self.save_lease(entries)
            USB_MODE.write_text("none\n")

    def start(self, camera):
        if self.lease.exists():
            return
        entries = {}
        for path, off in self.switches().items():
            try:
                if path.read_text().strip() == "0":
                    entries[str(path)] = off
            except OSError:
                continue
        entries[RECORDING_LEASE] = "1"
        try:
            self.save_lease(entries)
            for name, off in entries.items():
                if name != RECORDING_LEASE:
                    Path(name).write_text(off + "\n")
        except OSError as exc:
            self.log(f"间隔拍摄节电: {exc}")
            self.restore(camera)
            return
        try:
            self.apply_audio(camera, True)
        except (OSError, RuntimeError) as exc:
            self.log(f"间隔拍摄录音输入暂停: {exc}")
        try:
            self.pause_usb(entries)
        except FileNotFoundError:
            pass
        except OSError as exc:
            self.log(f"间隔拍摄 USB 暂停: {exc}")

    def restore(self, camera):
        try:
            entries = json.loads(self.lease.read_text())
        except FileNotFoundError:
            return
        except (OSError, ValueError) as exc:
            self.log(f"间隔拍摄节电恢复记录: {exc}")
            return
        if not isinstance(entries, dict):
            self.log("间隔拍摄节电恢复记录格式无效")
            return
        allowed = {str(p): "4" for p in PANEL_POWER} | {str(p / "soft"): "1" for p in self.wifi_radios()}
        failed = False
        for name, off in entries.items():
            if name == RECORDING_LEASE and off == "1":
                try:
                    self.apply_audio(camera, False)
                except (OSError, RuntimeError) as exc:
                    failed = True
                    self.log(f"间隔拍摄录音输入恢复: {exc}")
                continue
            if name == USB_LEASE and off == "peripheral":
                try:
                    if USB_MODE.read_text().strip() == "none":
                        USB_MODE.write_text("peripheral\n")
                except OSError as exc:
                    failed = True
                    self.log(f"间隔拍摄 USB 恢复: {exc}")
                continue
            if allowed.get(name) != off:
                continue
            try:
                path = Path(name)
                if path.read_text().strip() == off:
                    path.write_text("0\n")
            except FileNotFoundError:
                continue
            except OSError as exc:
                failed = True
                self.log(f"间隔拍摄节电恢复 {name}: {exc}")
        if not failed:
            try:
                self.lease.unlink(missing_ok=True)
            except OSError as exc:
                self.log(f"间隔拍摄节电清理: {exc}")
