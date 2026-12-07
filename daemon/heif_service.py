"""Write HEIC from an owned pre-JPEG frame, outside the camera callback."""
import ctypes
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time

if __package__:
    from .camera_control import Camera, picture_geometry, with_picture_geometry
    from .live_photo_service import STOCK_NAME
    from .photo_bracket import ACTIVE_MEMORY, MEDIUM_MEMORY, ShotFiles, health, settle
else:
    from camera_control import Camera, picture_geometry, with_picture_geometry
    from live_photo_service import STOCK_NAME
    from photo_bracket import ACTIVE_MEMORY, MEDIUM_MEMORY, ShotFiles, health, settle

WORKER = Path("/data/magiclapse/heif_grid.py")
PACKER = Path("/data/magiclapse/libmagiclapse_heif.so")
NATIVE = Path("/run/magiclapse-native-heif")
NATIVE_ENABLE = Path("/data/magiclapse/native-heif.enabled")
SLOT = NATIVE / "slot.nv12"
ENABLED = NATIVE / "enabled"
REQUEST = NATIVE / "request.nv12"
READY = NATIVE / "ready.nv12"
STAMP = NATIVE / "shutter"
REJECT = NATIVE / "reject"
DISK_FRAME = Path("/mnt/media_rw/emulated/.ml-native-snapshot/frame.nv12")
DISK_TICKET = struct.Struct("<8sQQQ")
DIMENSIONS = {(3, 0): (3648, 2736), (3, 1): (4000, 2256),
              (4, 0): (7296, 5472), (4, 1): (8000, 4512)}
