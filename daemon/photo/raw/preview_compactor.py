#!/usr/bin/env python3
"""Opt-in Action 5 Pro post-save JPG compaction; leaves DNG and the native index intact."""
import argparse
from collections import namedtuple
from contextlib import contextmanager, nullcontext
import ctypes as C
import hashlib
import json
import os
from pathlib import Path
import re
import select
import stat
import struct
import sys
import secrets
import time

SOI, EOI = b'\xff\xd8', b'\xff\xd9'
MARKER = re.compile(rb'\xff+([^\xff])')


def require(ok, detail):
    if not ok:
        raise ValueError(detail)


def unpack(endian, fmt, data, at, limit):
    require(0 <= at <= limit - struct.calcsize(endian + fmt), 'field out of bounds')
    return struct.unpack_from(endian + fmt, data, at)


def tiff(data, base, limit):
    endian = {b'II': '<', b'MM': '>'}.get(data[base:base + 2])
    require(endian is not None, 'invalid TIFF byte order')
    magic, ifd = unpack(endian, 'HI', data, base + 2, limit)
    require(magic == 42 and ifd >= 8, 'invalid TIFF header')
    return endian, base + ifd


def entries(data, endian, at, limit):
    n, = unpack(endian, 'H', data, at, limit)
    require(0 < n <= 256 and at + 6 + 12 * n <= limit, 'invalid IFD size')
    result = {}
    for p in range(at + 2, at + 2 + 12 * n, 12):
        tag, kind, count = unpack(endian, 'HHI', data, p, limit)
        require(tag not in result, 'duplicate IFD tag')
        result[tag] = kind, count, p + 8
    return result


def jpeg_header(data):
    require(data.startswith(SOI), 'missing JPEG SOI')
    dims, components, mpf, apps = None, None, None, set()
    p = 2
    while p + 4 <= len(data) and p < 1024 * 1024:
        marker = data[p + 1]
        length = int.from_bytes(data[p + 2:p + 4], 'big')
        q = p + 2 + length
        require(data[p] == 255 and length >= 2 and q <= len(data), 'broken JPEG header')
        body = data[p + 4:q]
        if marker == 0xc0:
            require(dims is None and len(body) >= 6 and body[0] == 8, 'unsupported SOF')
            h, w, n = struct.unpack_from('>HHB', body, 1)
            require(w > 0 and h > 0, 'invalid JPEG dimensions')
            require(n == 3 and len(body) == 6 + 3 * n, 'unsupported JPEG components')
            components = set(body[6::3]); dims = (w, h)
        elif marker == 0xda:
            require(dims is not None and len(body) == 10 and body[0] == 3
                    and set(body[1:7:2]) == components and body[-3:] == b'\x00?\x00',
                    'not a full baseline scan')
            return q, dims, mpf, apps
        else:
            require(0xe0 <= marker <= 0xef or marker in (0xdb, 0xc4, 0xdd, 0xfe),
                    'unsupported JPEG marker')
            if marker == 0xe2 and body.startswith(b'MPF\0'):
                require(mpf is None, 'multiple MPF segments')
                mpf = (p + 8, q)
            for m, prefix in ((0xe1, b'Exif\0\0'), (0xe1, b'http://ns.adobe.com/xap/1.0/\0'),
                              (0xe7, b'DJI-DBG\0'), (0xe8, b'PADDING\0')):
                if marker == m and body.startswith(prefix):
                    apps.add(prefix)
        p = q
    raise ValueError('no bounded JPEG scan header')


def scan_end(data, start, limit):
    for match in MARKER.finditer(data, start, limit):
        code = match[1][0]
        if code == 0xd9:
            return match.end()
        require(code == 0 or 0xd0 <= code <= 0xd7, 'unsupported marker after JPEG SOS')
    raise ValueError('no complete JPEG EOI at the indexed location')


