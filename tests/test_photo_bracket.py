import struct
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from daemon import photo_bracket


class PhotoBracketTest(unittest.TestCase):
    def setUp(self):
        self.original = struct.pack("<III", 1, 0, 3) + bytes(20)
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
            shots.append((struct.unpack_from("<III", self.size), exposure))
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

    def test_auto_shoots_three_M_then_L_and_restores(self):
        self.assertEqual(self.simulate(), [
            ((1, 0, 3), 13), ((1, 0, 3), 16),
            ((1, 0, 3), 19), ((1, 0, 4), 16),
        ])
        self.assertEqual(self.bias, 16)

    def test_wide_auto_uses_stock_middle_burst_and_restores(self):
        self.camera.burst_parameters.return_value = (0, 1)
        order = []

        def capture_large(*_args):
            self.assertEqual(struct.unpack_from("<III", self.size), (1, 0, 4))
            self.assertEqual(self.bias, 16)
            order.append("L")
            return [Path("large.JPG"), Path("large.DNG")], None

        def capture_middle(*_args):
            self.assertEqual(struct.unpack_from("<III", self.size), (1, 0, 3))
            order.append("M")

        progress = Mock()
        with (patch.object(photo_bracket, "health"), patch.object(photo_bracket, "ShotFiles") as files,
              patch.object(photo_bracket, "native_middle_burst_ready", return_value=True),
              patch.object(photo_bracket, "capture", side_effect=capture_large) as single,
              patch.object(photo_bracket, "capture_middle_burst", side_effect=capture_middle) as burst):
            photo_bracket.run_bracket(self.camera, progress)
        single.assert_called_once()
        burst.assert_called_once_with(self.camera, files.return_value, progress, (0, 1))
        progress.assert_called_once_with(4, [Path("large.JPG"), Path("large.DNG")])
        self.assertEqual(order, ["M", "L"])
        self.assertEqual(self.size, self.original)

    def test_releases_a_previous_large_graph_before_checking_start_memory(self):
        self.original = struct.pack("<III", 0, 0, 4) + bytes(20)
        self.size = self.original

        def check_health(floor):
            if not self.camera.set_picture_format.called:
                self.assertEqual(floor, photo_bracket.ACTIVE_MEMORY)

        with (patch.object(photo_bracket, "health", side_effect=check_health) as guarded,
              patch.object(photo_bracket, "native_middle_burst_ready", return_value=False),
              patch.object(photo_bracket, "ShotFiles"),
              patch.object(photo_bracket.time, "sleep"),
              patch.object(photo_bracket, "capture", return_value=([], None))):
            photo_bracket.run_bracket(self.camera, Mock())
        self.assertEqual(guarded.call_args_list[1].args, (photo_bracket.START_MEMORY,))
        self.assertEqual(struct.unpack_from("<III", self.camera.set_picture_format.call_args_list[0].args[0]),
                         (0, 0, 3))
        self.assertEqual(self.size, self.original)

    def test_manual_uses_actual_exposure_ratios(self):
        self.camera.exposure_mode.return_value = 4
        baseline = self.shutter
        shots = self.simulate()
        self.assertEqual([struct.unpack("<III", payload) for _, payload in shots], [
            (200, 1, 0), (100, 1, 0), (50, 1, 0), (100, 1, 0),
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