DISK_DIMENSIONS = {width * height * 3 // 2: (width, height) for width, height in DIMENSIONS.values()}
DISK_CAPACITY = max(DISK_DIMENSIONS)
PACK_BYTES = 8 * 1024 * 1024
PACK_BLOCK = 256 * 1024
ENCODE_MEMORY = 800_000
_flock = ctypes.CDLL(None, use_errno=True).flock
_flock.argtypes = [ctypes.c_int, ctypes.c_int]
_flock.restype = ctypes.c_int


def heif_ready():
    return all(path.is_file() and not path.is_symlink() for path in (WORKER, PACKER))


def native_heif_ready():
    try:
        flag = NATIVE_ENABLE.lstat()
        if not stat.S_ISREG(flag.st_mode) or flag.st_uid or (flag.st_mode & 0o777) != 0o600 or flag.st_size:
            return False
        pid = int((NATIVE / "producer.pid").read_text())
        return pid > 1 and os.readlink(f"/proc/{pid}/exe") == "/usr/bin/qmmf-server" and heif_ready()
    except (OSError, ValueError):
        return False


def native_heif_busy():
    return STAMP.exists()


def disk_frame_stat(ticket):
    if len(ticket) != DISK_TICKET.size:
        raise ValueError("HEIC 磁盘暂存票据无效")
    magic, device, inode, size = DISK_TICKET.unpack(ticket)
    info = DISK_FRAME.lstat()
    if (magic != b"MLDISK01" or not stat.S_ISREG(info.st_mode) or
            (info.st_dev, info.st_ino) != (device, inode)):
        raise ValueError("HEIC 磁盘暂存已改变")
    return info, size


def clear_native_heif_shot(keep_ticket=False):
    if not STAMP.exists() and not SLOT.exists():
        return True
    try:
        fd = os.open(SLOT, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except FileNotFoundError:
        if not keep_ticket:
            STAMP.unlink(missing_ok=True)
        return True
    try:
        if _flock(fd, 2 | 4):
            return False
        if os.fstat(fd).st_size == DISK_TICKET.size:
            try:
                disk_frame_stat(os.read(fd, DISK_TICKET.size))
                DISK_FRAME.unlink()
            except (FileNotFoundError, ValueError):
                pass
        for path in (REQUEST, READY, SLOT, REJECT):
            path.unlink(missing_ok=True)
        if not keep_ticket:
            STAMP.unlink(missing_ok=True)
        return True
    finally:
        os.close(fd)


def disable_native_heif():
    ENABLED.unlink(missing_ok=True)
    if not STAMP.exists():
        clear_native_heif_shot()


def arm_native_heif(size, storage):
    if not native_heif_ready():
        raise RuntimeError("HEIC 未压缩取帧模块未就绪")
    if STAMP.exists():
        raise RuntimeError("上一张 HEIC 尚未写完")
    dimensions = DIMENSIONS.get(picture_geometry(size))
    if not dimensions:
        raise RuntimeError("HEIC 不支持当前照片比例")
    width, height = dimensions
    packed = 0
    producer = (NATIVE / "producer.pid").read_text()

    def ready(capability):
        try:
            return (NATIVE / capability).read_text() == producer
        except FileNotFoundError:
            return False

    if ready("disk.pid"):
        packed = 2
    elif width > 4000:
        raise RuntimeError("当前尺寸的 HEIC 暂存尚未就绪")
    elif storage == 2 and (width, height) == (3648, 2736):
        if not ready("pack.pid"):
            raise RuntimeError("当前尺寸的 HEIC 暂存尚未就绪")
        packed = 1
    if not clear_native_heif_shot():
        raise RuntimeError("HEIC 缓冲尚未释放")
    fd, staged = tempfile.mkstemp(dir=NATIVE)
    try:
        with os.fdopen(fd, "w") as stream:
            stream.write(f"{width} {height} {packed} {storage}\n")
        os.replace(staged, ENABLED)
    finally:
        Path(staged).unlink(missing_ok=True)


def native_capture_mode():
    width, height, packed, storage = (int(x) for x in ENABLED.read_text().split())
    if (width, height) not in DIMENSIONS.values() or packed not in (0, 1, 2) or storage not in (1, 2):
        raise ValueError("HEIC 照片大小无效")
    return width, height, packed, storage


def memory_available():
    with open("/proc/meminfo") as stream:
        return next(int(row.split()[1]) for row in stream if row.startswith("MemAvailable:"))


def release_native_photo_memory(dimensions, storage):
    camera = Camera()
    try:
        if not camera.connect():
            raise RuntimeError("无法连接相机以释放拍照缓冲")
        deadline = time.monotonic() + 2
        while not camera.photo_idle():
            if camera.profile() != 5 or time.monotonic() >= deadline:
                raise RuntimeError("相机尚未完成本次拍照")
            time.sleep(0.1)
        original = camera.picture_format()
        geometry = picture_geometry(original)
        if DIMENSIONS.get(geometry) != dimensions or camera.picture_storage_format() != storage:
            raise RuntimeError("照片格式已变更")
        size, aspect = geometry
        # Rebuild the preview without allocating an L graph to finish an M photo.
        health(ACTIVE_MEMORY)
        alternate = (with_picture_geometry(original, 3, 1 - aspect) if size == 3 else
                     with_picture_geometry(original, 3, aspect))
        try:
            settle(camera, camera.picture_format, camera.set_picture_format, alternate)
        finally:
            if camera.photo_idle() and camera.picture_format() == alternate:
                deadline = time.monotonic() + 3
                while memory_available() < MEDIUM_MEMORY and time.monotonic() < deadline:
                    time.sleep(0.1)
                health(MEDIUM_MEMORY)
                settle(camera, camera.picture_format, camera.set_picture_format, original)
        if not camera.photo_idle() or camera.picture_format() != original:
            raise RuntimeError("相机没有恢复原拍摄尺寸")
        if camera.picture_storage_format() != storage:
            raise RuntimeError("照片格式已变更")
    finally:
        camera.close()


def wait_for_native_encoder(dimensions, storage, log):
    deadline = time.monotonic() + 0.8
    while memory_available() < ENCODE_MEMORY and time.monotonic() < deadline:
        time.sleep(0.08)
    available = memory_available()
    if available < ENCODE_MEMORY:
        release_native_photo_memory(dimensions, storage)
        log(f"HEIC native: 重建拍照流，内存 {available} → {memory_available()} KiB")
    deadline = time.monotonic() + 6
    while memory_available() < ENCODE_MEMORY:
        if time.monotonic() >= deadline:
            raise RuntimeError("相机没有归还 HEIC 编码所需内存")
        time.sleep(0.15)


def reserve_native_frame(width, height, packed):
    if SLOT.exists() or STAMP.exists():
        return
    available = memory_available()
    length = PACK_BYTES if packed == 1 else width * height * 3 // 2
    if packed == 2:
        # The disk reservation does not allocate a second frame in RAM.
        if available >= 875000:
            reserve_disk_frame(DISK_CAPACITY)
        return
    if available < max(900000, 875000 + (length + 1023) // 1024):
        return
    fd = os.open(SLOT.with_suffix(".tmp"), os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        with os.fdopen(fd, "wb") as stream:
            block = bytes(256 * 1024)
            while length:
                chunk = min(length, len(block))
                if stream.write(block[:chunk]) != chunk:
                    raise OSError("short HEIC frame reservation")
                length -= chunk
        if ENABLED.exists() and not STAMP.exists():
            os.link(SLOT.with_suffix(".tmp"), SLOT)
    finally:
        SLOT.with_suffix(".tmp").unlink(missing_ok=True)


def reserve_disk_frame(length):
    folder = DISK_FRAME.parent
    folder.mkdir(mode=0o700, exist_ok=True)
    if folder.is_symlink() or not folder.is_dir():
        raise ValueError("HEIC 磁盘暂存目录无效")
    fd = os.open(DISK_FRAME, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    temporary = SLOT.with_suffix(".tmp")
    published = False
    try:
        os.posix_fallocate(fd, 0, (length + 4095) & ~4095)
        os.fsync(fd)
        info = os.fstat(fd)
        marker = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        with os.fdopen(marker, "wb") as stream:
            stream.write(DISK_TICKET.pack(b"MLDISK01", info.st_dev, info.st_ino, length))
        if ENABLED.exists() and not STAMP.exists():
            os.link(temporary, SLOT)
            published = True
    finally:
        os.close(fd)
        temporary.unlink(missing_ok=True)
        if not published:
            DISK_FRAME.unlink(missing_ok=True)


def encode_native_still(frame, source, dimensions):
    width, height = dimensions
    raw = os.open(frame, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    reference = -1
    try:
        info = os.fstat(raw)
        if not stat.S_ISREG(info.st_mode) or info.st_size != width * height * 3 // 2:
            raise ValueError("HEIC 的 NV12 帧与当前照片尺寸不符")
        output = source.with_suffix(".HEIC")
        if output.exists() or output.is_symlink():
            raise FileExistsError(output)
        reference = os.open(source, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        original = os.fstat(reference)
        if not stat.S_ISREG(original.st_mode) or not original.st_size:
            raise ValueError("原厂照片尚未写完")
        with tempfile.TemporaryDirectory(prefix=".ml-heic-", dir=output.parent) as directory:
            stage = Path(directory) / "still.HEIC"
            if memory_available() < ENCODE_MEMORY:
                raise RuntimeError("相机尚未归还 HEIC 编码所需内存")
            result = subprocess.run([sys.executable, "-I", "-B", str(WORKER), f"nv12-fd:{raw}",
                                     str(stage), str(PACKER), str(width), str(height), f"exif-fd:{reference}"],
                                    pass_fds=(raw, reference), timeout=20, stdin=subprocess.DEVNULL,
                                    stderr=subprocess.PIPE, text=True)
            if result.returncode:
                lines = result.stderr.splitlines()
                raise RuntimeError(lines[-1] if lines else f"HEIC encoder exited {result.returncode}")
            with stage.open("rb") as stream:
                if stream.read(12)[4:12] not in (b"ftypheic", b"ftypmif1"):
                    raise ValueError("硬件编码未生成有效 HEIC")
            if output.exists() or output.is_symlink():
                raise FileExistsError(output)
            stage.rename(output)
        # Keep the factory carrier recoverable while in-camera playback is
        # being verified. HEIC is the primary file in the capture folder.
        carrier = source.parent / ".ml-heic-carriers"
        carrier.mkdir(exist_ok=True)
        if carrier.is_symlink() or not carrier.is_dir():
            raise ValueError("HEIC 原厂预览备份目录无效")
        archive = carrier / source.name
        if archive.exists() or archive.is_symlink():
            raise FileExistsError(archive)
        current = source.lstat()
        if (not os.path.samestat(original, current) or original.st_size != current.st_size
                or original.st_mtime_ns != current.st_mtime_ns):
            raise RuntimeError("照片索引写入期间原厂 JPEG 已改变")
        source.rename(archive)
        return output
    finally:
        if reference >= 0:
            os.close(reference)
        os.close(raw)


def unpack_native_frame(native, destination, expected):
    decoder = ctypes.CDLL("libzstd.so.1").ZSTD_decompress
    decoder.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    decoder.restype = ctypes.c_size_t
    pixels = ctypes.create_string_buffer(PACK_BLOCK)
    if native.read(4) != b"MLZ1":
        raise ValueError("HEIC 无损暂存块未完成")
    while expected:
        header = native.read(8)
        if len(header) != 8:
            raise ValueError("HEIC 无损暂存块头不完整")
        count, length = struct.unpack("<II", header)
        if not 0 < count <= min(PACK_BLOCK, expected) or not 0 < length <= PACK_BLOCK + 4096:
            raise ValueError("HEIC 无损暂存块尺寸无效")
        block = native.read(length)
        if len(block) != length or decoder(pixels, count, block, length) != count:
            raise ValueError("HEIC 无损暂存块无法还原")
        destination.write(memoryview(pixels)[:count])
        expected -= count


def stage_native_frame(source, dimensions, packed):
    directory = tempfile.TemporaryDirectory(
        prefix=".ml-heic-frame-", dir=DISK_FRAME.parent if packed == 2 else source.parent)
    try:
        frame = Path(directory.name) / "frame.nv12"
        fd = os.open(READY, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        with os.fdopen(fd, "rb") as native:
            info = os.fstat(native.fileno())
            expected = dimensions[0] * dimensions[1] * 3 // 2
            reservations = {0: expected, 1: PACK_BYTES, 2: DISK_TICKET.size}
            if not stat.S_ISREG(info.st_mode) or info.st_size != reservations[packed]:
                raise ValueError("HEIC 缓冲无效")
            if packed == 2:
                info, size = disk_frame_stat(native.read(DISK_TICKET.size))
                if (size != expected or info.st_size < ((size + 4095) & ~4095)
                        or info.st_size > ((DISK_CAPACITY + 4095) & ~4095)):
                    raise ValueError("HEIC 磁盘暂存大小无效")
                disk = os.open(DISK_FRAME, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    if not os.path.samestat(info, os.fstat(disk)):
                        raise ValueError("HEIC 磁盘暂存已改变")
                    os.ftruncate(disk, size)
                    DISK_FRAME.rename(frame)
                finally:
                    os.close(disk)
            else:
                with frame.open("xb") as destination:
                    if packed:
                        unpack_native_frame(native, destination, expected)
                    else:
                        shutil.copyfileobj(native, destination, length=256 * 1024)
                    destination.flush()
                    os.fsync(destination.fileno())
        if frame.stat().st_size != expected:
            raise ValueError("HEIC 缓冲写入不完整")
        if not clear_native_heif_shot(keep_ticket=True):
            raise RuntimeError("HEIC 缓冲仍由相机持有")
        return directory, frame
    except BaseException:
        directory.cleanup()
        raise


def disk_capture_dimensions():
    fd = os.open(READY, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    with os.fdopen(fd, "rb") as stream:
        _, size = disk_frame_stat(stream.read(DISK_TICKET.size))
    dimensions = DISK_DIMENSIONS.get(size)
    if dimensions is None:
        raise ValueError("HEIC 磁盘暂存照片尺寸不受支持")
    return dimensions


def watch_native_heif(log):
    while True:
        if not ENABLED.exists():
            time.sleep(0.15)
            continue
        files = None
        try:
            mode = native_capture_mode()
            dimensions, packed, storage = mode[:2], mode[2], mode[3]
            files = ShotFiles()
            recent = {}
            while ENABLED.exists() or STAMP.exists():
                if not STAMP.exists() and native_capture_mode() != mode:
                    break
                now = time.time_ns()
                for path in files.drain():
                    if STOCK_NAME.fullmatch(path.with_suffix(".JPG").name):
                        # DCF timestamps are assigned before the GStreamer request.
                        # The watched close event occurs after the shutter ticket.
                        recent[path] = time.time_ns()
                recent = {path: stamp for path, stamp in recent.items() if now - stamp < 30_000_000_000}
                if STAMP.exists():
                    started = STAMP.stat().st_mtime_ns
                    closed = {path for path, saved in recent.items() if started <= saved}
                    shots = [path for path in closed if path.suffix == ".JPG"]
                    complete = (len(shots) == 1 and
                                (storage == 1 or shots[0].with_suffix(".DNG") in closed))
                    if READY.exists() and complete:
                        captured_dimensions = disk_capture_dimensions() if packed == 2 else dimensions
                        directory, frame = stage_native_frame(shots[0], captured_dimensions, packed)
                        with directory:
                            # Once the frame is on the media device the reserved
                            # RAM can be reused by the encoder, or by the camera.
                            wait_for_native_encoder(captured_dimensions, storage, log)
                            destination = encode_native_still(frame, shots[0], captured_dimensions)
                        clear_native_heif_shot()
                        recent.clear()
                        log(f"HEIC native {destination.name} (暂存={packed})")
                    elif (REJECT.exists() and shots) or len(shots) > 1 or now - started > 20_000_000_000:
                        captured, requested = READY.exists(), REQUEST.exists()
                        reason = REJECT.read_text().strip() if REJECT.exists() else ""
                        if clear_native_heif_shot():
                            recent.clear()
                            log(f"HEIC native: 保留原厂照片 (提交={int(requested)}, 未压缩帧={int(captured)}, JPEG={len(shots)}, 原因={reason or '收尾超时'})")
                elif ENABLED.exists():
                    reserve_native_frame(*mode[:3])
                time.sleep(0.08)
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
            log(f"HEIC native: {exc}")
            clear_native_heif_shot()
            time.sleep(0.25)
        finally:
            if files is not None:
                files.close()
