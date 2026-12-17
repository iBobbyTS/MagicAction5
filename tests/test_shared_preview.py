import ctypes as C
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

import numpy as np

from daemon.video.color import preview_lut as lut
from tools.preview_dlog_lut import compose, compose_hdr, dlog_input
from tools.preview_hlg_lut import pack_vig, unpack_vig


class SharedPreview(unittest.TestCase):
    def test_only_restored_live_view_uses_a_fixed_gamma_and_cc_selector(self):
        with tempfile.TemporaryDirectory() as folder:
            lib = str(Path(folder) / 'preview.so')
            subprocess.run(['cc', '-shared', '-fPIC', '-I', str(Path(__file__).resolve().parents[1]),
                            '-x', 'c', '-', '-o', lib], text=True, check=True, input='''
#include "daemon/video/color/video_color_state.h"
int mode(int color, int rear, int front, int common) {
    return ml_preview_tuning(color, rear, front, common);
}
''')
            mode = C.CDLL(lib).mode
            self.assertEqual([mode(c, 1, 1, 1) for c in (0, 1, 2)], [0, 3, 3])
            self.assertEqual([mode(c, 1, 1, 0) for c in (0, 1, 2)], [0, 1, 3])
            self.assertEqual([mode(c, 2, 2, 1) for c in (0, 1, 2)], [0, 2, 4])
            self.assertEqual(mode(1, 0, 1, 1), 0)
            self.assertEqual(mode(1, 1, 0, 1), 0)

    def test_both_ends_required_before_switch_and_flat_restore(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(lut, 'RUNTIME', Path(folder)):
            device = lut.VideoPlanes.__new__(lut.VideoPlanes)
            device.ids, device.original, device.hdr_pending = {0: 900, 1: 901, 2: 902}, {}, None
            planes = {115: 17, 118: 18}
            device.properties = lambda p: (planes[p], True)
            device.read = lambda n: b'flat'
            device.apply = Mock(side_effect=planes.update)
            ready = Path(folder) / 'preview-ready'
            enabled = Path(folder) / 'preview-clog2-input'
            ready.write_bytes(b'clog2\n')
            device.select_input()
            self.assertFalse(enabled.exists())
            device.ids[lut.COMMON] = 903
            ready.write_bytes(b'')
            device.select_input()
            with patch.object(lut, 'FLAT', lut.digest(b'flat')):
                self.assertTrue(device.update(1))
                self.assertEqual(planes, {115: 901, 118: 901})
                ready.write_bytes(b'clog2\n')
                device.select_input()
                self.assertTrue(enabled.exists())
                for profile, target in ((1, 903), (2, 902), (1, 903)):
                    self.assertTrue(device.update(profile))
                    device.apply.assert_called_with({115: target, 118: target})
                device.update(0)
                self.assertEqual(planes, {115: 17, 118: 18})
                ready.unlink()
                device.select_input()
                self.assertFalse(enabled.exists())

    def test_neutral_curve_and_channel_order(self):
        grid = np.indices((17,) * 3).transpose(1, 2, 3, 0)[..., ::-1] / 16
        identity = pack_vig(grid.reshape(-1, 3))
        result = unpack_vig(compose(identity))
        grey = result[np.arange(17), np.arange(17), np.arange(17)]
        self.assertTrue(np.all(np.diff(grey[:, 0]) >= 0))
        np.testing.assert_allclose(grey[:, 0], grey[:, 2], atol=1/1023)
        for i in range(3):
            rgb = np.array([7, 7, 7]); rgb[i] += 2
            self.assertEqual(result[tuple(rgb)].argmax(), i)
        # Tone compensation must move all Log channels together.
        delta = result[7, 9, 8] - dlog_input(np.array([7, 9, 8])/16)
        self.assertLess(np.ptp(delta), .002)

    @unittest.skipUnless(os.getenv('MAGICACTION5_LUT_DIR'), 'requires original D-Log VIG')
    def test_calibrated_table_fingerprint(self):
        original = (Path(os.environ['MAGICACTION5_LUT_DIR']) / 'dlog.vig').read_bytes()
        payload = compose(original)
        grey = np.arange(1, 15)
        ramp = unpack_vig(payload)[grey, grey, grey, 1] * 1023
        # Stock SDR scene reference: dark desk, midtones, bright window.
        np.testing.assert_allclose(ramp[[4, 7, 12]], [92, 386, 938], atol=3)
        self.assertTrue(np.all(np.diff(ramp) > 0))
        self.assertEqual(hashlib.sha256(payload).hexdigest(), lut.COMMON_SHA256)

    @unittest.skipUnless(os.getenv("MAGICACTION5_X9_HLG_CUBE") and os.getenv("MAGICACTION5_NATIVE_HLG_VIG"),
                         "requires X9 HLG cube and native HLG VIG")
    def test_x9_hdr_compares_against_calibrated_sources(self):
        cube = Path(os.environ["MAGICACTION5_X9_HLG_CUBE"]).read_bytes()
        native = Path(os.environ["MAGICACTION5_NATIVE_HLG_VIG"]).read_bytes()
        for inputs in ((cube[:-1], native), (cube, native[:-1])):
            with self.assertRaises(ValueError):
                compose_hdr(*inputs)
        payload = compose_hdr(cube, native)
        # Native HLG after the stock video transform is about 156 at
        # mid-grid. Leave a small lift, not the unadapted X9 output (308).
        ramp = unpack_vig(payload)[np.arange(17), np.arange(17), np.arange(17), 1] * 1023
        np.testing.assert_allclose(ramp[[6, 8, 10, 13]], [89, 188, 379, 861], atol=5)
        self.assertEqual(hashlib.sha256(payload).hexdigest(), lut.DLOG_HDR_SHA256)
        grey = np.arange(2, 15)
        self.assertTrue(np.all(np.diff(unpack_vig(payload)[grey, grey, grey], axis=0) > 0))