def jpg_layout(data):
    scan, _, mpf, apps = jpeg_header(data)
    require(mpf is not None and len(apps) == 4, 'not the observed DJI JPEG layout')
    base, limit = mpf
    endian, ifd = tiff(data, base, limit)
    tags = entries(data, endian, ifd, limit)
    require(0xb001 in tags and 0xb002 in tags, 'missing MPF index')
    t, n, p = tags[0xb001]
    require((t, n) == (4, 1) and unpack(endian, 'I', data, p, limit) == (2,), 'not two MPF images')
    t, n, p = tags[0xb002]
    require((t, n) == (7, 32), 'unexpected MPEntry type')
    entry = base + unpack(endian, 'I', data, p, limit)[0]
    attr, length, off, dep1, dep2, attr2, preview_len, preview_off, child1, child2 = unpack(
        endian, 'IIIHHIIIHH', data, entry, limit)
    require(entry >= ifd + 6 + 12 * len(tags) and (attr & 0xffffff) == 0x030000
            and (attr2 & 0xffffff) == 0x010001 and off == 0
            and (dep1, dep2, child1, child2) == (0, 2, 0, 0), 'unexpected MPF image entries')
    preview_at = base + preview_off
    require(scan + 2 <= length <= preview_at and preview_at + preview_len == len(data),
            'MPF sizes, offsets or file length disagree')
    eoi = scan_end(data, scan, length)
    require(not any(data[eoi:preview_at]), 'unexpected bytes between MPF images')
    preview = data[preview_at:]
    thumb_scan, _, thumb_mpf, _ = jpeg_header(preview)
    thumb_end = scan_end(preview, thumb_scan, len(preview))
    # The native writer can leave nonzero alignment padding after the secondary EOI.
    # Keep it as emitted; the DNG and stock SCR must independently match every byte.
    require(thumb_mpf is None and thumb_end > thumb_scan + 2
            and len(preview) % 4096 == 0 and len(preview) - thumb_end < 4096,
            'unsupported screennail JPEG')
    return scan, eoi, length, preview_at, preview, endian, base, entry


def dng_preview(f, size, expected_len):
    d = f.read(64 * 1024)
    endian, ifd = tiff(d, 0, len(d))

    def values(tags, tag, count=1):
        require(tag in tags, f'DNG tag {tag} missing')
        kind, n, val = tags[tag]
        require(n == count and kind in (3, 4), f'unexpected DNG tag {tag}')
        fmt = ('H' if kind == 3 else 'I') * n
        if struct.calcsize(endian + fmt) > 4:
            val, = unpack(endian, 'I', d, val, len(d))
        return unpack(endian, fmt, d, val, len(d))

    root = entries(d, endian, ifd, len(d))
    require(50706 in root and root[50706][:2] == (1, 4), 'not a DNG IFD')
    raw_at, preview_at = values(root, 330, 2)
    raw = entries(d, endian, raw_at, len(d))
    prev = entries(d, endian, preview_at, len(d))
    def dims(tags):
        return values(tags, 256)[0], values(tags, 257)[0]
    strip, = values(raw, 273)
    count, = values(raw, 279)
    start, = values(prev, 273)
    length, = values(prev, 279)
    width, height = dims(raw)
    require(width > 0 and height > 0 and values(raw, 258) == (16,) and values(raw, 259) == (1,)
            and values(raw, 262) == (32803,) and values(raw, 277) == (1,)
            and values(raw, 278) == (height,) and count == 2 * width * height
            and strip + count == size, 'DNG raw strip size or format disagrees')
    require(values(prev, 259) == (7,) and 8 <= start
            and length == expected_len and start + length <= strip, 'DNG preview is out of bounds')
    f.seek(start)
    preview = f.read(length)
    require(len(preview) == length, 'short DNG preview read')
    require(dims(prev) == jpeg_header(preview)[1], 'DNG preview dimensions disagree with JPEG')
    return start, preview


def read_file(path):
    return os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), 'rb')


def version(st):
    require(stat.S_ISREG(st.st_mode), 'input is not a regular file')
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


