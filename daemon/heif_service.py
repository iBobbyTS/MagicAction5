"""Watch factory stills, then write optional HEIC companions off the camera path."""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import time

if __package__:
    from .live_photo_service import STOCK_NAME
    from .photo_bracket import ShotFiles
else:
    from live_photo_service import STOCK_NAME
    from photo_bracket import ShotFiles

WORKER = Path("/data/magiclapse/heif_grid.py")
PACKER = Path("/data/magiclapse/libmagiclapse_heif.so")


def heif_ready():
    return all(path.is_file() and not path.is_symlink() for path in (WORKER, PACKER))


def encode_companion(source):
    # Pin the completed JPEG inode before the existing RAW worker replaces its preview.
    fd = os.open(source, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    try:
        current = os.fstat(fd)
        if not stat.S_ISREG(current.st_mode) or not current.st_size:
            raise ValueError("no finalized JPEG for HEIC")
        destination = source.parent / "HEIC"
        destination.mkdir(exist_ok=True)
        if destination.is_symlink() or not destination.is_dir():
            raise ValueError("invalid HEIC output directory")
        output = destination / (source.stem + ".HEIC")
        if output.exists() or output.is_symlink():
            raise FileExistsError(output)
        with tempfile.TemporaryDirectory(prefix=".ml-", dir=destination) as local:
            staging = Path(local) / "companion.heic"
            result = subprocess.run([sys.executable, "-I", "-B", str(WORKER), f"jpeg-fd:{fd}",
                                     str(staging), str(PACKER)], pass_fds=(fd,), timeout=19,
                                    stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            if result.returncode:
                lines = result.stderr.splitlines()
                raise RuntimeError(lines[-1] if lines else f"HEIC encoder exited {result.returncode}")
            if output.exists() or output.is_symlink():
                raise FileExistsError(output)
            staging.rename(output)
        return output
    finally:
        os.close(fd)


def watch_heif_companions(enabled,log):
    while True:
        enabled.wait()
        files = None
        try:
            files = ShotFiles()
            while enabled.is_set():
                originals = [path for path in files.drain() if STOCK_NAME.fullmatch(path.name)]
                if len(originals)==1:
                    output = encode_companion(originals[0])
                    log(f"HEIC companion {output.name}")
                if not originals:
                    time.sleep(0.06)
        except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
            log(f"HEIC companion stopped: {exc}")
            time.sleep(0.25)
        finally:
            if files:
                files.close()
