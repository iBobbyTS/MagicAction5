import ctypes as C
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
DONE = C.CFUNCTYPE(None, C.c_uint32, C.c_int)


class Preview(C.Structure):
    _fields_ = [('jpeg', C.c_void_p), ('size', C.c_size_t),
                ('width', C.c_uint32), ('height', C.c_uint32)]


class Request(C.Structure):
    _fields_ = [('path', C.c_char * 256)] + [
        (name, C.c_uint32) for name in ('source', 'width', 'height', 'format', 'rotation', 'reserved')
    ] + [('done', DONE)]


START = C.CFUNCTYPE(C.c_int, C.c_void_p)
SUBMIT = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_uint32, C.POINTER(Request))
GET = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_uint32, C.c_void_p)
PUT = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_uint32)


class Loader(C.Structure):
    _fields_ = [('start', START), ('submit', SUBMIT), ('get', GET), ('put', PUT), ('destroy', START)]


def jpeg(width, height):
    # Minimal JPEG marker sequence for parser tests, not fed to a JPEG decoder.
    return (b'\xff\xd8\xff\xc0' + struct.pack('>HBHHB', 17, 8, height, width, 3)
            + b'\x01\x22\x00\x02\x11\x01\x03\x11\x01'
            + b'\xff\xda\x00\x0c\x03\x01\x00\x02\x11\x03\x11\x00\x3f\x00'
            + b'\xff\x00\x21\xff\xd9')


def tiff(*images, endian='<'):
    pack = lambda fmt, *args: struct.pack(endian + fmt, *args)
    header = (b'II' if endian == '<' else b'MM') + pack('HI', 42, 8)
    data = bytearray(header + bytes(4096 - len(header)))
    for i, (w, h, payload, layout) in enumerate(images):
        offset = len(data)
        tags = [(254, 4, 1), (256, 4, w), (257, 4, h), (259, 3, 7), (262, 3, 6)]
        if layout == 'bayer':
            tags[-1] = (262, 3, 32803)
        if layout == 'interchange':
            tags += [(513, 4, offset), (514, 4, len(payload))]
        else:
            tags += [(273, 4, offset), (278, 4, h), (279, 4, len(payload))]
        if i == 0:
            tags += [(50706, 1, b'\x01\x04\0\0')]
            if len(images) > 1:
                tags += [(330, 4, 264)]
        entries = pack('H', len(tags))
        for tag, kind, val in sorted(tags):
            encoded = val if isinstance(val, bytes) else pack('H', val) + b'\0\0' if kind == 3 else pack('I', val)
            entries += pack('HHI', tag, kind, 4 if kind == 1 else 1) + encoded
        entries += pack('I', 8 if i else 0)  # SubIFD loops back to IFD0.
        data[8 + i*256:8 + i*256 + len(entries)] = entries
        data.extend(payload)
    return data


class DngPlaybackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory(prefix='dng-preview-test-')
        cls.addClassCleanup(folder.cleanup)
        cls.root = Path(folder.name).resolve()
        lib = cls.root / 'dng-preview.so'
        subprocess.run([os.environ.get('CC', 'cc'), '-shared', '-fPIC', '-pthread', '-O2', '-Wall', '-Wextra',
                        '-Werror', f'-DML_DNG_SCRATCH="{cls.root}"', 'gui/dng_preview.c',
                        'gui/dng_playback.c', 'gui/heic_playback.c', 'daemon/photo/heic/heif_preview.c',
                        '-ldl', '-o', str(lib)], cwd=ROOT, check=True)
        cls.lib = C.CDLL(str(lib))
        cls.lib.ml_dng_read_preview.argtypes = [C.c_int, C.POINTER(Preview)]
        cls.lib.ml_dng_wrap_loader.argtypes = [C.POINTER(C.c_void_p)]
        cls.lib.ml_dng_wrap_loader.restype = None
        cls.free = C.CDLL(None).free
        cls.free.argtypes = [C.c_void_p]
        cls.free.restype = None

    def read_preview(self, data):
        file = self.root / 'fixture.DNG'
        file.write_bytes(data)
        with file.open('rb') as f:
            out = Preview()
            if self.lib.ml_dng_read_preview(f.fileno(), C.byref(out)):
                self.assertFalse(out.jpeg)
                return None
        try:
            return out.width, out.height, C.string_at(out.jpeg, out.size)
        finally:
            self.free(out.jpeg)

    def test_largest_valid_preview_from_ifd0_and_subifd(self):
        brief, full = jpeg(160,120), jpeg(960,720)
        for endian in ('<', '>'):
            data = tiff((160,120,brief,'strip'), (960,720,full + bytes(500),'interchange'), endian=endian)
            self.assertEqual(self.read_preview(data), (960,720,full))
            self.assertEqual(self.read_preview(data[:-501]), (160,120,brief))

    def test_does_not_pass_raw_or_inconsistent_jpeg_to_stock_decoder(self):
        full = jpeg(960,720)
        for data in (tiff((960,720,full,'bayer')), tiff((959,720,full,'strip')),
                     tiff((960,720,full[:-2],'strip')), tiff((8192,720,full,'strip')),
                     tiff((960,720,full,'strip'))[:19]):
            self.assertIsNone(self.read_preview(data))

    def test_async_carrier_lifetime_and_passthrough(self):
        src = self.root / 'only-raw.DNG'
        full = jpeg(960,720)
        original = tiff((960,720,full,'strip'))
        src.write_bytes(original)
        requests, completions = [], []

        @SUBMIT
        def stock_submit(_, identifier, req):
            requests.append(Request.from_buffer_copy(req.contents))
            return -1001 if identifier == 23 else 0

        stock = Loader(START(lambda _: 0), stock_submit, GET(lambda *_: 0),
                       PUT(lambda *_: 0), START(lambda _: 0))
        obj = C.c_void_p(C.addressof(stock))
        self.lib.ml_dng_wrap_loader(C.byref(obj))
        loader = C.cast(obj, C.POINTER(Loader)).contents
        self.assertEqual(loader.start(obj), 0)
        done = DONE(lambda i, status: completions.append((i,status)))
        req = Request(os.fsencode(src), 0, 300, 220, 0, 1, 0, done)
        self.assertEqual(loader.submit(obj, 22, C.byref(req)), 0)
        request = requests[-1]
        carrier = Path(os.fsdecode(request.path))
        blob = carrier.read_bytes()
        self.assertEqual(blob[6:14], b'MPF\0II*\0')
        size, offset = struct.unpack_from('<II', blob, 104)
        self.assertEqual(blob[10+offset:10+offset+size], full)
        self.assertEqual((request.width, request.height, request.rotation), (300,220,1))
        request.done(22,1)
        self.assertFalse(carrier.exists())
        self.assertEqual(completions, [(22,1)])
        self.assertEqual(src.read_bytes(), original)
        self.assertEqual(loader.get(obj, 22, None), 0)
        self.assertEqual(loader.put(obj, 22), 0)
        self.assertEqual(loader.submit(obj, 23, C.byref(req)), -1001)
        self.assertFalse(Path(os.fsdecode(requests[-1].path)).exists())
        self.assertEqual(loader.submit(obj, 24, C.byref(req)), 0)
        pending = Path(os.fsdecode(requests[-1].path))
        self.assertTrue(pending.exists())
        self.assertEqual(loader.submit(obj, 24, C.byref(req)), -1001)
        req.source = 1
        self.assertEqual(loader.submit(obj, 26, C.byref(req)), -1001)
        for name in ('normal.JPG', 'clip.MP4'):
            req.path = os.fsencode(self.root / name)
            self.assertEqual(loader.submit(obj, 25, C.byref(req)), 0)
            self.assertEqual(bytes(requests[-1]), bytes(req))
        self.assertEqual(loader.destroy(obj), 0)
        self.assertFalse(pending.exists())


if __name__ == '__main__':
    unittest.main()