# This version was verified with the AC204 internal exFAT store and index schema 19.
MEDIA = Path('/mnt/media_rw/emulated')
MOUNTINFO = Path('/proc/self/mountinfo')
OPT_IN = Path('/data/magicaction5/preview-compaction.enabled')
RAW_GATE = Path('/run/magicaction5-gui/raw-format/selected')
DO_NOT_DISTURB = 0.30  # quiet after the last CLOSE_WRITE; never substitutes for the index
PAIR_TIMEOUT = 20.0
LIVE_START_GRACE = 4.0
LIVE_RUNTIME = Path('/run/magicaction5-photo')
MAX_JPG = 32 * 1024 * 1024
FIRMWARE = {
    '/usr/lib/libdcam_camera_service_server.so': 'da7713234f19353054fd9faede2fa9feb211a99564ba4352d796d538cf9c859f',
    '/usr/lib/libimgdecoder.so': '53912fbe17b55fd5197e1be59c850efcdfa939f085d7f4c19295c94cfd6d7c79',
    '/usr/bin/dji_gui_on_disp0': '30eb933b1c2315984e150885124d277c13c1cef3194ba6c08cb3d4d1f6656db1',
}
Row = namedtuple('Row', 'path uuid dcf result iid thm_at thm_size scr_at scr_size file_type')
SQL_ROW = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_int, C.POINTER(C.c_char_p), C.POINTER(C.c_char_p))


class Pending(Exception):
    """The original still exists; retry only inside the current observation window."""


class MediaUnavailable(RuntimeError):
    """Transient loss of the mount or of a continuous observation of its files."""


