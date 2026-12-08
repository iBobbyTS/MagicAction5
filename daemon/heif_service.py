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
import uuid
from contextlib import nullcontext

if __package__:
    from .camera_control import Camera, picture_geometry
    from .live_photo_service import (HEIC_ENCODING, HEIC_READY, STOCK_NAME, VISIBLE_NS,
                                     pause_for_heic, spool_header, stage_live_photo)
    from .live_photo_pair import write_paired_movie
    from .photo_bracket import ShotFiles, rebuild_photo_preview
else:
    from camera_control import Camera, picture_geometry
    from live_photo_service import (HEIC_ENCODING, HEIC_READY, STOCK_NAME, VISIBLE_NS,
                                    pause_for_heic, spool_header, stage_live_photo)
    from live_photo_pair import write_paired_movie
    from photo_bracket import ShotFiles, rebuild_photo_preview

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
DISK_TICKET = struct.Struct("<8sQQQQ")
DISK_MAGIC = b"MLDISK02"
DIMENSIONS = {(3, 0): (3648, 2736), (3, 1): (4000, 2256),
              (4, 0): (7296, 5472), (4, 1): (8000, 4512)}
DISK_DIMENSIONS = {width * height * 3 // 2: (width, height) for width, height in DIMENSIONS.values()}
DISK_CAPACITY = max(DISK_DIMENSIONS)
PACK_BYTES = 8 * 1024 * 1024
PACK_BLOCK = 256 * 1024
ENCODE_MEMORY = 800_000
DISK_CAPTURE_MEMORY = 875_000
# A large stock still can use about 315 MiB before HEIC encoding starts.
LARGE_RECOVERY_MEMORY = 975_000
LIVE_RECEIPT = struct.Struct("<Q")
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
    return STAMP.exists() or HEIC_ENCODING.exists()


def disk_mount_id(fd):
    with open(f"/proc/self/fdinfo/{fd}", encoding="ascii") as handle:
        for line in handle:
            if line.startswith("mnt_id:"):
                return int(line.split()[1])
    raise ValueError("HEIC 无法确认照片存储挂载")


def disk_frame_stat(ticket, *, directory=None, fd=None):
    if len(ticket) != DISK_TICKET.size:
        raise ValueError("HEIC 磁盘暂存票据无效")
    magic, device, inode, size, mount = DISK_TICKET.unpack(ticket)
    if magic != DISK_MAGIC or not mount:
        raise ValueError("HEIC 磁盘暂存票据无效")
    owned = fd is None
    if owned:
        name = DISK_FRAME if directory is None else DISK_FRAME.name
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK, dir_fd=directory)
    try:
        info = os.fstat(fd)
        if (not stat.S_ISREG(info.st_mode) or (info.st_dev, info.st_ino) != (device, inode) or
                disk_mount_id(fd) != mount):
            raise ValueError("HEIC 磁盘暂存已改变")
        return info, size
    finally:
        if owned:
            os.close(fd)


