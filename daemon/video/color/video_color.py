"""Select and restore the custom recording color via the stock video settings."""
import json
import os
import tempfile

if __package__:
    from ..frame_rate.integer_fps_profiles import integer_mode_selected, video_rate_variant
else:
    from integer_fps_profiles import integer_mode_selected, video_rate_variant

VIDEO_LOG_RUNTIME = "/run/magicaction5-dlog"
LOG_CARRIER_FORMAT = bytes.fromhex("1006000000")
LOG_CARRIER = (61, LOG_CARRIER_FORMAT)
_LOG_CARRIER_FORMATS = (LOG_CARRIER_FORMAT, video_rate_variant(LOG_CARRIER_FORMAT, True))
STOCK_VIDEO_COLORS = (0, 60, 61, 63)


def read_video_color_selection(path):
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
    if len(video_format) != len(LOG_CARRIER_FORMAT):
        raise ValueError("Invalid saved video color")
    return profile, color, video_format.hex()


def save_video_color_selection(path, selection):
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


def select_video_color(camera, selection, config_dir):
    ready = os.path.join(VIDEO_LOG_RUNTIME, "ready")
    armed = os.path.join(VIDEO_LOG_RUNTIME, "armed")
    saved_path = os.path.join(config_dir, "dlog-selection.json")
    with open(ready) as f:
        pid = int(f.read().strip())
    if pid <= 1 or os.readlink(f"/proc/{pid}/exe") != "/usr/bin/qmmf-server":
        raise RuntimeError("D-Log recorder unavailable")
    before = camera.video_settings()
    previous = read_video_color_selection(armed)
    saved = read_video_color_selection(saved_path)
    integer = integer_mode_selected()
    active = previous is not None and before[0] == LOG_CARRIER[0] and before[1] in _LOG_CARRIER_FORMATS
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
        after = (LOG_CARRIER[0], video_rate_variant(LOG_CARRIER[1], integer))
        desired = (selection, *restore)
        if selection == "clog2" and not os.path.isfile(os.path.join(VIDEO_LOG_RUNTIME, "clog2-ready")):
            raise RuntimeError("C-Log2 recorder unavailable")
        # An unchanged carrier only updates the profile markers.
        if after != before:
            with open("/proc/meminfo") as memory:
                available = next((int(line.split()[1]) for line in memory if line.startswith("MemAvailable:")), 0)
            if available < 830_000:
                raise RuntimeError("可用内存不足，未切换录像色彩")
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
            save_video_color_selection(saved_path, desired)
            saved_changed = True
        if previous != desired:
            save_video_color_selection(armed, desired)
    except Exception:
        try:
            if saved_changed:
                save_video_color_selection(saved_path, saved)
        finally:
            if after != before:
                camera.set_video_settings(*before)
        raise
