"""Coordinate photo selections on the daemon's command thread."""
from contextlib import contextmanager

from .heic.heif_service import (
    DISK_CAPTURE_MEMORY, RAW_OUTPUT, arm_native_heif, direct_app_geometry, disable_native_heif,
    exit_direct_heif_preview, hdr_output_mode, native_capture_mode,
    native_heif_busy, native_heif_ready, refresh_native_heif_preview, set_hdr_output_mode,
    write_native_capture_mode,
)
from .live_photo.live_photo_service import (
    RUNTIME, START_MEMORY as LIVE_START_MEMORY, enable_live_photo,
    live_photo_ready, wait_live_photo_drained,
)
from .preview import prepare_photo_preview
from .raw.selection import RAW_PREFERENCE, save_raw_preference, select_raw_only
from .resources import memory_available
from .settings import settle


# The native photo hooks publish the stock drive mode under this existing path.
BURST_SELECTION = RUNTIME / "live.burst"


def read_burst_selection():
    try:
        value = BURST_SELECTION.read_bytes()
    except OSError:
        return None
    return {b"0": False, b"1": True}.get(value)


class PhotoSession:
    """Keep saved choices separate from modes temporarily blocked by burst."""

    def __init__(self, config, log):
        self.log = log
        self.interval_enabled = bool(config["enabled"])
        self.bracket_requested = bool(config["computational_photo"]) and not self.interval_enabled
        self.live_requested = bool(config["live_photo"]) and not (
            self.interval_enabled or self.bracket_requested)
        self.heic = 0
        self.hdr_requested = False
        self.transition_failed = False
        if not (self.interval_enabled or self.bracket_requested or RAW_PREFERENCE.exists()):
            try:
                _, _, _, self.heic = native_capture_mode()
                if self.heic == 2 and (saved := hdr_output_mode()):
                    self.heic = saved
                    self.hdr_requested = True
            except FileNotFoundError:
                pass
            except (OSError, ValueError) as exc:
                log(f"HEIC: 无法恢复本次开机的照片格式 ({exc})")
        if not self.heic:
            disable_native_heif()
            if self.raw_requested():
                RAW_OUTPUT.touch(mode=0o600)

    def raw_requested(self):
        return RAW_PREFERENCE.is_file() and not self.bracket_requested

    def restore_raw(self, camera):
        if not self.raw_requested() or not native_heif_ready() or native_heif_busy():
            return
        try:
            mode = native_capture_mode()
        except FileNotFoundError:
            mode = None
        # After a daemon-only restart the app can still own a live RAW graph
        # even though the daemon cleared its output selection and disk slot.
        if RAW_OUTPUT.is_file() and mode and mode[2:] == (2, 2) and direct_app_geometry() is not None:
            return
        if camera.connect() and camera.photo_idle():
            self.set_format(camera, 2)

    def single_shot(self):
        return read_burst_selection() is False

    def bracket_available(self):
        return self.bracket_requested and not self.transition_failed and self.single_shot()

    def live_available(self, ready, single):
        return self.live_requested and ready and single and not self.transition_failed and not self.raw_requested()

    def interval_available(self):
        return not (self.live_requested or self.heic or self.bracket_requested or self.transition_failed)

    @contextmanager
    def change_pipeline(self, camera, *, require_single=False, require_disk=False):
        """Restore the previous runtime settings if a pipeline change fails."""
        if native_heif_busy() or not camera.connect() or not camera.photo_idle():
            raise RuntimeError("需要空闲的普通照片模式")
        storage = camera.picture_storage_format()
        if storage not in (1, 2):
            raise RuntimeError("无法确认原厂照片格式")
        picture = camera.picture_format()
        burst = camera.burst_parameters() if require_single or require_disk else None
        if require_single and burst != (0, 1):
            raise RuntimeError("当前连拍档位下不可用")
        hdr = hdr_output_mode()
        raw = RAW_PREFERENCE.exists()
        raw_output = RAW_OUTPUT.exists()
        try:
            mode = native_capture_mode()
        except FileNotFoundError:
            mode = None

        if require_disk and (not mode or mode[2] != 2):
            raise RuntimeError("HDR 需要同帧 RAW 磁盘暂存")
        enable_live_photo(False)
        wait_live_photo_drained()

        try:
            yield storage, burst
        except (OSError, RuntimeError, ValueError):
            try:
                if not camera.connect() or not camera.photo_idle():
                    raise RuntimeError("照片取景尚未空闲")
                if not raw:
                    RAW_PREFERENCE.unlink(missing_ok=True)
                if mode is None:
                    disable_native_heif()
                else:
                    write_native_capture_mode(*mode)
                if raw_output:
                    RAW_OUTPUT.touch(mode=0o600)
                else:
                    RAW_OUTPUT.unlink(missing_ok=True)
                set_hdr_output_mode(hdr)
                settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, storage)
                if picture is not None:
                    settle(camera, camera.picture_format, camera.set_picture_format, picture)
                if burst is not None:
                    settle(camera, camera.burst_parameters, camera.set_burst_parameters, burst)
                refresh_native_heif_preview(camera)
            except (OSError, RuntimeError, ValueError) as exc:
                self.transition_failed = True
                self.log(f"照片设置恢复失败: {exc}")
            raise
        else:
            self.transition_failed = False

    def set_interval(self, camera, enabled):
        if enabled:
            if not self.raw_requested() and direct_app_geometry() is not None:
                try:
                    with self.change_pipeline(camera):
                        exit_direct_heif_preview(camera)
                        disable_native_heif()
                finally:
                    camera.close()
            elif not self.raw_requested():
                disable_native_heif()
            self.bracket_requested = self.live_requested = False
            self.heic = 0
        self.interval_enabled = enabled

    def set_bracket(self, camera, enabled):
        if not self.single_shot():
            raise RuntimeError("当前连拍档位下计算摄影不可用")
        if enabled:
            with self.change_pipeline(camera, require_single=True):
                exit_direct_heif_preview(camera)
                select_raw_only(camera)
                disable_native_heif()
            self.interval_enabled = self.live_requested = False
            self.heic = 0
        self.bracket_requested = enabled

    def set_live(self, enabled):
        if not self.single_shot():
            raise RuntimeError("当前连拍档位下 Live Photo 不可用")
        if enabled and self.raw_requested():
            raise RuntimeError("仅 RAW 不生成 Live Photo 静帧")
        if enabled and not self.live_requested and live_photo_ready():
            if self.heic and native_capture_mode()[2] != 2:
                raise RuntimeError("HEIC Live Photo 的磁盘暂存尚未就绪")
            try:
                minimum = DISK_CAPTURE_MEMORY if self.heic else LIVE_START_MEMORY
                prepare_photo_preview(self.log, minimum, "Live Photo", heic=bool(self.heic))
            except (OSError, RuntimeError, ValueError) as exc:
                self.log(f"Live Photo 准备缓冲: {exc}")
        enable_live_photo(enabled and not self.transition_failed)
        self.live_requested = enabled
        if enabled:
            self.interval_enabled = self.bracket_requested = False

    def set_hdr(self, camera, enabled):
        if not self.heic:
            raise RuntimeError("HDR 需要空闲的 HEIC 照片模式")
        with self.change_pipeline(camera, require_single=enabled, require_disk=True) as (_, burst):
            storage = 2 if enabled else self.heic
            prepare_photo_preview(self.log, DISK_CAPTURE_MEMORY, "HDR HEIC", heic=True)
            arm_native_heif(camera.picture_format(), storage, live=self.live_requested)
            settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, storage)
            settle(camera, camera.burst_parameters, camera.set_burst_parameters, burst)
            refresh_native_heif_preview(camera)
            if enabled and direct_app_geometry() is None:
                raise RuntimeError("HDR 未接入照片 RAW 管线")
            set_hdr_output_mode(self.heic if enabled else 0)

    def set_format(self, camera, selected):
        if native_heif_busy():
            raise RuntimeError("上一张照片还在写入")
        requested = {1: 1, 4: 2}.get(selected, 0)
        if self.interval_enabled and requested:
            raise RuntimeError("HEIC 需要空闲的普通照片模式")
        if (requested or selected == 2) and not native_heif_ready():
            raise RuntimeError("原生照片取帧模块未就绪")
        with self.change_pipeline(camera):
            storage = requested or (2 if selected in (2, 3) else 1)
            single = self.single_shot()
            selected_hdr = requested and self.hdr_requested and single
            if selected_hdr:
                storage = 2
            if requested or selected == 2:
                settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, storage)
                label = "仅 RAW" if selected == 2 else "HEIC"
                prepare_photo_preview(self.log, DISK_CAPTURE_MEMORY, label, heic=True)
                if memory_available() < DISK_CAPTURE_MEMORY:
                    raise RuntimeError(f"{label} 暂存所需内存尚未恢复")
                arm_native_heif(camera.picture_format(), storage, live=bool(requested and self.live_requested and single),
                                raw_only=selected == 2)
            else:
                disable_native_heif()
                settle(camera, camera.picture_storage_format, camera.set_picture_storage_format, storage)
            refresh_native_heif_preview(camera)
            set_hdr_output_mode(requested if selected_hdr else 0)
            if selected == 2:
                save_raw_preference()
            else:
                RAW_PREFERENCE.unlink(missing_ok=True)

        self.heic = requested
        if selected == 2:
            self.live_requested = False
        if not requested:
            self.hdr_requested = False
