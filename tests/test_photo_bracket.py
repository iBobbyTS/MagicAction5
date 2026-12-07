import struct
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from daemon import photo_bracket


class PhotoBracketTest(unittest.TestCase):
    def setUp(self):
        self.original = bytes(8) + b"\x03\x01" + bytes(22)
        self.size = self.original
        self.bias = 16
        self.shutter = struct.pack("<III", 100, 1, 0)
        self.camera = Mock()
        self.camera.photo_idle.return_value = True
        self.camera.exposure_mode.return_value = 1
        self.camera.picture_storage_format.return_value = 2
        self.camera.picture_format.side_effect = lambda: self.size
        self.camera.exposure_bias.side_effect = lambda: self.bias
        self.camera.shutter_value.side_effect = lambda: self.shutter
        self.camera.set_picture_format.side_effect = self.set_format
        self.camera.set_exposure_bias.side_effect = self.set_bias
        self.camera.set_shutter_value.side_effect = self.set_shutter

    def set_format(self, value):
        self.size = value
        return 0

    def set_bias(self, value):
        self.bias = value
        return 0

    def set_shutter(self, value):
        self.shutter = value
        return 0

    def simulate(self, pressure=False):
        shots = []
        progress = Mock()

        def capture(_camera, _files, extensions, _timeout):
            self.assertEqual(extensions, {".JPG", ".DNG"})
            exposure = self.bias if self.camera.exposure_mode() == 1 else self.shutter
            shots.append((self.size[8:10], exposure))
            error = RuntimeError("low memory") if pressure and len(shots) == 2 else None
            return [Path("new.JPG"), Path("new.DNG")], error

        with (patch.object(photo_bracket, "ShotFiles") as files,
              patch.object(photo_bracket, "health"),
              patch.object(photo_bracket.time, "sleep"),
              patch.object(photo_bracket, "capture", side_effect=capture)):
            if pressure:
                with self.assertRaisesRegex(RuntimeError, "low memory"):
                    photo_bracket.run_bracket(self.camera, progress)
            else:
                photo_bracket.run_bracket(self.camera, progress)
        files.return_value.close.assert_called_once()
        self.assertEqual(self.size, self.original)
        self.assertEqual(progress.call_count, len(shots))
        return shots

    def test_auto_shoots_one_L_and_three_M_then_restores(self):
        self.assertEqual(self.simulate(), [
            (b"\x04\x01", 16), (b"\x03\x01", 13),
            (b"\x03\x01", 16), (b"\x03\x01", 19),
        ])
        self.assertEqual(self.bias, 16)

    def test_manual_uses_actual_exposure_ratios(self):
        self.camera.exposure_mode.return_value = 4
        baseline = self.shutter
        shots = self.simulate()
        self.assertEqual([struct.unpack("<III", payload) for _, payload in shots], [
            (100, 1, 0), (200, 1, 0), (100, 1, 0), (50, 1, 0),
        ])
        self.assertEqual(self.shutter, baseline)

    def test_restores_after_low_memory_without_taking_remaining_shots(self):
        self.assertEqual(len(self.simulate(pressure=True)), 2)
        self.assertEqual(self.bias, 16)

    def test_declines_auto_at_limit_before_first_shot(self):
        self.bias = 0x17
        with patch.object(photo_bracket, "health"), self.assertRaisesRegex(RuntimeError, "范围"):
            photo_bracket.run_bracket(self.camera, Mock())
        self.camera.set_picture_format.assert_not_called()
