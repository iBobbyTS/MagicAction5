import itertools
import struct
import unittest
from unittest.mock import patch, Mock
from pathlib import Path
import os
import tempfile

from daemon.video.color import preview_lut as preview

from tools.preview_lut import sample_cube, pack_vig


def gradient(size):
    yield 'TITLE "RGB axes"'
    yield f'LUT_3D_SIZE {size}'
    yield 'DOMAIN_MIN 0 0 0'
    yield 'DOMAIN_MAX 1 1 1'
    for b, g, r in itertools.product(range(size), repeat=3):
        yield f'{r/(size-1)} {g/(size-1)} {b/(size-1)} # R changes fastest'


class DisplayHandoff(unittest.TestCase):
    def test_require_matching_gui_requests_and_active_profile(self):
        with tempfile.TemporaryDirectory() as root, patch.object(preview, 'RUNTIME', Path(root)):
            root = Path(root)
            self.assertEqual(preview.intent(), 0)
            (root/'armed').write_text('["clog2",61,"1010000000"]')
            for side in ('front', 'rear'):
                (root/('preview-' + side)).write_text(f'{os.getpid()} 1 2')
            self.assertEqual(preview.intent(), 2)
            for request in ('1 1 2', '23 1', 'invalid', f'{os.getpid()} 2 2', f'{os.getpid()} 1 1'):
                (root/'preview-front').write_text(request)
                self.assertEqual(preview.intent(), 0)
            (root/'preview-rear').write_text(f'{os.getpid()} 1 1')
            self.assertEqual(preview.intent(), 0)
            (root/'armed').write_text('["dlog",61,"1010000000"]')
            self.assertEqual(preview.intent(), 1)

    def test_owns_only_known_flat_planes_and_restores_only_its_own_changes(self):
        device = preview.VideoPlanes.__new__(preview.VideoPlanes)
        device.original = {}
        device.ids = {1: 901, 2: 902, 0: 900}
        planes = {115: 17, 118: 18}
        device.properties = lambda plane: (planes[plane], True)
        device.read = lambda n: b'foreign' if n == 42 else b'flat'
        device.apply = Mock(side_effect=planes.update)
        with patch.object(preview, 'FLAT', preview.digest(b'flat')):
            self.assertTrue(device.update(2))
            self.assertEqual(planes, {115: 902, 118: 902})
            self.assertTrue(device.update(2))
            self.assertEqual(device.apply.call_count, 1)
            self.assertTrue(device.update(1))
            self.assertEqual(device.original, {115: 17, 118: 18})
            planes[118] = 42
            self.assertFalse(device.update(2))
            self.assertEqual(planes, {115: 902, 118: 42})
            self.assertFalse(device.update(0))
            self.assertEqual(planes, {115: 17, 118: 42})

    def test_wrong_table_is_rejected_before_display_access(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root)/'dlog.vig').write_bytes(bytes(preview.SIZE))
            with self.assertRaises(ValueError):
                preview.load_tables(Path(root))


class PreviewLut(unittest.TestCase):
    def test_banks_and_grid_axes(self):
        data = pack_vig(sample_cube(gradient(33)))
        self.assertEqual(data, pack_vig(sample_cube(gradient(65))))
        self.assertEqual(len(data), 39536)
        self.assertEqual(data[:204], bytes(8) + bytes([1]) + bytes(195))
        banks = [list(struct.iter_unpack('<II', data[204+i*9832:204+(i+1)*9832])) for i in range(4)]
        flat = list(itertools.chain.from_iterable(zip(*banks)))
        self.assertEqual(flat[16], (0, 1023))
        self.assertEqual(flat[16*17], (1023 << 16, 0))
        self.assertEqual(flat[16*289], (1023, 0))
        self.assertEqual(flat[2456], (512 << 16 | 512, 512))
        self.assertEqual(flat[4912], (1023 << 16 | 1023, 1023))
        self.assertEqual(flat[4913:], [(0, 0)] * 3)
        self.assertEqual(data[-4:], bytes(4))

    def test_rejects_non_cube_trailing_entries_and_invalid_unsampled_nodes(self):
        for lines in ([], ['LUT_3D_SIZE 33'], ['LUT_3D_SIZE 32'], ['LUT_1D_SIZE 17'],
                      ['DOMAIN_MAX 2 2 2'], ['LUT_3D_SIZE 33', '0 0 0', '0 nan 1'],
                      ['LUT_3D_SIZE 33', '0 0 0', '2 0 1'], [*gradient(17), '0 0 0']):
            with self.assertRaises(ValueError):
                sample_cube(lines)
