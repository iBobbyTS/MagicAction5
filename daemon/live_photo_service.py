"""Publish a completed Live Photo pair without touching the stock still."""
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import tempfile
import time

if __package__:
    from .live_photo_pair import pair_live_photo
    from .photo_bracket import media_folders
else:
    from live_photo_pair import pair_live_photo
    from photo_bracket import media_folders

RUNTIME = Path("/run/magiclapse-photo")
ENABLE = RUNTIME / "live.enabled"
LOADED = RUNTIME / "live.pid"
WARM = RUNTIME / "live.warm"
ACTIVE = RUNTIME / "live.encoder"
READY = RUNTIME / "live.frames"
MUX = Path("/data/magiclapse/magiclapse-live-mux")
HEADER = struct.Struct("<8sQQQQQ")
LIMIT = 6 * 1024 * 1024
STOCK_NAME = re.compile(r"DJI_[0-9]{14}_[0-9]+(?:_[A-Z0-9]+)*\.JPG")

def live_photo_ready():
    try:
        pid = int(LOADED.read_text())
        return (pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/dji_camera3"
                and MUX.is_file())
    except (OSError, ValueError):
        return False


def enable_live_photo(enable):
    if enable:
        if not live_photo_ready():
            raise RuntimeError("Live Photo 组件尚未就绪")
        fd = os.open(ENABLE, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        os.close(fd)
    else:
        ENABLE.unlink(missing_ok=True)
        WARM.unlink(missing_ok=True)


def wait_live_photo_drained():
    deadline = time.monotonic() + 3
    while ACTIVE.exists():
        if time.monotonic() >= deadline:
            raise RuntimeError("Live Photo 编码器尚未释放")
        time.sleep(0.05)


def selected_still(wall_ns):
    start = wall_ns - 1_000_000_000
    end = wall_ns + 6_000_000_000
    matches = []
    for folder in media_folders():
        if folder.name == "DCIM":
            continue
        with os.scandir(folder) as listing:
            for entry in listing:
                if not STOCK_NAME.fullmatch(entry.name):
                    continue
                try:
                    info = entry.stat(follow_symlinks=False)
                except FileNotFoundError:
                    continue
                if stat.S_ISREG(info.st_mode) and start <= info.st_mtime_ns <= end:
                    matches.append(Path(entry.path))
                    if len(matches) > 1:
                        raise ValueError("有多张照片符合快门时间，已保留原片")
    if not matches:
        raise FileNotFoundError("对应的原厂照片尚未写入")
    return matches[0]


def _spool_header(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as source:
        info = os.fstat(source.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or not HEADER.size < info.st_size <= LIMIT:
            raise ValueError("Live Photo 缓冲文件无效")
        marker, decode, start, end, still, wall = HEADER.unpack(source.read(HEADER.size))
    if marker != b"MLLIVE1\x00" or not 0 <= still < end - start == 3_000_000_000 or not decode <= start:
        raise ValueError("Live Photo 时间窗口无效")
    return still, start-decode, wall


def publish_live_photo(spool=READY):
    still, visible_start, wall = _spool_header(spool)
    until = time.monotonic() + 4
    while True:
        try:
            source = selected_still(wall)
            break
        except FileNotFoundError:
            if time.monotonic() >= until:
                raise
            time.sleep(0.15)
    container = source.parent / "Live"
    container.mkdir(exist_ok=True)
    if container.is_symlink() or not container.is_dir():
        raise ValueError("Live Photo 输出目录无效")
    label = source.stem
    result = container / label
    if result.exists() or result.is_symlink():
        raise FileExistsError(result)
    with tempfile.TemporaryDirectory(prefix=".ml-", dir=container) as temporary:
        scratch = Path(temporary)
        movie = scratch / "source.mov"
        completed = subprocess.run([str(MUX), str(spool), str(movie)], check=True,
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   text=True, timeout=15)
        if [int(value) for value in completed.stdout.split()] != [still, visible_start, wall]:
            raise ValueError("Live Photo 封装时间戳不一致")
        pair = scratch / "pair"
        pair.mkdir()
        pair_live_photo(source, movie, still, pair / (label + ".JPG"), pair / (label + ".MOV"),
                        visible_start_ns=visible_start, visible_duration_ns=3_000_000_000)
        # A directory rename publishes both files in the same filesystem step.
        if result.exists() or result.is_symlink():
            raise FileExistsError(result)
        pair.rename(result)
    return result


def watch_live_photos(log):
    while True:
        if READY.exists():
            try:
                if ENABLE.is_file():
                    paired = publish_live_photo()
                    log(f"live photo {paired.name}")
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError, struct.error) as error:
                log(f"live photo stopped: {error}")
            finally:
                READY.unlink(missing_ok=True)
        time.sleep(0.2)
