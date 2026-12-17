import ctypes as C
import errno
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def box(kind, payload):
    return struct.pack('>I4s', 8 + len(payload), kind) + payload


def camera_heic(*, target=1, duplicate=False, width=320, outside=False):
    # Distinct source bytes let the test verify the primary extent is not used.
    primary_sample = b'primary data, never send it to the preview decoder'
    thumb = b'\x00\x00\x00\x03\x26\x01\xaa'
    exif = b'\0' * 4 + b'II*\0\x08\0\0\0' + b'\0' * 6
    ftyp = box(b'ftyp', b'heic' + b'\0' * 4 + b'mif1heic')
    full = b'\0' * 4
    arrays = b''.join(struct.pack('>BHHBB', t, 1, 2, t << 1, 1) for t in (32, 33, 34))
    hvcc = bytes([1] + [0] * 20 + [3, 3]) + arrays
    prop = box(b'ispe', struct.pack('>III', 0, 7296, 5472)) + box(b'hvcC', hvcc) + box(b'ispe', struct.pack('>III', 0, width, 240))
    assoc = full + struct.pack('>IHB BHB BB', 2, 1, 1, 0x81, 2, 2, 0x82, 0x83)
    thmb = box(b'thmb', struct.pack('>HHH', 2, 1, target))
    refs = full + thmb * (1 + duplicate) + box(b'cdsc', struct.pack('>HHH', 3, 1, 1))
    infos = full + struct.pack('>H', 3) + b''.join(
        box(b'infe', struct.pack('>IHH4s', 0x02000000, item, 0, kind) + b'\0')
        for item, kind in ((1, b'grid'), (2, b'hvc1'), (3, b'Exif')))
    def meta(start):
        locations = list(zip((1, 2, 3), (start, start + len(primary_sample), start + len(primary_sample) + len(thumb)),
                             (len(primary_sample), len(thumb), len(exif))))
        iloc = full + b'\x44\0' + struct.pack('>H', len(locations)) + b''.join(
            struct.pack('>HHHII', item, 0, 1, 1 if outside and item == 2 else offset, size)
            for item, offset, size in locations)
        return box(b'meta', full + box(b'pitm', full + b'\0\1') + box(b'iinf', infos) + box(b'iref', refs) +
                   box(b'iprp', box(b'ipco', prop) + box(b'ipma', assoc)) + box(b'iloc', iloc))
    start = len(ftyp) + len(meta(0)) + 8
    return ftyp + meta(start) + box(b'mdat', primary_sample + thumb + exif)


class Preview(C.Structure):
    _fields_ = [(name, kind) for name, kind in (
        ('width', C.c_uint32), ('height', C.c_uint32), ('item', C.c_uint32),
        ('primary_width', C.c_uint32), ('primary_height', C.c_uint32), ('tiff_offset', C.c_uint64),
        ('tiff_size', C.c_uint32), ('offset', C.c_uint64), ('size', C.c_uint32),
        ('config_size', C.c_uint16), ('config', C.c_ubyte * 2048))]


class SingleHeicPreviewTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = tempfile.TemporaryDirectory(prefix='heic-preview-test-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        lib = cls.root / 'heic-preview.so'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
                        'daemon/photo/heic/heif_preview.c', 'daemon/photo/heic/heif_capture.c',
                        '-o', str(lib)], cwd=ROOT, check=True)
        cls.lib = C.CDLL(str(lib))
        cls.lib.ml_heif_find_preview.argtypes = [C.c_int, C.POINTER(Preview)]
        cls.lib.ml_heif_preview_annexb.argtypes = [C.c_int, C.POINTER(Preview), C.POINTER(C.c_void_p), C.POINTER(C.c_size_t)]
        cls.free = C.CDLL(None).free
        cls.free.argtypes = [C.c_void_p]
        cls.free.restype = None

    def test_only_linked_thumbnail_is_in_the_decoder_packet(self):
        filename = self.root / 'fixture.HEIC'
        data = camera_heic()
        filename.write_bytes(data)
        with filename.open('rb') as f:
            preview = Preview()
            self.assertEqual(self.lib.ml_heif_find_preview(f.fileno(), C.byref(preview)), 0)
            self.assertEqual((preview.item, preview.width, preview.height), (2, 320, 240))
            self.assertEqual((preview.primary_width, preview.primary_height), (7296, 5472))
            self.assertEqual(data[preview.tiff_offset:preview.tiff_offset + 4], b'II*\0')
            packet = C.c_void_p()
            size = C.c_size_t()
            self.assertEqual(self.lib.ml_heif_preview_annexb(f.fileno(), C.byref(preview), C.byref(packet), C.byref(size)), 0)
            try:
                self.assertEqual(C.string_at(packet, size.value), bytes.fromhex('000000014001000000014201000000014401000000012601aa'))
            finally:
                self.free(packet)

    def test_native_writer_preserves_primary_and_exif_tail(self):
        # Flat synthetic 320x240 Main Still Picture, repeated as four tiles.
        annexb = bytes.fromhex(
            '0000000140010c01ffff0408000003009fa800000300003cba0240000000'
            '014201010408000003009fa800000300003ca00a080f165ba924caf01680'
            '80000003008000000c84000000014401c172b062400000012801af721709'
            '3ceb0201ffedd1fff6648ff4375454611ee496ee00e8033824e0a5bd1590'
            '16e0af1389c89303346500002920870000030000030007f8')
        tiff = b'II*\0\x08\0\0\0' + b'\0' * 6
        path = self.root / 'native-writer.HEIC'
        libc = C.CDLL(None)
        libc.fopen.argtypes = (C.c_char_p, C.c_char_p)
        libc.fopen.restype = C.c_void_p
        libc.fclose.argtypes = (C.c_void_p,)
        libc.fclose.restype = C.c_int
        class Tile(C.Structure):
            _fields_ = [('annexb', C.c_char_p), ('bytes', C.c_size_t)]
        tile = Tile(annexb, len(annexb))
        tiles = (Tile * 4)(tile, tile, tile, tile)
        writer = self.lib.ml_heif_write_grid_thumbnail
        writer.argtypes = (C.c_void_p, C.POINTER(Tile), C.c_uint, C.c_uint, C.c_uint, C.c_uint,
                           C.c_uint, C.c_char_p, C.c_size_t, C.POINTER(Tile))
        out = libc.fopen(os.fsencode(path), b'wb')
        self.assertTrue(out)
        try:
            self.assertEqual(writer(out, tiles, 2, 2, 640, 480, 0, tiff, len(tiff), C.byref(tile)), 0)
        finally:
            self.assertEqual(libc.fclose(out), 0)
        data = path.read_bytes()
        self.assertTrue(data.endswith(b'\0' * 4 + tiff))
        with path.open('rb') as f:
            preview = Preview()
            self.assertEqual(self.lib.ml_heif_find_preview(f.fileno(), C.byref(preview)), 0)
        self.assertEqual((preview.width, preview.height, preview.primary_width, preview.primary_height),
                         (320, 240, 640, 480))
        self.assertEqual((preview.tiff_offset, preview.tiff_size), (len(data) - len(tiff), len(tiff)))
        self.assertEqual(preview.offset + preview.size, preview.tiff_offset - 4)

        # 64 Main10 tiles plus grid, Exif, gain, tmap and 8-bit thumbnail:
        # all 69 item extents must be distinct and in bounds. Flat x265 fixtures.
        main = bytes.fromhex(
            '0000000140010c01ffff0408000003009da800000300001eba0240000000014201010408000003009da800000300001e'
            'a0142079365ba924caf016808000000300800000030084000000014401c172b022400000012801af78eb0201fff8b5d4'
            '3a2a308f724b9362410600000300e9000003024c2420')
        gain = bytes.fromhex(
            '0000000140010c01ffff0408000003009da800000300003cba0240000000014201010408000003009da800000300003c'
            'a00a080f1365ba924caf0168080000030008000003000840000000014401c172b022400000012801af78eb0201fff8b5'
            'd43a2a308f724b770074019c0a90d400000300000300000300000300000300043c')
        grid = (Tile * 64)(*[Tile(main, len(main))] * 64)
        hdr = self.lib.ml_heif_write_hdr_grid
        hdr.argtypes = (*writer.argtypes, C.POINTER(Tile))
        gain_tile = Tile(gain, len(gain))
        hdr_path = self.root / 'gain-preview.HEIC'
        handle = libc.fopen(os.fsencode(hdr_path), b'wb')
        self.assertTrue(handle)
        try:
            self.assertEqual(hdr(handle, grid, 8, 8, 1280, 960, 0, tiff, len(tiff),
                                 C.byref(gain_tile), C.byref(tile)), 0)
        finally:
            self.assertEqual(libc.fclose(handle), 0)
        with hdr_path.open('rb') as f:
            self.assertEqual(self.lib.ml_heif_find_preview(f.fileno(), C.byref(preview)), 0)
        self.assertEqual((preview.width, preview.height, preview.primary_width, preview.primary_height),
                         (320, 240, 1280, 960))
        self.assertEqual(preview.offset + preview.size, preview.tiff_offset - 4)
        data = hdr_path.read_bytes()
        self.assertIn(b'tmap', data)
        self.assertIn(b'altr', data)
        self.assertEqual(data.count(b'pixi'), 2)
        at = data.index(b'iloc') + 10
        self.assertEqual(struct.unpack_from('>H', data, at)[0], 69)
        cursor = data.index(b'mdat') + 4
        for index in range(69):
            item, _, extents, offset, size = struct.unpack_from('>HHHII', data, at+2+14*index)
            self.assertEqual((item, extents, offset), (index+1, 1, cursor))
            self.assertGreater(size, 0)
            cursor += size
        self.assertEqual(cursor, len(data))

    def test_invalid_or_missing_thumbnail_does_not_fall_back_to_primary(self):
        path = self.root / 'bad.HEIC'
        for options, code in (({'target': 3}, -errno.ENOENT), ({'duplicate': True}, -errno.EINVAL),
                              ({'width': 960}, -errno.EINVAL), ({'outside': True}, -errno.EINVAL)):
            with self.subTest(options=options):
                path.write_bytes(camera_heic(**options))
                with path.open('rb') as f:
                    preview = Preview()
                    self.assertEqual(self.lib.ml_heif_find_preview(f.fileno(), C.byref(preview)), code)
                    self.assertEqual(preview.size, 0)