def sha_file(path):
    h = hashlib.sha256()
    with read_file(path) as f:
        for chunk in iter(lambda: f.read(256 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def emit(event, **data):
    print(json.dumps({'event': event, **data}, ensure_ascii=False), flush=True)


def device_check():
    require(sys.platform == 'linux' and os.uname().machine == 'aarch64' and os.getuid() == 0,
            'only the tested Action 5 Pro firmware is supported')
    for path, expected in FIRMWARE.items():
        require(sha_file(path) == expected, 'firmware fingerprint mismatch: ' + path)


def mount_id(media):
    # Refuse a stale directory on the underlying root filesystem after eject/unmount.
    for line in MOUNTINFO.read_text().splitlines():
        left, right = line.split(' - ', 1)
        fields = left.split()
        if fields[4] == str(media):
            require(right.split()[0] == 'exfat', 'unexpected internal media filesystem')
            require('rw' in fields[5].split(','), 'internal media is not writable')
            return fields[0], fields[2], media.stat().st_dev
    raise MediaUnavailable('internal exFAT volume not mounted')


class Index:
    def __init__(self, db, device, library='libsqlite3.so.0'):
        self.db, self.device = db, device
        self.lib = C.CDLL(library)
        for n, ret, args in (
            ('open_v2', C.c_int, [C.c_char_p, C.POINTER(C.c_void_p), C.c_int, C.c_char_p]),
            ('close', C.c_int, [C.c_void_p]),
            ('db_readonly', C.c_int, [C.c_void_p, C.c_char_p]),
            ('errmsg', C.c_char_p, [C.c_void_p]),
            ('exec', C.c_int, [C.c_void_p, C.c_char_p, SQL_ROW, C.c_void_p, C.c_void_p]),
        ):
            f = getattr(self.lib,'sqlite3_'+n); f.restype, f.argtypes = ret, args

    def rows(self, jpg, dng):
        # Explicit read-only connection, no busy-handler wait, no read-through immutable snapshot.
        with read_file(self.db) as f:
            require(version(os.fstat(f.fileno()))[0] == self.device, 'index is on another device')
            h = f.read(20)
        require(h[:16] == b'SQLite format 3\0' and h[18:20] == b'\x01\x01', 'unexpected DB format')
        if any(self.db.with_name(self.db.name+ext).exists() for ext in ('-journal','-wal','-shm')):
            raise Pending('stock index transaction in progress')
        conn = C.c_void_p()
        found = []

        @SQL_ROW
        def add(_, count, values, names):
            found.append(tuple(values[i] for i in range(count)))
            return 0

        def check(rc):
            if (rc & 0xff) in (5, 6, 8):
                raise Pending('stock index unavailable: SQLite ' + str(rc))
            require(rc == 0, 'stock index query failed: SQLite ' + str(rc))

        def quoted(p):
            return "'" + str(p).replace("'", "''") + "'"

        try:
            check(self.lib.sqlite3_open_v2(os.fsencode(self.db), C.byref(conn), 1, None))
            require(self.lib.sqlite3_db_readonly(conn, b'main') == 1, 'index not read-only')
            sql = '''SELECT gi.file_name,gi.uuid,gi.dcf_index,gi.result,im.ID,
                            im.thm_offset,im.thm_size,im.scr_offset,im.scr_size,gi.file_type
                     FROM gis_info_table gi JOIN image_info_table im ON im.ID=gi.image_index
                     CROSS JOIN version_table v WHERE v.version=19
                     AND gi.file_name COLLATE BINARY IN ({}, {}) LIMIT 3;'''.format(quoted(jpg), quoted(dng))
            check(self.lib.sqlite3_exec(conn, sql.encode(), add, None, None))
        finally:
            if conn.value:
                self.lib.sqlite3_close(conn)
        if len(found) < 2:
            raise Pending('both exact file paths not yet registered')
        require(len(found) == 2 and all(all(c is not None for c in r) for r in found), 'ambiguous index rows')
        by_path = {os.fsdecode(row[0]): Row(os.fsdecode(row[0]), *(int(c) for c in row[1:])) for row in found}
        require(set(by_path) == {str(jpg), str(dng)}, 'index paths do not match')
        j, d = by_path[str(jpg)], by_path[str(dng)]
        # Stock schema 19 uses 1 for ordinary photo pairs and 3 for each burst frame.
        require(j.file_type == d.file_type and j.file_type in (1, 3)
                and j.result == d.result == 0 and j.uuid == d.uuid != 0 and j.dcf == d.dcf > 0
                and j.iid > 0 and d.iid > 0 and j.iid != d.iid, 'no shared successful exposure')
        return j, d


def is_stock_dir(path, device):
    st = path.lstat()
    return stat.S_ISDIR(st.st_mode) and st.st_dev == device


def current_version(path):
    return version(path.lstat())


def check_sidecar(path, expected, device):
    try:
        with read_file(path) as f:
            before = version(os.fstat(f.fileno()))
            require(before[0] == device and before[2] == len(expected), 'invalid stock ' + path.suffix)
            require(f.read(len(expected)+1) == expected, 'stock ' + path.suffix + ' differs from photo')
            require(before == current_version(path), 'stock preview changed')
            return before
    except FileNotFoundError as exc:
        raise Pending('waiting for stock ' + path.suffix) from exc


def advance(data, layout):
    scan, eoi, old_primary_len, old_preview_at, preview, endian, base, entry = layout
    removed = eoi - scan - 2
    require(removed > 0, 'main scan already empty')
    new = bytearray(data[:scan] + EOI + data[eoi:])
    struct.pack_into(endian+'I', new, entry+4, old_primary_len-removed)
    struct.pack_into(endian+'I', new, entry+24, old_preview_at-base-removed)
    result = bytes(new)
    ns, ne, _, np, p, *_ = jpg_layout(result)
    require(ns == scan and ne == scan+2 and np == old_preview_at-removed and p == preview,
            'staged JPG verification failed')
    return result


class Prepared:
    def __init__(self, media, jpg, stamps, rows):
        self.jpg, self.dng = jpg, jpg.with_suffix('.DNG')
        self.stamps, self.rows = stamps, rows
        device = stamps[0][0]
        j, d = rows
        side = media / 'MISC' / 'THM' / jpg.parent.name
        for folder in (side.parent.parent, side.parent, side):
            try:
                require(is_stock_dir(folder, device), 'stock preview directory changed')
            except FileNotFoundError as exc:
                raise Pending('waiting for stock preview directory') from exc
        with read_file(self.jpg) as f, read_file(self.dng) as raw:
            require(stamps == tuple(version(os.fstat(h.fileno())) for h in (f, raw)), 'closed files changed')
            require(0 < stamps[0][2] <= MAX_JPG and stamps[1][0] == device, 'unsupported source files')
            data = f.read(stamps[0][2]+1)
            require(len(data) == stamps[0][2], 'JPG changed during read')
            view = jpg_layout(data)
            scan, _, _, preview_at, preview, *_ = view
            require((j.scr_at,j.scr_size) == (preview_at,len(preview)), 'stock JPG index is stale')
            require(dng_preview(raw, stamps[1][2], len(preview)) == (d.scr_at,preview)
                    and d.scr_size == len(preview), 'DNG preview or index disagrees')
            require(0 < j.thm_size <= 65536 and 2 <= j.thm_at <= scan-j.thm_size,
                    'stock thumbnail does not fit retained part')
            thumb = data[j.thm_at:j.thm_at+j.thm_size]
            require(thumb.startswith(SOI), 'not a stock JPEG thumbnail')
            paths = ((side/(jpg.stem+'.SCR'),preview), (side/(jpg.stem+'.THM'),thumb))
            self.side_versions = [(p, check_sidecar(p, b, device)) for p,b in paths]
            self.result = advance(data,view)
            self.original_bytes = len(data)
        self.check_versions()

    def check_versions(self):
        require(self.stamps == (current_version(self.jpg),current_version(self.dng)), 'pair changed')
        require(all(current_version(p) == stamp for p,stamp in self.side_versions), 'preview sidecars changed')

    def apply(self, guard, authorize=lambda: None):
        # Replacement is same-directory and only after verifying the written staged bytes.
        folder = os.open(self.jpg.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        tmp = None
        try:
            dir_st = os.fstat(folder)
            require(dir_st.st_dev == self.stamps[0][0], 'staging directory is not on source volume')
            os.fsync(folder)  # fail *before* staging on a filesystem without directory sync
            name = '.magicaction5-preview-' + secrets.token_hex(8)
            fd = os.open(name,os.O_RDWR|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600,dir_fd=folder)
            tmp = name
            with os.fdopen(fd,'w+b') as f:
                st = self.jpg.lstat()
                own = os.fstat(f.fileno())
                if (own.st_uid,own.st_gid) != (st.st_uid,st.st_gid):
                    os.fchown(f.fileno(),st.st_uid,st.st_gid)
                if stat.S_IMODE(own.st_mode) != stat.S_IMODE(st.st_mode):
                    os.fchmod(f.fileno(),stat.S_IMODE(st.st_mode))
                written = os.fstat(f.fileno())
                require((written.st_uid,written.st_gid,stat.S_IMODE(written.st_mode)) ==
                        (st.st_uid,st.st_gid,stat.S_IMODE(st.st_mode)), 'cannot preserve JPG mode/owner')
                f.write(self.result)
                f.flush()
                os.utime(f.fileno(),ns=(st.st_atime_ns,st.st_mtime_ns))
                os.fsync(f.fileno())
                f.seek(0)
                require(f.read(len(self.result)+1) == self.result, 'staging readback failed')
                guard()
                self.check_versions()
                require(os.path.samestat(dir_st,self.jpg.parent.lstat()), 'staging directory moved')
                require(version(os.fstat(f.fileno())) == version(os.stat(tmp,dir_fd=folder,follow_symlinks=False)),
                        'staging file changed')
                authorize()  # Last check before the irreversible replacement.
                os.replace(tmp,self.jpg.name,src_dir_fd=folder,dst_dir_fd=folder)
                tmp = None
            try:
                os.fsync(folder)
            except OSError as exc:
                raise RuntimeError('JPG replaced but directory sync failed; stop') from exc
        finally:
            try:
                if tmp is not None:
                    os.unlink(tmp,dir_fd=folder)
            finally:
                os.close(folder)


MODIFY, ATTRIB, CLOSE = 0x2, 0x4, 0x8
MOVED_FROM, MOVED_TO, CREATE, DELETE = 0x40, 0x80, 0x100, 0x200
INVALID = 0x400 | 0x800 | 0x2000 | 0x4000 | 0x8000
ISDIR = 0x40000000
DCF_DIR = re.compile(r'DJI_[0-9]{3}')
IN_EVENT = struct.Struct('=iIII')


def is_photo(path):
    # The complete stem, including a burst frame suffix, identifies the pair.
    return path.suffix in ('.JPG', '.DNG')


class PairQueue:
    """Only admit files created and closed during this mount's uninterrupted watch."""
    def __init__(self):
        self.protected, self.waiting = set(), {}

    def event(self, path, mask, stamp, now):
        if not is_photo(path):
            return
        jpg = path.with_suffix('.JPG')
        if jpg in self.protected:
            return
        if mask & (MOVED_FROM|MOVED_TO|DELETE):
            self.retire(jpg)
            return
        if mask & CREATE:
            if len(self.waiting) >= 128 and jpg not in self.waiting:
                self.retire(jpg)
                return
            start, seen = self.waiting.setdefault(jpg,(now,{}))
            if path.suffix in seen:
                self.retire(jpg)
                return
            seen[path.suffix] = None
        if jpg not in self.waiting:
            return
        _, seen = self.waiting[jpg]
        if path.suffix not in seen:
            return
        if mask & (MODIFY|ATTRIB):
            seen[path.suffix] = None
        if mask & CLOSE and stamp is not None:
            seen[path.suffix] = (stamp,now)

    def retire(self, jpg):
        self.waiting.pop(jpg, None)
        self.protected.add(jpg)

    def closed(self, jpg):
        item = self.waiting.get(jpg)
        if item:
            a,b = (item[1].get(s) for s in ('.JPG','.DNG'))
            if a and b:
                return a,b
        return None

    def due(self, now):
        for jpg,(start,_) in list(self.waiting.items()):
            if now-start >= PAIR_TIMEOUT:
                self.retire(jpg)
                emit('skipped',path=str(jpg),reason='timed out waiting for a verified pair')
                continue
            closed = self.closed(jpg)
            if closed and now - max(x[1] for x in closed) >= DO_NOT_DISTURB:
                yield jpg,closed


def live_photo_needs_primary(jpg, age):
    capture_pending = any((LIVE_RUNTIME / name).is_file()
                          for name in ('live.frames.tmp', 'live.frames'))
    if not capture_pending and (age >= LIVE_START_GRACE or not (LIVE_RUNTIME / 'live.enabled').is_file()):
        return False
    paired = jpg.parent / 'Live' / jpg.stem
    return not ((paired / jpg.name).is_file() and (paired / (jpg.stem + '.MOV')).is_file())


class Watch:
    def __init__(self):
        self.lib = C.CDLL(None,use_errno=True)
        self.lib.inotify_add_watch.argtypes = [C.c_int,C.c_char_p,C.c_uint32]
        self.fd = self.lib.inotify_init1(os.O_CLOEXEC|os.O_NONBLOCK)
        if self.fd < 0:
            raise OSError(C.get_errno(),'inotify_init1')
        self.paths = {}

    def add(self, path, mask=MODIFY|ATTRIB|CLOSE|MOVED_FROM|MOVED_TO|CREATE|DELETE):
        wd = self.lib.inotify_add_watch(self.fd,os.fsencode(path),mask|0xc00|0x03000000)
        if wd < 0:
            raise OSError(C.get_errno(),str(path))
        self.paths[wd] = path

    def read(self):
        try:
            data = os.read(self.fd,65536)
        except BlockingIOError:
            return
        off = 0
        while off < len(data):
            wd,mask,_,n = IN_EVENT.unpack_from(data,off)
            off += IN_EVENT.size
            name = os.fsdecode(data[off:off+n].split(b'\0',1)[0])
            off += n
            if mask & INVALID or wd not in self.paths:
                raise MediaUnavailable('media watch was interrupted; discard entire queue')
            yield self.paths[wd],name,mask

    def close(self):
        os.close(self.fd)


def remaining(deadline, cap=None):
    if deadline is None:
        return cap
    left = max(0, deadline - time.monotonic())
    return left if cap is None else min(left, cap)


def wait_events(changes, watch, timeout):
    # mountinfo is always readable. Mount changes signal POLLPRI, not POLLIN.
    readable, _, _ = select.select([watch.fd] if watch else [], [], [changes], timeout)
    return bool(readable)


# The camera's trimmed Python does not ship the fcntl extension. Use the same
# libc flock and Linux lock bits as the GUI, through the existing ctypes runtime.
LOCK_SH, LOCK_EX, LOCK_NB, LOCK_UN = 1, 2, 4, 8
_flock = C.CDLL(None, use_errno=True).flock
_flock.argtypes = [C.c_int, C.c_int]
_flock.restype = C.c_int


def flock(fd, mode):
    if _flock(fd, mode) != 0:
        err = C.get_errno()
        raise OSError(err, os.strerror(err))


def raw_gate_held(f, path):
    """A stale marker (even after a GUI crash) is never a live selection."""
    try:
        st = os.fstat(f.fileno())
        if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid()
                or stat.S_IMODE(st.st_mode) != 0o600 or st.st_size != 0
                or not os.path.samestat(st, path.lstat())):
            return False
        try:
            flock(f.fileno(), LOCK_SH | LOCK_NB)
        except BlockingIOError:
            return True
        flock(f.fileno(), LOCK_UN)
    except OSError:
        pass
    return False


def open_raw_gate(path):
    try:
        f = read_file(path)
    except OSError:
        return None
    if raw_gate_held(f, path):
        return f
    f.close()
    return None


def require_raw_gate(f):
    if not raw_gate_held(f, RAW_GATE):
        raise MediaUnavailable('RAW was deselected; discard pending photos')


@contextmanager
def watch_raw_gate():
    # Start before the GUI if necessary, without touching the persistent opt-in.
    # Use a dedicated directory so status.json updates do not wake the compactor.
    for p in (RAW_GATE.parent.parent, RAW_GATE.parent):
        p.mkdir(mode=0o700, exist_ok=True)
        st = p.lstat()
        require(stat.S_ISDIR(st.st_mode) and st.st_uid == os.geteuid()
                and stat.S_IMODE(st.st_mode) == 0o700, 'unsafe RAW selection directory')
    fd = os.open(RAW_GATE.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        watch = Watch()
        try:
            watch.add(RAW_GATE.parent, MOVED_TO | DELETE)
            # Signal readiness only after enrolling the watch.
            flock(fd, LOCK_EX | LOCK_NB)
            yield watch
        finally:
            watch.close()
    finally:
        os.close(fd)


def wait_apply_events(changes, watch, control, timeout):
    media_fds = [watch.fd] if watch else []
    ready, _, _ = select.select(media_fds + [control.fd], [], [changes], timeout)
    if control.fd in ready:
        try:
            for _ in control.read():
                pass  # A wakeup only: the held inode, not the event, authorizes work.
        except MediaUnavailable as exc:
            raise RuntimeError("RAW selection watch was interrupted") from exc
    return bool(watch and watch.fd in ready)


def watch_media(media, apply=False, seconds=None, once=False):
    deadline = None if seconds is None else time.monotonic() + seconds
    control_context = watch_raw_gate() if apply else nullcontext()
    waiting_raw = False
    # Keep the mountinfo descriptor across both storage and RAW transitions.
    with MOUNTINFO.open('rb') as changes, control_context as control:
        def wait(watch, timeout):
            if control:
                return wait_apply_events(changes, watch, control, timeout)
            return wait_events(changes, watch, timeout)

        while remaining(deadline) != 0:
            gate = open_raw_gate(RAW_GATE) if apply else None
            if apply and gate is None:
                if not waiting_raw:
                    emit('waiting_raw')
                waiting_raw = True
                wait(None, remaining(deadline))
                continue
            waiting_raw = False
            try:
                try:
                    mid = mount_id(media)
                except MediaUnavailable as exc:
                    emit('waiting_mount', reason=str(exc))
                    wait(None, remaining(deadline))
                    continue
                try:
                    return watch_volume(media, mid, wait, gate, deadline, once)
                except (MediaUnavailable, FileNotFoundError) as exc:
                    # A new mount or a new RAW selection starts with no pending pairs.
                    emit('disarmed', reason=str(exc))
            finally:
                if gate is not None:
                    gate.close()
    return False


def watch_volume(media, mid, wait, gate, deadline, once):
    apply = gate is not None
    device = mid[2]
    root = media/'DCIM'
    misc = media/'MISC'
    index = Index(misc/'AC004.db',device)
    queue, watch = PairQueue(), Watch()

    def add(folder):
        if is_stock_dir(folder,device):
            watch.add(folder)
            # At startup or a rollover, anything already present is outside our observed lifetime.
            for p in folder.iterdir():
                if is_photo(p):
                    queue.protected.add(p.with_suffix('.JPG'))

    def drain(timeout):
        ready = wait(watch, timeout)
        guard_mount()
        if not ready:
            return
        now = time.monotonic()
        for folder,name,mask in watch.read():
            p = folder/name
            if folder == media:
                if p in (root, misc) and mask & (DELETE | MOVED_FROM | MOVED_TO):
                    raise MediaUnavailable('stock directory changed; discard pending photos')
                continue
            if folder == root:
                if mask & ISDIR and DCF_DIR.fullmatch(name) and mask & (CREATE|MOVED_TO):
                    add(p)
                continue
            if mask & ISDIR or not is_photo(p):
                continue
            stamp = None
            if mask & CLOSE:
                try:
                    stamp = current_version(p)
                except (FileNotFoundError,ValueError):
                    queue.retire(p.with_suffix('.JPG'))
            queue.event(p, mask, stamp, now)

    def guard_mount():
        if mount_id(media) != mid:
            raise MediaUnavailable('media mount changed; discard pending photos')
        if apply:
            require(OPT_IN.is_file() and not OPT_IN.is_symlink(),'compaction is not opted in')
            require_raw_gate(gate)

    try:
        watch.add(media)
        # A freshly formatted volume can be mounted before the stock layout exists.
        waiting_layout = False
        while remaining(deadline) != 0:
            guard_mount()
            missing = False
            for path in (root, misc):
                try:
                    require(is_stock_dir(path,device),'unexpected media paths')
                except FileNotFoundError:
                    missing = True
            if not missing:
                break
            if not waiting_layout:
                emit('waiting_layout', volume=str(media))
                waiting_layout = True
            if wait(watch, remaining(deadline)):
                for _ in watch.read():
                    pass  # no photo directories were enrolled yet
        else:
            return False
        watch.add(root)
        for folder in sorted(root.iterdir()):
            if DCF_DIR.fullmatch(folder.name):
                add(folder)
        guard_mount()
        emit('armed', apply=apply, volume=str(media), directories=len(watch.paths)-2)
        while remaining(deadline) != 0:
            drain(remaining(deadline, 0.25 if queue.waiting else None))
            for jpg, closed in queue.due(time.monotonic()):
                dng = jpg.with_suffix('.DNG')
                try:
                    def live_owns_primary():
                        return live_photo_needs_primary(jpg, time.monotonic() - closed[0][1])

                    if apply and live_owns_primary():
                        continue
                    rows = index.rows(jpg,dng)
                    pair = Prepared(media,jpg,tuple(x[0] for x in closed),rows)
                    if apply:
                        def guard():
                            for _ in range(4):
                                drain(0)
                                if not select.select([watch.fd],[],[],0)[0]:
                                    break
                            else:
                                raise Pending('pending filesystem events')
                            guard_mount()
                            require(queue.closed(jpg) == closed, 'a newer event invalidated the pair')
                            require(index.rows(jpg,dng) == rows,'stock index changed')
                            if live_owns_primary():
                                raise Pending('Live Photo still needs the original JPEG')
                        pair.apply(guard, lambda: require_raw_gate(gate))
                except Pending:
                    continue
                except (OSError, ValueError, struct.error) as exc:
                    emit('skipped',path=str(jpg),reason=str(exc))
                    queue.retire(jpg)
                    continue
                queue.retire(jpg)
                emit('compacted' if apply else 'eligible', path=str(jpg), uuid=rows[0].uuid,
                     original=pair.original_bytes, preview_only=len(pair.result),
                     result_sha256=hashlib.sha256(pair.result).hexdigest())
                if once:
                    return True
        return False
    finally:
        watch.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--check-device',action='store_true')
    mode.add_argument('--audit',action='store_true',help='observe and validate; never replace photos')
    mode.add_argument('--apply',action='store_true',help='requires the install opt-in and a live RAW selection')
    parser.add_argument('--seconds',type=int)
    parser.add_argument('--once',action='store_true')
    args = parser.parse_args()
    if args.seconds is not None and not 1 <= args.seconds <= 600:
        parser.error('seconds must be in [1,600]')
    try:
        device_check()
        if args.check_device:
            emit('supported_device',storage=str(MEDIA))
            return 0
        if args.apply:
            require(OPT_IN.is_file() and not OPT_IN.is_symlink(),'compaction is not opted in')
        success = watch_media(MEDIA,args.apply,args.seconds,args.once)
        return 0 if not args.once or success else 3
    except ValueError as exc:
        emit('refused',reason=str(exc))
        return 78
    except (OSError, RuntimeError, struct.error) as exc:
        emit('stopped',reason=str(exc))
        return 1


if __name__ == '__main__':
    sys.exit(main())
