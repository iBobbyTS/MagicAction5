"""AC204 viewfinder-only 17³ LUTs. Never change a CRTC, framebuffer or mode."""
import ctypes as C
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import time

from .preview_hdr import ViewfinderHLG


RUNTIME = Path('/run/magicaction5-video-log')
READY = RUNTIME / 'lut-ready'
HDR_READY = RUNTIME / 'hdr-ready'
COMMON = 'dlog-from-clog2'
COMMON_SHA256 = '5adb707257fd49c23e8f5d365a23f431c9871a292aa4fca866bb8de3e6469596'
HDR = 3
DLOG_HDR = "dlog-hdr"
DLOG_HDR_SHA256 = "46c377b4735f3206094860d6e7af5b136bb1d4d0dd57e24ed544839b002e592d"
HDR_KEYS = (HDR, DLOG_HDR)
LIVE_FLAT = object()  # valid live Log with restoration off, not a LUT id
CMT_HLG = '6400fef27783ce385f8c8ee6a015bb9a7994d52672fe6bdc64ff72a4eaaa5a14'
CMT_HLG_DETAIL = 'dc4f245bba5bc54c9dfd71f1d82e7f32722547a8b663cb511ee12281f310a15d'
NATIVE_HLG = '4f4ed2aea9286b0ca47643fad7d4f1616548a3914f820293f41bbc935209e778'
# Weston can install this video transform while the panel is still SDR.
NATIVE_TRANSITION = '7d85e20db296f3b53e637a63f1b71950f808250fd12d49c769e104d83a730e3c'
PLANES = (115, 118)
SIZE = 39536
# Output of tools/preview_lut.py for the two calibrated source files.
TABLES = {
    1: ('dlog', 'f700340c0956ebcbb810c693739d1bdc4f5a9262baa0b456e6f772156ddc079e'),
    2: ('clog2', '58a6323fc2b268c1d8911806edc0599bb46f6cdac80eb2bdf61427f95f9c5c3b'),
}
CMT_PREVIEW = 'efb322f9b4a620154f19230d235c23473777413f26d337247040a096078e44d0'
FLAT = '5e8a31c3e0cb1f07a75449487b838a837c6badf5190a225a5591e8c27d2eab4c'
ASSISTED = '78565857e44d970b6ad746610415e2821232a497b2133eb1c76da8ddb8194720'
DRM = '/usr/lib/libdrm.so.2.4.0'
WESTON = '/usr/bin/weston'

P, U, I, Q = C.c_void_p, C.c_uint32, C.c_int, C.c_uint64


class Properties(C.Structure):
    _fields_ = [('count', U), ('ids', C.POINTER(U)), ('values', C.POINTER(Q))]


class Property(C.Structure):
    _fields_ = [('id', U), ('flags', U), ('name', C.c_char * 32)]