def clear_native_heif_shot(keep_ticket=False):
    for path in (SLOT, REQUEST, READY):
        try:
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
            break
        except FileNotFoundError:
            continue
    else:
        REJECT.unlink(missing_ok=True)
        if not keep_ticket:
            HEIC_READY.unlink(missing_ok=True)
            STAMP.unlink(missing_ok=True)
        return True
    try:
        if _flock(fd, 2 | 4):
            return False
        if os.fstat(fd).st_size == DISK_TICKET.size:
            try:
                media = os.open(DISK_FRAME.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    disk_frame_stat(os.read(fd, DISK_TICKET.size), directory=media)
                    os.unlink(DISK_FRAME.name, dir_fd=media)
                finally:
                    os.close(media)
            except (OSError, ValueError):
                # A detached or read-only mount may still have the scratch
                # file. Drop the /run ticket so the next mount can reclaim it.
                pass
        for path in (REQUEST, READY, SLOT, REJECT):
            path.unlink(missing_ok=True)
        if not keep_ticket:
            HEIC_READY.unlink(missing_ok=True)
            STAMP.unlink(missing_ok=True)
        return True
    finally:
        os.close(fd)


def disable_native_heif():
    ENABLED.unlink(missing_ok=True)
    if not STAMP.exists():
        clear_native_heif_shot()


def arm_native_heif(size, storage, *, live=False):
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
    elif live:
        raise RuntimeError("HEIC Live Photo 的磁盘暂存尚未就绪")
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
    fd = os.open(ENABLED, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "r", encoding="ascii") as source:
        info = os.fstat(source.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                stat.S_IMODE(info.st_mode) != 0o600 or not 0 < info.st_size <= 64):
            raise ValueError("HEIC 照片设置无效")
        width, height, packed, storage = (int(x) for x in source.read(65).split())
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
        rebuild_photo_preview(camera, original, storage)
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


def recover_disk_capture_memory(mode, dimensions, log, *, pause_live=False):
    if mode[2] != 2 or not STAMP.exists() or not ENABLED.exists() or native_capture_mode() != mode:
        return
    large = dimensions[0] > 4000
    minimum = LARGE_RECOVERY_MEMORY if large else DISK_CAPTURE_MEMORY
    available = memory_available()
    if available >= minimum:
        return
    volume = DISK_FRAME.parent.parent
    if volume.stat().st_dev == volume.parent.stat().st_dev:
        return
    with pause_for_heic() if pause_live else nullcontext():
        release_native_photo_memory(dimensions, mode[3])
        label = "L 档拍后回收" if large else "恢复下次拍摄内存"
        log(f"HEIC native: {label} {available} → {memory_available()} KiB")


def finish_native_heif_shot(mode, dimensions, log, *, pause_live=False):
    # Free the disk slot and keep the shutter ticket until the idle graph is
    # ready. Neither another shutter nor a HEIC format switch may take it yet.
    if not clear_native_heif_shot(keep_ticket=True):
        return False
    try:
        recover_disk_capture_memory(mode, dimensions, log, pause_live=pause_live)
    except (OSError, RuntimeError, ValueError) as exc:
        log(f"HEIC 缓冲恢复: {exc}")
    finally:
        clear_native_heif_shot()
    return True


def reserve_native_frame(width, height, packed):
    if STAMP.exists():
        return
    if SLOT.exists() and (packed != 2 or not retire_stale_disk_slot()):
        return
    available = memory_available()
    length = PACK_BYTES if packed == 1 else width * height * 3 // 2
    if packed == 2:
        # The disk reservation does not allocate a second frame in RAM.
        if available >= DISK_CAPTURE_MEMORY:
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


def retire_stale_disk_slot():
    try:
        fd = os.open(SLOT, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as ticket:
            info, capacity = disk_frame_stat(ticket.read(DISK_TICKET.size + 1))
            if capacity == DISK_CAPACITY and info.st_size == ((capacity + 4095) & ~4095):
                return False
    except (FileNotFoundError, ValueError):
        pass
    # The producer also acquires STAMP before linking SLOT into a request.
    # Recovery may proceed only if no shutter has already acquired it.
    try:
        guard = os.open(STAMP, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    except FileExistsError:
        return False
    try:
        return clear_native_heif_shot(keep_ticket=True)
    finally:
        STAMP.unlink(missing_ok=True)
        os.close(guard)


def reserve_disk_frame(length):
    folder = DISK_FRAME.parent
    volume = folder.parent
    directory_flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    root = os.open(volume, directory_flags)
    try:
        if os.fstat(root).st_dev == volume.parent.stat().st_dev:
            return  # The internal media is detached while USB owns it.
        try:
            os.mkdir(folder.name, mode=0o700, dir_fd=root)
        except FileExistsError:
            pass
        media = os.open(folder.name, directory_flags, dir_fd=root)
    finally:
        os.close(root)
    try:
        flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC
        name = DISK_FRAME.name
        try:
            fd = os.open(name, flags, 0o600, dir_fd=media)
        except FileExistsError:
            # USB mass storage can remove the /run ticket before the old mount
            # returns. Without a ticket no capture can acquire this reservation.
            if any(path.exists() for path in (SLOT, STAMP, REQUEST, READY)):
                return
            orphan = os.stat(name, dir_fd=media, follow_symlinks=False)
            if (not stat.S_ISREG(orphan.st_mode) or orphan.st_uid != os.geteuid()
                    or orphan.st_size > ((DISK_CAPACITY + 4095) & ~4095)):
                raise ValueError("HEIC 磁盘暂存文件无效")
            # Give any late write on the detached mount its old inode.
            os.unlink(name, dir_fd=media)
            fd = os.open(name, flags, 0o600, dir_fd=media)
        published = False
        try:
            os.posix_fallocate(fd, 0, (length + 4095) & ~4095)
            os.fsync(fd)
            info = os.fstat(fd)
            ticket = DISK_TICKET.pack(DISK_MAGIC, info.st_dev, info.st_ino, length, disk_mount_id(fd))
            disk_frame_stat(ticket)
            marker, temporary = tempfile.mkstemp(dir=SLOT.parent)
            try:
                with os.fdopen(marker, "wb") as stream:
                    stream.write(ticket)
                if ENABLED.exists() and not STAMP.exists():
                    os.link(temporary, SLOT)
                    published = True
            finally:
                Path(temporary).unlink(missing_ok=True)
        finally:
            os.close(fd)
            if not published:
                try:
                    os.unlink(name, dir_fd=media)
                except FileNotFoundError:
                    pass
    finally:
        os.close(media)


def encode_native_still(frame, source, dimensions, *, identifier=None, paired_still=None):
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
            arguments = [sys.executable, "-I", "-B", str(WORKER), f"nv12-fd:{raw}",
                         str(stage), str(PACKER), str(width), str(height), f"exif-fd:{reference}"]
            if identifier is not None:
                arguments.append(identifier)
            result = subprocess.run(arguments,
                                    pass_fds=(raw, reference), timeout=20, stdin=subprocess.DEVNULL,
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if result.returncode:
                lines = result.stderr.splitlines()
                raise RuntimeError(lines[-1] if lines else f"HEIC encoder exited {result.returncode}")
            if "exif-verified" not in result.stdout.splitlines():
                raise ValueError("HEIC EXIF 未通过写入校验")
            with stage.open("rb") as stream:
                if stream.read(12)[4:12] not in (b"ftypheic", b"ftypmif1"):
                    raise ValueError("硬件编码未生成有效 HEIC")
                os.fsync(stream.fileno())
            if paired_still is not None:
                shutil.copyfile(stage, paired_still)
                with paired_still.open("rb") as paired:
                    os.fsync(paired.fileno())
            folder = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            try:
                if output.exists() or output.is_symlink():
                    raise FileExistsError(output)
                os.rename(stage, output.name, dst_dir_fd=folder)
                os.fsync(folder)
                current = os.stat(source.name, dir_fd=folder, follow_symlinks=False)
                if (not os.path.samestat(original, current) or original.st_size != current.st_size
                        or original.st_mtime_ns != current.st_mtime_ns
                        or original.st_ctime_ns != current.st_ctime_ns):
                    raise RuntimeError("HEIC 写入期间原厂 JPEG 已改变")
                os.unlink(source.name, dir_fd=folder)
                os.fsync(folder)
            finally:
                os.close(folder)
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
                ticket = native.read(DISK_TICKET.size)
                disk = os.open(DISK_FRAME, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    info, size = disk_frame_stat(ticket, fd=disk)
                    if (size != expected or info.st_size < ((size + 4095) & ~4095)
                            or info.st_size > ((DISK_CAPACITY + 4095) & ~4095)):
                        raise ValueError("HEIC 磁盘暂存大小无效")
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


def live_shutter():
    with STAMP.open("rb") as receipt:
        started = os.fstat(receipt.fileno()).st_mtime_ns
        record = receipt.read(LIVE_RECEIPT.size + 1)
    if not record:
        return started, None
    if len(record) != LIVE_RECEIPT.size:
        raise ValueError("HEIC Live Photo 快门回执无效")
    wall, = LIVE_RECEIPT.unpack(record)
    return started, wall


def wait_for_live_spool(wall):
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        try:
            timing = spool_header(HEIC_READY)
        except FileNotFoundError:
            time.sleep(0.05)
            continue
        if timing[2] == wall:
            return timing
        HEIC_READY.unlink(missing_ok=True)
    return None


def encode_live_heic(frame, source, dimensions, timing):
    identifier = str(uuid.uuid4()).upper()
    with stage_live_photo(source, HEIC_READY, timing) as (pair, movie):
        write_paired_movie(movie, pair / (source.stem + ".MOV"), identifier, *timing[:2], VISIBLE_NS)
        destination = encode_native_still(frame, source, dimensions, identifier=identifier,
                                          paired_still=pair / (source.stem + ".HEIC"))
    return destination


def watch_native_heif(log):
    last_error = None
    while True:
        if not ENABLED.exists():
            last_error = None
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
                    started, live_wall = live_shutter()
                    closed = {path for path, saved in recent.items() if started <= saved}
                    shots = [path for path in closed if path.suffix == ".JPG"]
                    complete = (len(shots) == 1 and
                                (storage == 1 or shots[0].with_suffix(".DNG") in closed))
                    if READY.exists() and complete:
                        live_timing = wait_for_live_spool(live_wall) if live_wall is not None else None
                        if live_wall is not None and live_timing is None:
                            log("HEIC Live Photo: 动态缓冲未完成，保存 HEIC 静帧")
                        captured_dimensions = disk_capture_dimensions() if packed == 2 else dimensions
                        with pause_for_heic() if live_wall is not None else nullcontext():
                            try:
                                directory, frame = stage_native_frame(shots[0], captured_dimensions, packed)
                                with directory:
                                    wait_for_native_encoder(captured_dimensions, storage, log)
                                    if live_timing is None:
                                        destination = encode_native_still(frame, shots[0], captured_dimensions)
                                    else:
                                        destination = encode_live_heic(frame, shots[0], captured_dimensions, live_timing)
                                label = "HEIC Live Photo" if live_timing else "HEIC native"
                                log(f"{label} {destination.name} (暂存={packed})")
                            finally:
                                finish_native_heif_shot(mode, captured_dimensions, log)
                            recent.clear()
                    elif (REJECT.exists() and complete) or len(shots) > 1 or now - started > 20_000_000_000:
                        captured, requested = READY.exists(), REQUEST.exists()
                        reason = REJECT.read_text().strip() if REJECT.exists() else ""
                        if complete:
                            released = finish_native_heif_shot(mode, dimensions, log, pause_live=live_wall is not None)
                        else:
                            released = clear_native_heif_shot()
                        if released:
                            recent.clear()
                            log(f"HEIC native: 保留原厂照片 (提交={int(requested)}, 未压缩帧={int(captured)}, JPEG={len(shots)}, 原因={reason or '收尾超时'})")
                elif ENABLED.exists():
                    if not STAMP.exists():
                        HEIC_READY.unlink(missing_ok=True)
                    reserve_native_frame(*mode[:3])
                last_error = None
                time.sleep(0.08)
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
            error = str(exc)
            if error != last_error:
                log(f"HEIC native: {error}")
                last_error = error
            clear_native_heif_shot()
            time.sleep(0.25)
        finally:
            if files is not None:
                files.close()
