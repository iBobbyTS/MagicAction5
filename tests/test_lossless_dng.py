import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from daemon.photo.heic import heif_dng as dng, heif_service as service


ROOT = Path(__file__).resolve().parents[1]


def decode_tile(stream):
    # Independent SOF3 reader for the two-column CFA layout used here.
    assert stream[:6] == bytes.fromhex('ffd8ffc3000e') and stream[6] == 14
    rows, pairs = struct.unpack_from('>HH', stream, 7)
    assert stream[18:23] == bytes.fromhex('ffc4002200')
    codes = {}
    code = 0
    pos = 39
    for length, count in enumerate(stream[23:39], 1):
        code <<= 1
        for _ in range(count):
            assert code < (1 << length) - 1
            codes[length, code] = stream[pos]
            code += 1
            pos += 1
    assert stream[pos:pos+12] == bytes.fromhex('ffda000a0201000200010000')
    assert stream[-2:] == bytes.fromhex('ffd9')
    body = stream[pos+12:-2].replace(bytes.fromhex('ff00'), bytes([255]))
    bits = iter((b >> i) & 1 for b in body for i in range(7, -1, -1))
    result = []
    for y in range(rows):
        for x in range(pairs * 2):
            code = 0
            for length in range(1, 17):
                code = 2 * code + next(bits)
                if (length, code) in codes:
                    break
            k = codes[length, code]
            value = 0
            for _ in range(k):
                value = 2 * value + next(bits)
            if k and value < (1 << (k - 1)):
                value -= (1 << k) - 1
            predictor = result[-2] if x >= 2 else result[-pairs * 2] if y else 8192
            result.append(predictor + value)
    assert all(bits)
    return result


