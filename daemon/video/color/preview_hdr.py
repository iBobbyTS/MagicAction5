"""AC204: ask Weston for its native HLG transform on the live preview pool only."""
import ctypes as C
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import time


CAMERA = '/usr/bin/dji_camera3'
MIN_POOL = 10  # observed lower bound, not a fixed pool size
SIZE = 8192


# The complete, measured GBM metadata pages for 4K60 viewfinder buffers.
# No image plane, DRM output, recording or proxy metadata is a candidate.
def _page(space, primaries, transfer, matrix):
    data = bytearray(SIZE)
    struct.pack_into('<I12xI8xI8xI4xII', data, 0, 0x90, space, 1, primaries, transfer, matrix)
    return bytes(data)


LOG = _page(3, 1, 4, 1)
HLG = _page(4, 9, 18, 9)


def _metadata(proc):
    result = {}
    for entry in os.scandir(proc / 'fd'):
        try:
            if os.readlink(entry.path) != '/dmabuf:':
                continue
            st = entry.stat()
            if st.st_size == SIZE:
                result[st.st_ino] = int(entry.name)
        except FileNotFoundError:
            pass  # per-frame descriptor retired
    return result


def _replace(address, before, after):
    if C.string_at(address, SIZE) != before:
        return False
    # Publish the transfer last on entry and first on exit. Do not rewrite
    # the range, synchronization fields or padding shared with the producer.
    for offset in ((16, 52, 40, 48) if after == HLG else (48, 40, 52, 16)):
        C.c_uint32.from_address(address + offset).value = after[offset]
    return True


class ViewfinderHLG:
    def __init__(self, weston, runtime):
        self.weston = weston
        self.camera = Path('/proc') / str(int(subprocess.check_output(['pidof', 'dji_camera3'], timeout=1)))
        if (os.readlink(self.camera / 'exe') != CAMERA or
                '/system.slice/dji_camera3.service' not in (self.camera / 'cgroup').read_text()):
            raise ValueError('unknown preview producer')
        for path, expected in (
            (self.camera / 'exe', '9b281c06779c347d223f393e5b932c0f7da5f193c656a3a792ac3aa05df7d167'),
            (Path('/usr/lib/libgbm.so'), '015e5ba2e0c99671cfe8a61ef8bb98555f57a0911d1fee9501ffa9764154658b'),
            (Path('/usr/lib/libweston-10/sdm-backend.so'), '207c706c8051e15f8155f6d5ac4395b6389daaa81280008f8078211de5088b40'),
        ):
            if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
                raise ValueError('unknown preview metadata layout')
        self.lib = C.CDLL(None, use_errno=True)
        self.lib.mmap.restype = C.c_void_p
        self.seen = set()
        self.last_arrival = 0.0
        self.maps = {}
        self.owned = False
        self.journal = runtime / 'hdr-pool'
        # A killed service may leave its tags on still-live preview buffers.
        if self.journal.exists():
            pid, *owned = self.journal.read_text().split()
            if pid == self.camera.name and len(owned) >= MIN_POOL:
                fds = _metadata(self.camera)
                self.owned = True
                try:
                    for inode in map(int, owned):
                        if inode in fds:
                            self._map(inode, fds[inode])
                finally:
                    self.restore()
            else:
                self.journal.unlink()

    def _map(self, inode, number):
        with os.fdopen(os.pidfd_open(int(self.camera.name)), 'rb', buffering=0) as handle:
            fd = self.lib.syscall(438, handle.fileno(), number, 0)  # arm64 pidfd_getfd
        if fd < 0:
            raise OSError('retired preview fd')
        try:
            st = os.fstat(fd)
            if st.st_ino != inode or st.st_size != SIZE or os.readlink(f'/proc/self/fd/{fd}') != '/dmabuf:':
                raise OSError('preview buffer replaced')
            addr = self.lib.mmap(None, SIZE, 3, 1, fd, 0)  # MAP_SHARED GBM metadata only
            if not addr or addr == C.c_void_p(-1).value:
                raise OSError('preview metadata unavailable')
            self.maps[inode] = addr
        finally:
            os.close(fd)

    def enter(self, requested):
        """Discover the live pool from actual camera → Weston handoffs."""
        fds = _metadata(self.camera)
        if self.maps and (not self.maps.keys() <= fds.keys() or
                          any(C.string_at(a, SIZE) != HLG for a in self.maps.values())):
            self.restore()

        # A preview can start with ten slots and grow while running. Once
        # active, keep looking for new displayed slots, never just count FDs.
        self.seen.intersection_update(fds)
        if self.maps and self.maps.keys() == fds.keys():
            return True
        arrived = (fds.keys() & _metadata(self.weston).keys()) - self.seen
        if arrived:
            self.seen.update(arrived)
            self.last_arrival = time.monotonic()
        if not self.maps:
            if len(self.seen) < MIN_POOL:
                return False
            # Allow a full rotation for outstanding slots. Non-viewfinder
            # camera descriptors may never appear in Weston.
            if self.seen != fds.keys() and time.monotonic() - self.last_arrival < 0.5:
                return False
        pending = self.seen - self.maps.keys()
        if not pending:
            return True

        try:
            for inode in pending:
                self._map(inode, fds[inode])
            if not all(C.string_at(self.maps[i], SIZE) == LOG for i in pending) or not requested():
                self._unmap(pending)
                return False
            temp = self.journal.with_suffix('.tmp')
            temp.write_text(' '.join([self.camera.name, *map(str, self.maps)]))
            temp.replace(self.journal)
        except Exception:
            self._unmap(pending)
            raise
        self.owned = True
        for inode in pending:
            if not _replace(self.maps[inode], LOG, HLG):
                raise OSError('preview metadata changed')
        return True

    def _unmap(self, inodes):
        for inode in inodes:
            addr = self.maps.pop(inode, None)
            if addr:
                self.lib.munmap(C.c_void_p(addr), SIZE)

    def restore(self):
        self.seen.clear()
        if self.owned:
            for addr in self.maps.values():
                _replace(addr, HLG, LOG)
        self._unmap(list(self.maps))
        self.owned = False
        self.journal.unlink(missing_ok=True)