class Blob(C.Structure):
    _fields_ = [('id', U), ('size', U), ('data', P)]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def clog2_preview_curve(data):
    """Resample the verified Canon VIG once, not the recording or proxy LUT."""
    # Canon lookup levels at each Log grid point. Match the AC204 normal
    # 8-bit preview midtones, but keep the Log peak (0.852) below the
    # Canon709 white plateau (0.781) to preserve sunlit detail.
    curve = (0., 1/16, .094, .125, .151, .201, .253, .316, .374,
             .433, .498, .540, .581, .646, .708, .800, 1.)

    def offset(r, g, b):
        # VIG V6 stores red-fastest nodes across four interleaved banks.
        i = r + 17 * (g + 17 * b)
        return 204 + 8 * ((i % 4) * 1229 + i // 4)

    def sample(r, g, b, step):
        pos = offset(max(0, r-step), max(0, g-step), max(0, b-step))
        return struct.unpack_from('<4H', data, pos)

    output = bytearray(data)
    for b in range(17):
        for g in range(17):
            for r in range(17):
                y = (2126*r + 7152*g + 722*b) / 10000
                if y <= 1 or y == 16:
                    continue
                i = int(y)
                level = curve[i] + (y - i) * (curve[i+1] - curve[i])
                # Shift all three Log channels together to retain colour. The
                # fractional part is identical, so interpolate on the diagonal.
                shift = y - 16 * level
                step = int(shift)
                weight = shift - step
                lower = sample(r, g, b, step)
                upper = sample(r, g, b, step + 1)
                words = [round(x + (v-x)*weight) for x, v in zip(lower, upper)]
                struct.pack_into('<4H', output, offset(r, g, b), *words)
    return bytes(output)


def load_tables(directory):
    result = {}
    for key, (profile, expected) in TABLES.items():
        path = directory / (profile + '.vig')
        if path.is_symlink() or path.stat().st_size != SIZE:
            raise ValueError('invalid AC204 LUT size')
        data = path.read_bytes()
        checksum = digest(data)
        if profile == 'clog2' and checksum == CMT_PREVIEW:
            # Already shaped by --cmt-preview. Only older Canon 709 tables
            # need the on-device curve below.
            result[key] = data
            continue
        if checksum != expected:
            raise ValueError('wrong AC204 LUT profile or grid')
        result[key] = clog2_preview_curve(data) if profile == 'clog2' else data
    return result


def intent(*, transition=False):
    # The first two fields remain the existing QMMF protocol. The optional
    # third requests a display LUT only with both ISP previews set to flat.
    try:
        modes = []
        for side in ('rear', 'front'):
            pid, mode, lut = map(int, (RUNTIME / ('preview-' + side)).read_text().split())
            if pid <= 1 or mode != 1 or (lut not in TABLES and lut not in (0, HDR)):
                return 0
            os.kill(pid, 0)
            modes.append(lut)
        armed = (RUNTIME / 'armed').read_text()
        live = armed.startswith(('["dlog",', '["clog2",'))
        if 0 in modes:
            return LIVE_FLAT if transition and live else 0
        # 3 selects HLG on both GUIs and keeps the shared ISP input. The
        # armed profile picks the display transform, never the camera pool.
        if HDR in modes:
            if armed.startswith('["clog2",'):
                sdr, hdr = 2, HDR
            elif armed.startswith('["dlog",') and (RUNTIME / 'dlog-hdr-ready').exists():
                sdr, hdr = 1, DLOG_HDR
            else:
                return 0
            if modes == [HDR, HDR]:
                return hdr
            return None if transition and sdr in modes else 0
        profile = TABLES[modes[0]][0]
        if modes[0] == modes[1] and armed.startswith('["' + profile + '",'):
            return modes[0]
        # A carrier change can precede both GUI acknowledgements. Hold the
        # old table only while both previews are still explicitly flat Log.
        if transition and live:
            return None
    except (OSError, ValueError, OverflowError):
        pass
    return 0


class VideoPlanes:
    """Use the existing atomic display client without changing mastership.

    Property blobs are created and destroyed on our own client. Only the
    two VIG properties on the frozen build can enter an atomic request.
    """
    def __init__(self):
        if digest(Path(DRM).read_bytes()) != 'fdb0de72154ac4dfa8d773f757304f825d406030bfa7f1af2cf2c0c2ecf923b1':
            raise ValueError('unexpected DRM library')
        lib = C.CDLL(DRM, use_errno=True)

        def fn(name, result, *args):
            func = getattr(lib, name)
            func.restype, func.argtypes = result, args
            return func

        self.master = fn('drmIsMaster', I, I)
        self.props = fn('drmModeObjectGetProperties', C.POINTER(Properties), I, U, U)
        self.free_props = fn('drmModeFreeObjectProperties', None, P)
        self.prop = fn('drmModeGetProperty', C.POINTER(Property), I, U)
        self.free_prop = fn('drmModeFreeProperty', None, P)
        self.blob = fn('drmModeGetPropertyBlob', C.POINTER(Blob), I, U)
        self.free_blob = fn('drmModeFreePropertyBlob', None, P)
        self.create = fn('drmModeCreatePropertyBlob', I, I, P, C.c_size_t, C.POINTER(U))
        self.destroy = fn('drmModeDestroyPropertyBlob', I, I, U)
        self.alloc = fn('drmModeAtomicAlloc', P)
        self.add = fn('drmModeAtomicAddProperty', I, P, U, U, Q)
        self.commit = fn('drmModeAtomicCommit', I, I, P, U, P)
        self.release = fn('drmModeAtomicFree', None, P)
        self.own = self.fd = -1
        self.ids = {}
        self.original = {}
        self.keys = {}
        self.hdr = None
        self.hdr_pending = None
        self.next_pool_check = 0
        self.common = False

    def display_client(self):
        pid = int(subprocess.check_output(['pidof', 'weston'], timeout=2))
        proc = Path('/proc') / str(pid)
        with os.fdopen(os.pidfd_open(pid), 'rb', buffering=0) as handle:
            if (os.readlink(proc / 'exe') != WESTON or
                    digest((proc / 'exe').read_bytes()) != '9d4963c09e4b483707a6ff113743697059543fd33a87599d66d9c677becc7eaf' or
                    '/system.slice/init_display.service' not in (proc / 'cgroup').read_text()):
                raise ValueError('unrecognized display service')
            syscall = C.CDLL(None).syscall
            for node in (proc / 'fd').iterdir():
                if os.readlink(node) != '/dev/dri/card0':
                    continue
                fd = syscall(438, handle.fileno(), int(node.name), 0)  # arm64 pidfd_getfd
                if fd < 0:
                    continue
                if os.fstat(fd).st_rdev == os.fstat(self.own).st_rdev and self.master(fd) == 1:
                    self.weston = proc
                    return fd
                os.close(fd)
        raise OSError('no active compositor')

    def properties(self, plane):
        ps = self.props(self.fd, plane, 0xeeeeeeee)
        if not ps:
            raise OSError('display properties unavailable')
        try:
            keys = self.keys.get(plane)
            if keys is None:
                keys = {}
                for n in range(ps.contents.count):
                    prop = self.prop(self.fd, ps.contents.ids[n])
                    if not prop:
                        continue
                    try:
                        name = prop.contents.name
                        if name == b'SDE_VIG_3D_LUT_GAMUT_V6' and prop.contents.flags & 16:
                            keys['lut'] = prop.contents.id
                        elif name in (b'FB_ID', b'CRTC_ID'):
                            keys[name.decode()] = prop.contents.id
                    finally:
                        self.free_prop(prop)
                if set(keys) != {'lut', 'FB_ID', 'CRTC_ID'}:
                    raise ValueError('unexpected plane properties')
                self.keys[plane] = keys
            values = dict(zip(ps.contents.ids[:ps.contents.count], ps.contents.values[:ps.contents.count]))
            # Weston can swap the two plane assignments after a pipeline rebuild.
            active = bool(values[keys['FB_ID']]) and values[keys['CRTC_ID']] in (173, 234)
            return values[keys['lut']], active
        finally:
            self.free_props(ps)

    def read(self, number):
        blob = self.blob(self.fd, number)
        if not blob:
            raise OSError('inactive LUT')
        try:
            if blob.contents.size != SIZE:
                raise ValueError('unknown plane mode')
            return C.string_at(blob.contents.data, SIZE)
        finally:
            self.free_blob(blob)

    def make(self, profile, data):
        number = U()
        if self.create(self.own, data, len(data), C.byref(number)):
            raise OSError('cannot allocate plane LUT')
        self.ids[profile] = number.value

    def apply(self, changes, test=False):
        if not changes:
            return
        req = self.alloc()
        if not req:
            raise OSError('invalid atomic request')
        try:
            for plane, number in changes.items():
                if plane not in PLANES or not number or self.add(req, plane, self.keys[plane]['lut'], number) < 0:
                    raise ValueError('invalid LUT request')
            if self.commit(self.fd, req, 0x100, None):  # TEST_ONLY, no modeset
                raise OSError('display not ready for LUT')
            if not test and self.commit(self.fd, req, 0, None):
                raise OSError('display rejected LUT')
        finally:
            self.release(req)

    def open(self, tables):
        self.own = os.open('/dev/dri/card0', os.O_RDWR | os.O_CLOEXEC)
        self.fd = self.display_client()
        for key, data in tables.items():
            self.make(key, data)
        for plane in PLANES:
            self.properties(plane)

    def select_input(self):
        # QMMF can start after this worker, or recreate its runtime directory.
        # Advertise the common source only after both ends can use it.
        marker = RUNTIME / 'preview-clog2-input'
        self.common = False
        if COMMON in self.ids:
            try:
                self.common = (RUNTIME / 'preview-ready').read_bytes() == b'clog2\n'
            except FileNotFoundError:
                pass
        if self.common:
            if not marker.exists():
                marker.touch(mode=0o600)
        else:
            marker.unlink(missing_ok=True)

    def enable_hdr(self, directory, key, name, hashes):
        path = directory / (name + '.vig')
        if not path.exists():
            return
        if path.is_symlink() or path.stat().st_size != SIZE:
            raise ValueError(f'invalid {name} preview table')
        data = path.read_bytes()
        if digest(data) not in hashes:
            raise ValueError(f'invalid {name} preview table')
        if self.hdr is None:
            self.hdr = ViewfinderHLG(self.weston, RUNTIME)
        self.make(key, data)

    def live_table(self, plane, current):
        # The compositor may retire the blob between GETPROPERTIES and
        # GETBLOB. A new commit is not a driver failure or a reason to tear
        # down both screens and their ready markers.
        try:
            return self.read(current)
        except (OSError, ValueError):
            if self.properties(plane) != (current, True):
                return None
            raise

    def update_hdr(self, profile):
        # Weston switches outputs in separate commits. Never leave a ready
        # output showing stock HLG while its peer is still in verified SDR.
        target = self.ids[profile]
        bridge = self.ids[COMMON if profile == DLOG_HDR else 2]
        now = time.monotonic()
        if not self.hdr.maps or now >= self.next_pool_check:
            if not self.hdr.enter(lambda: intent() == profile):
                return False
            self.next_pool_check = now + 0.04
        changes = {}
        observed = {}
        for plane in PLANES:
            current, active = self.properties(plane)
            if not active or not current:
                return False
            observed[plane] = current
            if current in (target, bridge):
                continue
            if current in (self.ids.get(HDR), self.ids.get(DLOG_HDR)):
                changes[plane] = target  # same HLG metadata, other Log look
                continue
            if current in (self.ids[2], self.ids.get(COMMON)):
                changes[plane] = bridge
                continue
            data = self.live_table(plane, current)
            if data is None:
                return False
            signature = digest(data)
            if signature == NATIVE_HLG:
                changes[plane] = target
            elif signature in (FLAT, NATIVE_TRANSITION) and plane in self.original:
                # Bridge only an SDR table we previously owned. Never use
                # a transient native transform as the saved restore target.
                changes[plane] = bridge
            elif signature != FLAT:
                return False
        if changes and intent() == profile:
            if any(self.properties(p) != (observed[p], True) for p in changes):
                return False
            self.apply(changes)
        return all(self.properties(p) == (target, True) for p in PLANES)

    def update(self, profile):
        self.stock_assist = False
        if profile == DLOG_HDR and not self.common:
            profile = 0
        if profile in HDR_KEYS and profile in self.ids and self.hdr is not None:
            if self.hdr_pending is None:
                # Keep SDR visible while collecting the pool. Weston will
                # replace it when the first HLG frames arrive.
                self.hdr_pending = time.monotonic()
                self.next_pool_check = 0
            if self.update_hdr(profile):
                self.hdr_pending = time.monotonic()
                return True
            if time.monotonic() - self.hdr_pending > 3:
                raise OSError('HLG display handoff timed out')
            return False
        if self.hdr_pending is not None:
            if profile in TABLES:
                self.hdr.restore(keep_seen=True)
            else:
                self.hdr.restore()
            self.hdr_pending = None
        if profile in HDR_KEYS:
            profile = 0
        target = COMMON if profile == 1 and COMMON in self.ids and self.common else profile
        changes = {}
        for plane in PLANES:
            current, active = self.properties(plane)
            owned = current in (self.ids[1], self.ids[2], self.ids.get(COMMON))
            if not profile or not active:
                if owned:
                    # The compositor may have retired and recycled the old
                    # blob number. Restore only a verified flat table.
                    saved = self.original[plane]
                    try:
                        valid = digest(self.read(saved)) == FLAT
                    except (ValueError, OSError):
                        valid = False
                    changes[plane] = saved if valid else self.ids[0]
                continue
            if current == self.ids[target]:
                continue
            if not owned:
                if not current:
                    continue
                data = self.live_table(plane, current)
                if data is None:
                    return False
                current_hash = digest(data)
                if current_hash == ASSISTED:
                    self.stock_assist = True
                    continue
                if current_hash != FLAT:
                    continue  # never overwrite HLG or unknown color modes
                self.original[plane] = current
                if 0 not in self.ids:
                    self.make(0, data)
            changes[plane] = self.ids[target]
        if changes:
            try:
                self.apply(changes)
            except OSError:
                if profile or not self.ids.get(0):
                    raise
                self.apply({p: self.ids[0] for p in changes})
        return bool(profile and all(self.properties(p)[0] == self.ids[target] for p in PLANES))

    def close(self):
        try:
            if self.original or self.hdr_pending is not None:
                self.update(0)
        finally:
            for number in self.ids.values():
                self.destroy(self.own, number)
            for fd in (self.fd, self.own):
                if fd >= 0:
                    os.close(fd)


def watch_preview_lut(stop, log):
    directory = Path(__file__).parent
    if not (directory / 'dlog.vig').exists():
        return
    try:
        tables = load_tables(directory)
    except (OSError, ValueError) as exc:
        log(f'预览 LUT 未启用: {exc}')
        return
    common = directory / (COMMON + '.vig')
    if common.exists():
        try:
            if common.is_symlink() or common.stat().st_size != SIZE:
                raise ValueError('invalid D-Log monitor LUT')
            data = common.read_bytes()
            if digest(data) != COMMON_SHA256:
                raise ValueError('wrong D-Log monitor LUT')
            tables[COMMON] = data
        except (OSError, ValueError) as exc:
            log(f'共用取景输入未启用: {exc}')
    while not stop.is_set():
        device = None
        try:
            device = VideoPlanes()
            device.open(tables)
            for key, name, hashes in ((HDR, 'clog2-hdr', (CMT_HLG, CMT_HLG_DETAIL)),
                                      (DLOG_HDR, DLOG_HDR, (DLOG_HDR_SHA256,))):
                try:
                    device.enable_hdr(directory, key, name, hashes)
                except (OSError, ValueError, subprocess.SubprocessError) as exc:
                    log(f'{name} 预览未启用: {exc}')
            previous = 0
            heartbeat = 0
            last_request = 0
            attempts = 0
            mismatch = None
            next_observation = 0
            handoff_until = 0
            last_profile = 0
            while not stop.is_set():
                if time.monotonic() - heartbeat >= 1:
                    heartbeat = time.monotonic()
                    device.select_input()
                    READY.touch(mode=0o600)
                    if HDR in device.ids:
                        HDR_READY.touch(mode=0o600)
                    dlog_ready = RUNTIME / 'dlog-hdr-ready'
                    if device.common and DLOG_HDR in device.ids:
                        dlog_ready.touch(mode=0o600)
                    else:
                        dlog_ready.unlink(missing_ok=True)
                profile = intent(transition=True)
                live_flat = profile is LIVE_FLAT
                if live_flat:
                    profile = 0
                now = time.monotonic()
                if profile is None:
                    if mismatch is None:
                        mismatch = now
                    # One GUI worker can trail the other by a 500 ms poll.
                    # A stuck peer must still fail closed.
                    if now - mismatch < 0.75:
                        stop.wait(0.01)
                        continue
                    profile = 0
                else:
                    mismatch = None
                if profile != last_profile:
                    handoff_until = now + 0.35
                    last_profile = profile
                if device.hdr is not None:
                    # Turning restoration off does not change the camera pool.
                    # Keep learning only while both live Log markers exist.
                    if (profile in TABLES or live_flat) and now >= next_observation and device.hdr_pending is None:
                        try:
                            device.hdr.observe()
                        except OSError:
                            # Optional warmup must not tear down a working SDR LUT.
                            device.hdr.seen.clear()
                        next_observation = now + 0.12
                    elif not profile and not live_flat:
                        device.hdr.seen.clear()
                if profile or previous or device.original or device.hdr_pending is not None:
                    applied = profile if device.update(profile) else 0
                    # The native GUI can confirm D-Log M later than our first
                    # request. Ask it to exit again only when the measured
                    # hardware state actually shows the stock assist.
                    if profile and device.stock_assist and time.monotonic() - last_request > 0.7:
                        if attempts >= 3:
                            raise OSError('native display assist did not settle')
                        last_request = time.monotonic()
                        attempts += 1
                        READY.write_text(str(time.monotonic_ns()))
                    if applied or not profile:
                        attempts = 0
                    if applied != previous:
                        log(f'预览 LUT: {applied}')
                    previous = applied
                    if not profile:
                        device.original.clear()
                # Track the second output and any immediate Weston rewrite
                # at handoff speed, not the steady-state watchdog cadence.
                if now < handoff_until:
                    stop.wait(0.002)
                elif profile in HDR_KEYS and not previous:
                    stop.wait(0.015)
                else:
                    stop.wait(0.08 if profile or live_flat else 0.20)
        except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
            log(f'预览 LUT 暂停: {exc}')
        finally:
            HDR_READY.unlink(missing_ok=True)
            (RUNTIME / 'dlog-hdr-ready').unlink(missing_ok=True)
            READY.unlink(missing_ok=True)
            (RUNTIME / 'preview-clog2-input').unlink(missing_ok=True)
            if device is not None:
                try:
                    device.close()
                except (OSError, ValueError, KeyError) as exc:
                    log(f'预览 LUT 退出: {exc}')
        stop.wait(4)
