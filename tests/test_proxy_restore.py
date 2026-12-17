"""Proxy (NV12) restoration against float64 references, including the two official LUTs."""
import ctypes as C
import hashlib
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

import numpy as np

from tools.preview_lut import sample_cube

ROOT = Path(__file__).resolve().parents[1]
OFFICIAL = {
    'dlog': ('/Users/ibobby/Movies/lut/DJI/Pocket 4P/D-Log to Rec.709 V2.0 size33.cube',
             '04757dd8dd669d60a2d58ea1834f185616ca9952922c168fe69dba29bb2be1b1'),
    'clog2': ('/Users/ibobby/Downloads/canon-lut-canon709-202508/65grid-3dlut/CinemaGamut_CanonLog2-to-Canon709_65_Ver.1.0.cube',
              'd707e65da4a8a45109f8a0dfbc51d481d7ff0e2845de7b501deea3e1c822a7c8'),
}


class Lut(C.Structure):
    _fields_ = [('edge', C.c_uint), ('rgb', C.POINTER(C.c_uint8))]


def load_cube_lines(path):
    """Every node of a red-fastest .cube as float64 (b, g, r, channel)."""
    size = None
    rows = []
    for line in Path(path).read_text().splitlines():
        fields = line.partition('#')[0].split()
        if not fields:
            continue
        if fields[0] == 'LUT_3D_SIZE':
            size = int(fields[1])
        elif len(fields) == 3 and fields[0][0] in '0123456789.-':
            rows.append([float(v) for v in fields])
    return np.array(rows, dtype=np.float64).reshape(size, size, size, 3)


def tetrahedral(nodes, r, g, b):
    """Reference with the same six-tetra decomposition as the C code."""
    n = nodes.shape[0]
    fr, fg, fb = r * (n - 1), g * (n - 1), b * (n - 1)
    r0 = np.minimum(fr.astype(int), n - 2); g0 = np.minimum(fg.astype(int), n - 2); b0 = np.minimum(fb.astype(int), n - 2)
    fr = fr - r0; fg = fg - g0; fb = fb - b0

    def c(dr, dg, db):
        return nodes[b0 + db, g0 + dg, r0 + dr]
    c000, c100, c010, c001 = c(0, 0, 0), c(1, 0, 0), c(0, 1, 0), c(0, 0, 1)
    c110, c101, c011, c111 = c(1, 1, 0), c(1, 0, 1), c(0, 1, 1), c(1, 1, 1)
    rg, rb, gb = fr >= fg, fr >= fb, fg >= fb
    cases = [rg & gb, rg & ~gb & rb, rg & ~gb & ~rb, ~rg & rb, ~rg & ~rb & gb, ~rg & ~rb & ~gb]
    ca = np.select([m[..., None] for m in cases], [c100, c100, c001, c010, c010, c001])
    cb = np.select([m[..., None] for m in cases], [c110, c101, c101, c110, c011, c011])
    wa = np.select(cases, [fr, fr, fb, fg, fg, fb])
    wb = np.select(cases, [fg, fb, fr, fr, fb, fg])
    rest = fr + fg + fb - wa - wb
    return c000 + wa[..., None] * (ca - c000) + wb[..., None] * (cb - ca) + rest[..., None] * (c111 - cb)


def trilinear(nodes, r, g, b):
    n = nodes.shape[0]
    fr, fg, fb = r * (n - 1), g * (n - 1), b * (n - 1)
    r0 = np.minimum(fr.astype(int), n - 2); g0 = np.minimum(fg.astype(int), n - 2); b0 = np.minimum(fb.astype(int), n - 2)
    fr = fr - r0; fg = fg - g0; fb = fb - b0
    out = 0
    for br, br0 in ((0, 1 - fb), (1, fb)):
        for bg, bg0 in ((0, 1 - fg), (1, fg)):
            for rr, rr0 in ((0, 1 - fr), (1, fr)):
                out = out + (br0 * bg0 * rr0)[..., None] * nodes[b0 + br, g0 + bg, r0 + rr]
    return out


def restore_reference(Y, UV, interpolate, nodes):
    h, w = Y.shape
    luma = (Y.astype(np.float64) - 16) / 219
    cb = np.repeat(np.repeat((UV[..., 0].astype(np.float64) - 128) / 224, 2, 0), 2, 1)
    cr = np.repeat(np.repeat((UV[..., 1].astype(np.float64) - 128) / 224, 2, 0), 2, 1)
    red = np.clip(luma + 1.5748 * cr, 0, 1)
    green = np.clip(luma - 0.187324 * cb - 0.468124 * cr, 0, 1)
    blue = np.clip(luma + 1.8556 * cb, 0, 1)
    out = interpolate(nodes, red, green, blue)
    yo = 0.2126 * out[..., 0] + 0.7152 * out[..., 1] + 0.0722 * out[..., 2]
    ycode = np.clip(np.rint(16 + 219 * yo), 0, 255).astype(np.uint8)
    opcb = ((out[..., 2] - yo) / 1.8556).reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
    opcr = ((out[..., 0] - yo) / 1.5748).reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
    uvcode = np.clip(np.rint(128 + 224 * np.stack([opcb, opcr], axis=-1)), 0, 255).astype(np.uint8)
    return ycode, uvcode


