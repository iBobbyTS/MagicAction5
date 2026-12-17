import ctypes as C
import hashlib
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

from daemon.video.color import preview_hdr as meta, preview_lut as lut


class PreviewHDR(unittest.TestCase):
    def test_hdr_requires_two_flat_requests_and_dlog_capability(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(lut, 'RUNTIME', Path(folder)):
            root = Path(folder)
            for side in ('front', 'rear'):
                (root / ('preview-' + side)).write_text(f'{os.getpid()} 1 3')
            (root / 'armed').write_text('["dlog",61,"1010000000"]')
            self.assertEqual(lut.intent(), 0)
            (root / 'dlog-hdr-ready').touch()
            self.assertEqual(lut.intent(), lut.DLOG_HDR)
            (root / 'preview-front').write_text(f'{os.getpid()} 1 1')
            self.assertIsNone(lut.intent(transition=True))
            self.assertEqual(lut.intent(), 0)
            (root / 'preview-front').write_text(f'{os.getpid()} 1 3')
            (root / 'armed').write_text('["clog2",0,"1010000000"]')
            self.assertEqual(lut.intent(), lut.HDR)
            for request in ('1 2', '2 3', '1 4', '1 0'):
                (root / 'preview-front').write_text(f'{os.getpid()} {request}')
                self.assertEqual(lut.intent(), 0)

    def test_wait_only_for_live_same_carrier_handoff(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(lut, 'RUNTIME', Path(folder)):
            root = Path(folder)
            (root / 'armed').write_text('["clog2",60,"1010000000"]')
            rear, front = root / 'preview-rear', root / 'preview-front'
            for a, b in ((2, 3), (3, 2)):
                rear.write_text(f'{os.getpid()} 1 {a}')
                front.write_text(f'{os.getpid()} 1 {b}')
                self.assertIsNone(lut.intent(transition=True))
                self.assertEqual(lut.intent(), 0)  # not permission to inject
            (root / 'armed').write_text('["dlog",60,"1010000000"]')
            self.assertEqual(lut.intent(transition=True), 0)
            (root / 'armed').write_text('["clog2",60,"1010000000"]')
            front.write_text(f'{os.getpid()} 1 0')
            self.assertIs(lut.intent(transition=True), lut.LIVE_FLAT)
            self.assertEqual(lut.intent(), 0)
            for invalid in ('2 2', '1 1', '1 4'):
                front.write_text(f'{os.getpid()} {invalid}')
                self.assertEqual(lut.intent(transition=True), 0)
            front.unlink()
            self.assertEqual(lut.intent(transition=True), 0)
            # The carrier can switch before either GUI acknowledges it.
            for a, b in ((1, 1), (1, 2), (2, 1)):
                rear.write_text(f'{os.getpid()} 1 {a}')
                front.write_text(f'{os.getpid()} 1 {b}')
                self.assertIsNone(lut.intent(transition=True))
                self.assertEqual(lut.intent(), 0)
            (root / 'armed').unlink()
            self.assertEqual(lut.intent(transition=True), 0)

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

    def test_sdr_warmup_and_reentry_revalidate_only_live_displayed_slots(self):
        with tempfile.TemporaryDirectory() as folder:
            pool, buffers = self._fake_pool(folder, 12)
            camera = dict(enumerate(buffers))
            displayed = dict(list(camera.items())[:11])
            with patch.object(meta, '_metadata', lambda p: camera if p == pool.camera else displayed):
                pool.observe()
                self.assertFalse(pool.maps or pool.journal.exists())
                displayed.clear()
                with patch.object(meta.time, 'monotonic', return_value=pool.last_arrival + 1):
                    self.assertTrue(pool.enter(lambda: True))
                    pool.restore(keep_seen=True)
                    self.assertTrue(all(b.raw == meta.LOG for b in buffers))
                    del camera[0]
                    self.assertTrue(pool.enter(lambda: True))
                    self.assertEqual(set(pool.maps), set(range(1, 11)))
                    self.assertEqual(buffers[11].raw, meta.LOG)
                    pool.restore()
                    self.assertFalse(pool.seen)

    def test_carrier_exit_releases_hdr_without_sleeping_through_sdr_ack(self):
        stop, device = Mock(), Mock()
        device.ids = {lut.HDR: 903}
        stop.is_set.side_effect = [False, False, False, False, False, True, True]
        device.stock_assist = False
        with tempfile.TemporaryDirectory() as folder, patch.object(lut, 'RUNTIME', Path(folder)), \
                patch.object(lut.Path, 'exists', return_value=True), \
                patch.object(lut, 'load_tables'), \
                patch.object(lut, 'VideoPlanes', return_value=device), patch.object(lut, 'READY', Mock()), \
                patch.object(lut, 'HDR_READY', Mock()), patch.object(lut.time, 'monotonic', return_value=10), \
                patch.object(lut, 'intent', side_effect=[3, None, 0, 1]):
            lut.watch_preview_lut(stop, Mock())
        self.assertEqual([call.args[0] for call in device.update.call_args_list], [3, 0, 1])
        self.assertLess(stop.wait.call_args_list[2].args[0], 1 / 60)

    def test_retired_blob_does_not_tear_down_live_preview(self):
        device = lut.VideoPlanes.__new__(lut.VideoPlanes)
        device.read = Mock(side_effect=OSError('inactive LUT'))
        device.properties = Mock(return_value=(18, True))
        self.assertIsNone(device.live_table(115, 17))
        with self.assertRaises(OSError):
            device.live_table(115, 18)

    def test_hold_sdr_on_verified_intermediate_until_hlg_replaces_it(self):
        device = lut.VideoPlanes.__new__(lut.VideoPlanes)
        device.hdr, device.hdr_pending = Mock(), None
        device.ids = {0: 900, 1: 901, 2: 902, 3: 903}
        device.original = {115: 11, 118: 12}
        planes = {115: 17, 118: 902}
        device.properties = lambda p: (planes[p], True)
        device.read = lambda n: b'bridge' if n == 17 else b'native'
        device.apply = Mock(side_effect=planes.update)
        with patch.object(lut, 'NATIVE_TRANSITION', lut.digest(b'bridge')), \
                patch.object(lut, 'NATIVE_HLG', lut.digest(b'native')), patch.object(lut, 'intent', return_value=3):
            self.assertFalse(device.update(3))
            self.assertEqual(planes, {115: 902, 118: 902})
            planes.update({115: 18, 118: 18})
            self.assertTrue(device.update(3))
            self.assertEqual(planes, {115: 903, 118: 903})

    def test_hdr_profile_switch_uses_shared_input_and_keeps_pool(self):
        device = lut.VideoPlanes.__new__(lut.VideoPlanes)
        device.hdr, device.hdr_pending, device.common = Mock(), None, True
        device.ids = {0: 900, 1: 901, 2: 902, lut.HDR: 903, lut.COMMON: 904, lut.DLOG_HDR: 905}
        device.original = {115: 11, 118: 12}
        planes = {115: 904, 118: 17}
        device.properties = lambda p: (planes[p], True)
        device.read = lambda n: b"bridge" if n == 17 else b"native"
        device.apply = Mock(side_effect=planes.update)
        with patch.object(lut, "NATIVE_TRANSITION", lut.digest(b"bridge")), \
                patch.object(lut, "NATIVE_HLG", lut.digest(b"native")), patch.object(lut, "intent") as intent:
            intent.return_value = lut.DLOG_HDR
            self.assertFalse(device.update(lut.DLOG_HDR))
            self.assertEqual(planes, {115: 904, 118: 904})
            planes.update({115: 18, 118: 18})
            for profile, table in ((lut.DLOG_HDR, 905), (lut.HDR, 903), (lut.DLOG_HDR, 905)):
                intent.return_value = profile
                self.assertTrue(device.update(profile))
                device.apply.assert_called_with({115: table, 118: table})
                device.hdr.restore.assert_not_called()
            device.common = False
            self.assertFalse(device.update(lut.DLOG_HDR))
            device.hdr.restore.assert_called_once()

    def test_claim_first_hlg_plane_without_waiting_for_peer_and_release_on_exit(self):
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
            planes[118] = 902  # second output still using our SDR table
            self.assertFalse(device.update(3))
            device.apply.assert_called_once_with({115: 903})
            planes[118] = 17
            self.assertTrue(device.update(3))
            device.apply.assert_called_with({118: 903})
            self.assertTrue(device.update(3))
            device.update(0)
            device.hdr.restore.assert_called_once()
            self.assertIsNone(device.hdr_pending)
