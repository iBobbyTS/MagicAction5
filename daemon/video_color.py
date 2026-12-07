"""Select and restore the custom recording color via the stock video settings."""
import json
import os
import tempfile

if __package__:
    from .integer_fps_profiles import integer_mode_selected, video_rate_variant
else:
    from integer_fps_profiles import integer_mode_selected, video_rate_variant

DLOG_RUN = "/run/magiclapse-dlog"
DLOG_FORMAT = bytes.fromhex("1006000000")
DLOG_SOURCE = (61, DLOG_FORMAT)
_LOG_CARRIER_FORMATS = (DLOG_FORMAT, video_rate_variant(DLOG_FORMAT, True))
STOCK_VIDEO_COLORS = (0, 60, 61, 63)
CAMERA_TEMP = "/sys/class/thermal/thermal_zone60/temp"


def read_dlog_selection(path):
    try:
        with open(path) as f:
            value = json.load(f)
    except FileNotFoundError:
        return None
    if isinstance(value, list) and len(value) == 2:
        profile = "on"
        color, format_hex = value
    elif isinstance(value, list) and len(value) == 3 and value[0] == "clog2":
        profile, color, format_hex = value
    else:
        raise ValueError("Invalid saved video color")
    if type(color) is not int or color not in STOCK_VIDEO_COLORS or not isinstance(format_hex, str):
        raise ValueError("Invalid saved video color")
    video_format = bytes.fromhex(format_hex)
    if len(video_format) != len(DLOG_FORMAT):
        raise ValueError("Invalid saved video color")
    return profile, color, video_format.hex()


def save_dlog_selection(path, selection):
    if selection is None:
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass
        return
    with tempfile.NamedTemporaryFile(mode="w", dir=os.path.dirname(path), delete=False) as f:
        staged = f.name
        try:
            value = selection[1:] if selection[0] == "on" else selection
            json.dump(value, f, separators=(",", ":"))
            f.flush()
            os.fsync(f.fileno())
            os.replace(staged, path)
        finally:
            if os.path.exists(staged):
                os.unlink(staged)


def select_dlog_color(camera, selection, config_dir):
    ready = os.path.join(DLOG_RUN, "ready")
    armed = os.path.join(DLOG_RUN, "armed")
    saved_path = os.path.join(config_dir, "dlog-selection.json")
    with open(ready) as f:
        pid = int(f.read().strip())
    if pid <= 1 or os.readlink(f"/proc/{pid}/exe") != "/usr/bin/qmmf-server":
        raise RuntimeError("D-Log recorder unavailable")
    before = camera.video_settings()
    previous = read_dlog_selection(armed)
    saved = read_dlog_selection(saved_path)
    integer = integer_mode_selected()
    active = previous is not None and before[0] == DLOG_SOURCE[0] and before[1] in _LOG_CARRIER_FORMATS
    if selection == "toggle":  # 已安装旧版 GUI 仍可使用
        selection = str(previous[1]) if active else "on"
    if selection == "restore":
        if active or saved is None:
            return
        selection = saved[0]
        restore = saved[1:]
    else:
        restore = previous[1:] if active else (before[0], before[1].hex())

    if selection in ("on", "clog2"):
        after = (DLOG_SOURCE[0], video_rate_variant(DLOG_SOURCE[1], integer))
        desired = (selection, *restore)
        if selection == "clog2" and not os.path.isfile(os.path.join(DLOG_RUN, "clog2-ready")):
            raise RuntimeError("C-Log2 recorder unavailable")
        if not active or desired != previous:
            with open("/proc/meminfo") as memory:
                available = next((int(line.split()[1]) for line in memory if line.startswith("MemAvailable:")), 0)
            if available < 850_000:
                raise RuntimeError("可用内存不足，未切换录像色彩")
            if selection == "clog2":
                with open(CAMERA_TEMP) as sensor:
                    if int(sensor.read()) >= 65_000:
                        raise RuntimeError("相机温度过高，未启用 C-Log2")
    else:
        color = int(selection)
        if color not in STOCK_VIDEO_COLORS:
            raise ValueError("unsupported stock video color")
        after = color, video_rate_variant(bytes.fromhex(restore[1]), integer)
        desired = None

    saved_changed = False
    try:
        if after != before:
            camera.set_video_settings(*after)
        if saved != desired:
            save_dlog_selection(saved_path, desired)
            saved_changed = True
        if previous != desired:
            save_dlog_selection(armed, desired)
    except Exception:
        try:
            if saved_changed:
                save_dlog_selection(saved_path, saved)
        finally:
            if after != before:
                camera.set_video_settings(*before)
        raise