class LosslessDng(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.lib = Path(tmp.name) / 'lossless.so'
        subprocess.run(['cc', '-std=c11', '-O2', '-shared', '-fPIC', '-o', str(cls.lib),
                        str(ROOT / 'daemon/photo/raw/dng_lossless.c')], check=True)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.raw = self.folder / 'capture.raw'
        settings = patch.multiple(service, PACKER=self.lib, PHOTO_ENCODING=(4, 1))
        settings.start()
        self.addCleanup(settings.stop)
        self.samples = [(i * 13 + i // 32) % 16384 for i in range(32 * 96)]
        self.samples[0:8] = [0, 16383, 16383, 0, 0, 0, 0, 0]
        self.samples[48*32:48*32+4] = [8192, 8192, 8191, 8193]
        self.record = {'awb': (1, 1, 1), 'predictive': 1, 'adrc': 1}

    def prepare(self, stream, **opts):
        self.pixels = struct.pack('<3072H', *self.samples)
        os.pwrite(stream.fileno(), self.pixels, dng.HEADER_BYTES)
        return service.prepare_dng(self.raw, stream.fileno(), self.folder, (32, 96), self.record,
                                   {}, {}, (1,) * 663, **opts)

    @staticmethod
    def directory(data, at):
        entries = dng.entries(data, '<', at, len(data))
        def numbers(tag):
            kind, count, offset = entries[tag]
            fmt = '<' + {3:'H', 4:'I'}[kind] * count
            if struct.calcsize(fmt) > 4:
                offset, = struct.unpack_from('<I', data, offset)
            return struct.unpack_from(fmt, data, offset)
        return numbers

    def test_heic_pair_publishes_lossless_raw_or_intact_linear_fallback(self):
        # Exercise both ways the Bayer frame reaches the HEIC publisher:
        # immediately, or from the encoder callback after a deferred receipt.
        for label, enabled, deferred in (("on", 1, False), ("late", 1, True),
                                         ("off", 0, False), ("overflow", 1, True)):
            with self.subTest(label=label):
                folder = self.folder / label
                folder.mkdir()
                output = folder / "shot.HEIC"
                source = folder / "capture.raw"
                samples = self.samples.copy()
                if label == "overflow":
                    samples[-1] = 65535
                pixels = struct.pack("<3072H", *samples)
                source.write_bytes(bytes(dng.HEADER_BYTES) + pixels.ljust(8192, b"\0"))
                info = source.stat()
                result = ((info.st_dev, info.st_ino, 1), (1,) * 663)
                preview = ((b"screen", 960, 720), (b"thumb", 160, 120))

                def encode(frame, dest, *args, finish_raw, **kwargs):
                    if finish_raw:
                        finish_raw()
                    dest.write_bytes(b"heic")
                    return dest

                service.set_photo_encoding(4, enabled)
                with (patch.object(service, "DIRECT_RAW", source),
                      patch.object(service, "disk_mount_id", return_value=1),
                      patch.object(service, "direct_receipt", return_value=b"profile"),
                      patch.object(dng, "parse_calibration", return_value={}),
                      patch.object(service, "capture_exif_fields", return_value={}),
                      patch.object(service, "encode_dng_preview", return_value=preview),
                      patch.object(service, "wait_for_direct_raw", return_value=result),
                      patch.object(service, "publish_native_still", side_effect=encode)):
                    service.publish_direct_heic(folder / "frame", output, (32, 96), self.record, None,
                                                raw_result=None if deferred else result,
                                                raw_deadline=1 if deferred else None)
                self.assertEqual(output.read_bytes(), b"heic")
                data = output.with_suffix(".DNG").read_bytes()
                self.assertTrue(data.endswith(b"thumbscreen"))
                cfa = self.directory(data, self.directory(data, 8)(330)[0])
                if label in ("on", "late"):
                    self.assertEqual(cfa(259), (7,))
                    decoded = []
                    for offset, size in zip(cfa(324), cfa(325)):
                        decoded.extend(decode_tile(data[offset:offset + size]))
                    self.assertEqual(decoded, samples)
                else:
                    self.assertEqual(cfa(259), (1,))
                    offset, = cfa(273)
                    self.assertEqual(data[offset:offset + len(pixels)], pixels)

    def test_full_width_tiles_and_unchanged_two_jpegs(self):
        thumb, preview = b'thumbnail', b'screen-preview'
        with self.raw.open('x+b') as raw, self.prepare(raw, thumbnail=(thumb, 160, 120),
                                                        preview=(preview, 960, 720)) as (path, embedded):
            self.assertTrue(embedded)
            self.assertNotEqual(path, self.raw)
            self.assertEqual(self.raw.read_bytes()[8192:], self.pixels)
            data = path.read_bytes()
        self.assertFalse(path.exists())
        root = self.directory(data, 8)
        cfa, view = (self.directory(data, at) for at in root(330))
        self.assertEqual((cfa(258), cfa(259), cfa(322), cfa(323)), ((14,), (7,), (32,), (48,)))
        self.assertEqual(cfa(324), (8192, 8192 + cfa(325)[0]))
        samples = []
        for off, size in zip(cfa(324), cfa(325)):
            samples.extend(decode_tile(data[off:off+size]))
        self.assertEqual(samples, self.samples)
        end = 8192 + sum(cfa(325))
        self.assertEqual((root(273), view(273)), ((end,), (end + len(thumb),)))
        self.assertEqual(data[end:], thumb + preview)

    def test_out_of_range_second_tile_falls_back_without_clipping(self):
        self.samples[-1] = 65535
        events = []
        with self.raw.open('x+b') as raw, self.prepare(raw, log=events.append) as (path, embedded):
            self.assertFalse(embedded)
            self.assertEqual(path, self.raw)
            self.assertEqual(path.read_bytes()[8192:], self.pixels)
            self.assertEqual(list(self.folder.iterdir()), [self.raw])
        self.assertEqual(len(events), 1)

    def test_disabled_never_calls_codec(self):
        service.set_photo_encoding(4, 0)
        with patch.object(dng, 'compress_tiles') as encode, self.raw.open('x+b') as raw:
            with self.prepare(raw) as (path, _):
                self.assertEqual(path, self.raw)
                self.assertEqual(path.read_bytes()[8192:], self.pixels)
            encode.assert_not_called()

    def test_reader_rejects_short_source_and_same_file(self):
        with self.raw.open('x+b') as raw, tempfile.TemporaryFile() as target:
            for dest in (target, raw):
                with self.assertRaises(OSError):
                    dng.compress_tiles(self.lib, raw.fileno(), dest.fileno(), (32, 96))
            self.assertEqual(self.raw.stat().st_size, 0)