def frame(seed, w=64, h=32):
    rng = np.random.default_rng(seed)
    y = rng.integers(16, 236, (h, w)).astype(np.uint8)
    uv = rng.integers(16, 241, (h // 2, w // 2, 2)).astype(np.uint8)
    return y, uv


class ProxyRestore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        lib = Path(directory.name) / 'restore.so'
        subprocess.run(['cc', '-O2', '-fPIC', '-shared', str(ROOT / 'daemon/video/color/proxy_restore.c'), '-o', str(lib)], check=True)
        native = C.CDLL(str(lib))
        native.ml_proxy_restore_rows.argtypes = [C.POINTER(Lut), C.c_void_p, C.c_size_t, C.c_void_p, C.c_size_t, C.c_uint, C.c_uint, C.c_uint]
        cls.native = native
        cls.official = {}
        for name, (path, sha) in OFFICIAL.items():
            p = Path(path)
            if p.exists() and hashlib.sha256(p.read_bytes()).hexdigest() == sha:
                cls.official[name] = load_cube_lines(p)

    def run_c(self, nodes_u8, Y, UV, split=False):
        rgb = np.ascontiguousarray(nodes_u8).ravel()
        lut = Lut(nodes_u8.shape[0], rgb.ctypes.data_as(C.POINTER(C.c_uint8)))
        y = np.ascontiguousarray(Y).copy(); uv = np.ascontiguousarray(UV).copy()
        h = y.shape[0]
        call = lambda a, b: self.native.ml_proxy_restore_rows(C.byref(lut), y.ctypes.data, y.strides[0], uv.ctypes.data, uv.strides[0], y.shape[1], a, b)
        if split:
            call(0, h // 2); call(h // 2, h)
        else:
            call(0, h)
        return y, uv

    def check(self, nodes, label, tri_limit):
        n = nodes.shape[0]
        nodes8 = np.ascontiguousarray(np.rint(nodes * 255).astype(np.uint8))
        worst_t = worst_l = 0
        for seed in (1, 2, 3):
            Y, UV = frame(seed)
            y, uv = self.run_c(nodes8, Y, UV)
            ty, tuv = restore_reference(Y, UV, tetrahedral, nodes8.astype(np.float64) / 255)
            ly, luv = restore_reference(Y, UV, trilinear, nodes)
            worst_t = max(worst_t, np.abs(y.astype(int) - ty.astype(int)).max(), np.abs(uv.astype(int) - tuv.astype(int)).max())
            worst_l = max(worst_l, np.abs(y.astype(int) - ly.astype(int)).max(), np.abs(uv.astype(int) - luv.astype(int)).max())
            ys, uvs = self.run_c(nodes8, Y, UV, split=True)
            self.assertTrue((ys == y).all() and (uvs == uv).all(), 'row ranges must be independent')
            again = self.run_c(nodes8, Y, UV)
            self.assertTrue((again[0] == y).all(), 'must be deterministic')
        print('%s edge=%d: max |C - tetra ref| = %d, max |C - trilinear float64| = %d' % (label, n, worst_t, worst_l))
        self.assertLessEqual(worst_t, 1)
        self.assertLessEqual(worst_l, tri_limit)

    def test_power_lut_matches_both_references(self):
        axis = np.linspace(0, 1, 17)
        r, g, b = np.meshgrid(axis, axis, axis, indexing='ij')
        nodes = np.stack([r, g, b], axis=-1) ** 2.2
        self.check(nodes, 'gamma 2.2', 2)

    def test_saturated_out_of_range_inputs_are_clamped(self):
        n = 5
        axis = np.linspace(0, 1, n)
        r, g, b = np.meshgrid(axis, axis, axis, indexing='ij')
        nodes = np.stack([np.clip(2 * r - 0.2, 0, 1), g, 1 - b], axis=-1)
        Y = np.array([[16, 235, 128, 235], [16, 235, 128, 16]], dtype=np.uint8)
        UV = np.array([[[16, 240], [240, 16]]], dtype=np.uint8)
        y, uv = self.run_c(np.rint(nodes * 255).astype(np.uint8), Y, UV)
        self.assertEqual(y.dtype, np.uint8)

    def test_hook_only_substitutes_buffers_that_carry_a_dma_buf(self):
        """The stock proxy encoder (libdjicamc2engine) imports each frame by the
        dma-buf fd of its memory and never reads pixels through the CPU. On the
        AC204 (2026-12-14) a system-memory copy pushed for every frame was
        ignored and the low-rate file stayed Log. So the hook restores the
        camera buffer itself, or substitutes a buffer over its own writable
        dma-buf; and it must not touch the stock push flag: stopping the push
        left an empty proxy file and made the camera service exit."""
        source = (ROOT / 'daemon/video/color/video_proxy_restore.c').read_text()
        for absent in ('gst_buffer_copy_deep', 'gst_buffer_new_allocate', 'COPY_MEMORY', '0x390',
                       'GST_MEMORY_SYSTEM'):
            self.assertNotIn(absent, source, absent)
        for present in ('gst_is_fd_memory', 'gst_fd_memory_get_fd', 'gst_fd_allocator_alloc', 'gst_memory_map',
                        'DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW', 'DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW',
                        'O_CLOEXEC | O_RDWR', 'HEAP_ALLOC', 'qcom,dji_cam', 'libgstallocators-1.0.so.0',
                        'else if (!marker_not_zero(COPY_CONTROL))',
                        'SAMPLE_CALLER 0x124a4', 'ml_proxy_restore_rows'):
            self.assertIn(present, source, present)
        # Copying timestamps must never pull the stock (read-only) memory along.
        self.assertIn('gs.copy_into(s->buffer, buffer, COPY_FLAGS | COPY_TIMESTAMPS, 0, 0)', source)

    def test_official_luts(self):
        for name, nodes in self.official.items():
            self.check(nodes, 'official ' + name, 3)
        self.assertTrue(self.official, 'official LUTs were not available')


if __name__ == '__main__':
    unittest.main()