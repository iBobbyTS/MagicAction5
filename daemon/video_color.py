"""Select and restore the custom recording color via the stock video settings."""
import json
import os
import tempfile

DLOG_RUN = "/run/magiclapse-dlog"
DLOG_FORMAT = bytes.fromhex("1006000000")
DLOG_SOURCE = (61, DLOG_FORMAT)
STOCK_VIDEO_COLORS = (0, 60, 61, 63)


def read_dlog_selection(path):
    try:
        with open(path) as f:
            color, format_hex = json.load(f)
    except FileNotFoundError:
        return None
    if type(color) is not int or color not in STOCK_VIDEO_COLORS or not isinstance(format_hex, str):
        raise ValueError("Invalid saved D-Log selection")
    video_format = bytes.fromhex(format_hex)
    if len(video_format) != len(DLOG_FORMAT):
        raise ValueError("Invalid saved D-Log selection")
    return color, video_format.hex()


def save_dlog_selection(path, selection):
    with tempfile.NamedTemporaryFile(mode="w", dir=os.path.dirname(path), delete=False) as f:
        staged = f.name
        try:
            json.dump(selection, f)
            f.flush()
            os.fsync(f.fileno())
            os.replace(staged, path)
        finally:
            if os.path.exists(staged):
                os.unlink(staged)


def clear_dlog_selection(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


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
    active = previous is not None and before == DLOG_SOURCE
    if selection == "toggle":  # 已安装旧版 GUI 仍可使用
        selection = str(previous[0]) if active else "on"
    if selection not in ("on", "restore"):
        color = int(selection)
        if color not in STOCK_VIDEO_COLORS:
            raise ValueError("unsupported stock video color")
        restore_format = bytes.fromhex(previous[1]) if active else before[1]
        try:
            camera.set_video_settings(color, restore_format)
            clear_dlog_selection(saved_path)
            clear_dlog_selection(armed)
        except Exception:
            camera.set_video_settings(*before)
            raise
        return
    if active:
        if saved != previous:
            save_dlog_selection(saved_path, previous)
        return
    if selection == "restore" and saved is None:
        return
    with open("/proc/meminfo") as memory:
        available = next((int(line.split()[1]) for line in memory if line.startswith("MemAvailable:")), 0)
    if available < 850_000:
        raise RuntimeError("可用内存不足，未启用 D-Log")
    restore = saved if selection == "restore" else (before[0], before[1].hex())
    try:
        clear_dlog_selection(armed)
        if before != DLOG_SOURCE:
            camera.set_video_settings(*DLOG_SOURCE)
        save_dlog_selection(armed, restore)
        if saved != restore:
            save_dlog_selection(saved_path, restore)
    except Exception:
        clear_dlog_selection(armed)
        camera.set_video_settings(*before)
        if previous is not None:
            save_dlog_selection(armed, previous)
        raise
