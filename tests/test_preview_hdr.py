import ctypes as C
import hashlib
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

from daemon.video.color import preview_hdr as meta, preview_lut as lut


class PreviewHDR(unittest.TestCase):
    def test_only_two_flat_clog2_requests(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(lut, 'RUNTIME', Path(folder)):
            root = Path(folder)
            for side in ('front', 'rear'):
                (root / ('preview-' + side)).write_text(f'{os.getpid()} 1 3')
            (root / 'armed').write_text('["dlog",61,"1010000000"]')
            self.assertEqual(lut.intent(), 0)
            (root / 'armed').write_text('["clog2",0,"1010000000"]')
            self.assertEqual(lut.intent(), lut.HDR)
            for request in ('1 2', '2 3', '1 4', '1 0'):
                (root / 'preview-front').write_text(f'{os.getpid()} {request}')
                self.assertEqual(lut.intent(), 0)

    def test_matches_captured_metadata_and_never_claims_foreign_pages(self):
        self.assertEqual(hashlib.sha256(meta.LOG).hexdigest(),
                         'd3526dd8ccd8daa3fa9176604ece5d7a2bd614fd97129b45f18018a7106b972a')
        self.assertEqual(hashlib.sha256(meta.HLG).hexdigest(),
                         'f8e9c0b8f72bf3e4ade9ddaa8996f7fc46c0f39309597614a77d6df0c106d9a0')
        page = C.create_string_buffer(meta.LOG, meta.SIZE)
        addr = C.addressof(page)
        self.assertTrue(meta._replace(addr, meta.LOG, meta.HLG))
        self.assertEqual(page.raw, meta.HLG)
        page[400] = 1
        self.assertFalse(meta._replace(addr, meta.HLG, meta.LOG))
        self.assertEqual(page.raw[48], 18)

    @staticmethod
    def _fake_pool(folder, count):
        pool = meta.ViewfinderHLG.__new__(meta.ViewfinderHLG)
        pool.camera, pool.weston = Path('/proc/25'), Path('/proc/26')
        pool.seen, pool.maps, pool.lib = set(), {}, Mock()
        pool.owned = False
        pool.journal = Path(folder) / 'hdr-pool'
        buffers = [C.create_string_buffer(meta.LOG, meta.SIZE) for _ in range(count)]
        pool._map = lambda inode, fd: pool.maps.update({inode: C.addressof(buffers[inode])})
        return pool, buffers

    def test_only_tag_displayed_pool_and_restore_when_released(self):
        with tempfile.TemporaryDirectory() as folder:
            pool, buffers = self._fake_pool(folder, 12)
            camera = dict(enumerate(buffers))
            displayed = {i: i+10 for i in range(9)}
            with patch.object(meta, '_metadata', lambda p: camera if p == pool.camera else displayed):
                self.assertFalse(pool.enter(lambda: True))
                displayed.clear()
                displayed[9] = 90
                self.assertFalse(pool.enter(lambda: False))
                self.assertTrue(all(b.raw == meta.LOG for b in buffers))
                displayed.update({i: i+10 for i in range(10)})
                # Ten is not proof of completeness: the camera has more pages.
                with patch.object(meta.time, 'monotonic', return_value=pool.last_arrival + 0.1):
                    self.assertFalse(pool.enter(lambda: True))
                with patch.object(meta.time, 'monotonic', return_value=pool.last_arrival + 0.6):
                    self.assertFalse(pool.enter(lambda: False))
                    self.assertTrue(pool.enter(lambda: True))
                self.assertTrue(all(b.raw == meta.HLG for b in buffers[:10]))
                self.assertTrue(all(b.raw == meta.LOG for b in buffers[10:]))
                # A late frame enters rotation after the first successful handoff.
                displayed.clear()
                displayed[10] = 99
                self.assertTrue(pool.enter(lambda: True))
                self.assertTrue(pool.journal.exists())
                self.assertTrue(all(b.raw == meta.HLG for b in buffers[:-1]))
                self.assertEqual(buffers[-1].raw, meta.LOG)
                pool.restore()
                self.assertTrue(all(b.raw == meta.LOG for b in buffers))
                self.assertFalse(pool.journal.exists())

    def test_all_eleven_displayed_before_entry_are_claimed_together(self):
        with tempfile.TemporaryDirectory() as folder:
            pool, buffers = self._fake_pool(folder, 11)
            camera = dict(enumerate(buffers))
            displayed = dict(camera)
            displayed.pop(4)
            with patch.object(meta, '_metadata', lambda p: camera if p == pool.camera else displayed):
                self.assertFalse(pool.enter(lambda: True))
                self.assertTrue(all(b.raw == meta.LOG for b in buffers))
                displayed.clear()
                displayed[4] = 100
                self.assertTrue(pool.enter(lambda: True))
                self.assertTrue(all(b.raw == meta.HLG for b in buffers))
                self.assertEqual(set(pool.journal.read_text().split()[1:]), set(map(str, camera)))
                pool.restore()
                self.assertTrue(all(b.raw == meta.LOG for b in buffers))

    def test_wait_for_both_native_hlg_tables_then_release_on_exit(self):
        device = lut.VideoPlanes.__new__(lut.VideoPlanes)
        device.hdr = Mock()
        device.hdr_pending = None
        device.ids, device.original = {1: 901, 2: 902, 3: 903}, {}
        planes = {115: 17, 118: 42}
        device.properties = lambda p: (planes[p], True)
        device.read = lambda n: b'stock-hlg' if n == 17 else b'foreign'
        device.apply = Mock(side_effect=planes.update)
        with patch.object(lut, 'NATIVE_HLG', lut.digest(b'stock-hlg')), patch.object(lut, 'intent', return_value=3):
            self.assertFalse(device.update(3))
            device.apply.assert_not_called()
            planes[118] = 17
            self.assertTrue(device.update(3))
            device.apply.assert_called_once_with({115: 903, 118: 903})
            self.assertTrue(device.update(3))
            device.update(0)
            device.hdr.restore.assert_called_once()
            self.assertIsNone(device.hdr_pending)
