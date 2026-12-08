"""Read the bounded camera spool and locate the discontinuities at the still."""
import os
import stat
import struct


HEADER = struct.Struct("<8sQQQQQ")
PACKET = struct.Struct("<QQII")
LIMIT = 6 * 1024 * 1024
VISIBLE_NS = 3_000_000_000
GAP_NS = 130_000_000
MAX_SHUTTER_GAP_NS = 2_500_000_000
TAIL_ANCHOR = 4


def read_spool(path, encoded=None):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as source:
        info = os.fstat(source.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                not HEADER.size < info.st_size <= LIMIT):
            raise ValueError("Live Photo 缓冲文件无效")
        marker, first, visible, end, still, wall = HEADER.unpack(source.read(HEADER.size))
        if (marker != b"MLLIVE1\0" or not first <= visible < end or
                not 0 <= still < end - visible == VISIBLE_NS):
            raise ValueError("Live Photo 时间窗口无效")
        frames = []
        next_pts = first
        while source.tell() < info.st_size:
            fields = source.read(PACKET.size)
            if len(fields) != PACKET.size:
                raise ValueError("Live Photo 帧头不完整")
            pts, duration, flags, size = PACKET.unpack(fields)
            tail = bool(flags & TAIL_ANCHOR)
            if (not 0 < size <= 1048576 or len(frames) >= 240 or source.tell() + size > info.st_size):
                raise ValueError("Live Photo 帧时间或大小无效")
            if tail:
                if (not frames or next_pts != end or duration or not end <= pts <= end + MAX_SHUTTER_GAP_NS
                        or source.tell() + size != info.st_size):
                    raise ValueError("Live Photo 尾部补帧锚点无效")
            elif pts != next_pts or not 0 < duration <= end - pts or (not frames and not flags & 1):
                raise ValueError("Live Photo 帧时间或大小无效")
            if encoded is not None:
                encoded.write(source.read(size))
            else:
                source.seek(size, os.SEEK_CUR)
            frames.append((pts - first, duration))
            next_pts += duration
        if next_pts != end or os.fstat(source.fileno()).st_size != info.st_size:
            raise ValueError("Live Photo 缓冲没有按时收尾")
    return still, visible - first, wall, frames


def shutter_gaps(frames, anchor):
    gaps = {i for i, (_, duration) in enumerate(frames) if duration >= GAP_NS}
    if len(frames) >= 2 and frames[-1][1] == 0:
        gaps.add(len(frames) - 2)
    if (len(gaps) > 2 or any(i == len(frames) - 1 or frames[i][0] > anchor + 450_000_000
                             or frames[i + 1][0] < anchor - 100_000_000 for i in gaps)
            or sum(frames[i + 1][0] - frames[i][0] for i in gaps) > MAX_SHUTTER_GAP_NS):
        raise ValueError("Live Photo 在快门补帧范围外断流")
    return gaps
