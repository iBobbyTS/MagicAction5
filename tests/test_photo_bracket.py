import struct
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from daemon.photo import preview as preview_module, resources
from daemon.photo.bracket import photo_bracket


class PhotoBracketTest(unittest.TestCase):
    def setUp(self):
        self.original = struct.pack("<III", 1, 0, 3) + bytes(20)
        self.size = self.original
        self.bias = 16
        self.shutter = struct.pack("<III", 100, 1, 0)
        self.camera = Mock()
        self.camera.photo_idle.return_value = True
        self.camera.burst_parameters.return_value = (0, 1)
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

    def test_large_handoff_authorizes_recovery_only_during_the_format_change(self):
        with tempfile.TemporaryDirectory() as directory:
            pid = Path(directory) / "live.pid"
            pid.write_text("1234\n")
            ticket = pid.with_name("drain-recover.1234")
            large = photo_bracket.with_picture_geometry(self.original, 4, 1)

            def interrupted(*_args):
                self.assertEqual(ticket.stat().st_mode & 0o777, 0o600)
                self.assertGreater(struct.unpack("<Q", ticket.read_bytes())[0], time.monotonic_ns())
                raise RuntimeError("取景切换中止")

            with (patch.object(photo_bracket, "PHOTO_PREVIEW_PID", pid),
                  patch.object(photo_bracket.os, "readlink", return_value="/usr/bin/dji_camera3"),
                  patch.object(photo_bracket, "settle", side_effect=interrupted)):
                with self.assertRaisesRegex(RuntimeError, "取景切换中止"):
                    photo_bracket.select_large_after_middle(self.camera, large)
            self.assertFalse(ticket.exists())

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
              patch.object(photo_bracket, "health"), patch.object(resources, "health"),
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

    def test_saved_last_shot_is_successful_even_if_memory_dipped(self):
        files = [Path("new.JPG"), Path("new.DNG")]
        progress = Mock()
        with (patch.object(photo_bracket, "ShotFiles"),
              patch.object(photo_bracket, "health"), patch.object(resources, "health"),
              patch.object(photo_bracket, "native_middle_burst_ready", return_value=False),
              patch.object(photo_bracket.time, "sleep"),
              patch.object(photo_bracket, "capture", side_effect=[
                  (files, None), (files, None), (files, None),
                  (files, photo_bracket.PhotoMemoryError("low memory")),
              ])):
            photo_bracket.run_bracket(self.camera, progress)
        progress.assert_called_with(4, files)
        self.assertEqual(self.size, self.original)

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
        with (patch.object(photo_bracket, "health"), patch.object(resources, "health"), patch.object(photo_bracket, "ShotFiles") as files,
              patch.object(photo_bracket, "native_middle_burst_ready", return_value=True),
              patch.object(photo_bracket, "capture", side_effect=capture_large) as single,
              patch.object(photo_bracket, "capture_middle_burst", side_effect=capture_middle) as burst):
            photo_bracket.run_bracket(self.camera, progress)
        single.assert_called_once()
        burst.assert_called_once_with(self.camera, files.return_value, progress, (0, 1))
        progress.assert_called_once_with(4, [Path("large.JPG"), Path("large.DNG")])
        self.assertEqual(order, ["M", "L"])
        self.assertEqual(self.size, self.original)

    def test_rebuilds_middle_preview_under_pressure_before_native_burst(self):
        self.camera.burst_parameters.return_value = (0, 1)
        first_check = True

        def health(floor):
            nonlocal first_check
            if floor == photo_bracket.BURST_MEMORY and first_check:
                first_check = False
                raise RuntimeError("low memory")

        def capture_middle(*_args):
            self.assertEqual(photo_bracket.picture_geometry(self.size), (3, 1))
            requests = self.camera.set_picture_format.call_args_list
            self.assertEqual([photo_bracket.picture_geometry(request.args[0]) for request in requests],
                             [(3, 0), (3, 1)])

        with (patch.object(photo_bracket, "health", side_effect=health),
              patch.object(resources, "health", side_effect=health),
              patch.object(preview_module, "health", side_effect=health),
              patch.object(preview_module, "PHOTO_PREVIEW_PID", Mock(**{"read_text.return_value": "1234"})),
              patch.object(preview_module, "wait_for_photo_preview"),
              patch.object(photo_bracket, "ShotFiles"),
              patch.object(photo_bracket, "native_middle_burst_ready", return_value=True),
              patch.object(photo_bracket, "capture", return_value=([], None)),
              patch.object(photo_bracket, "capture_middle_burst", side_effect=capture_middle) as burst):
            photo_bracket.run_bracket(self.camera, Mock())
        burst.assert_called_once()
        self.assertEqual(self.size, self.original)

    def test_rebuild_requires_fresh_frames_before_switching_back(self):
        with (patch.object(preview_module, "health"), patch.object(resources, "health"),
              patch.object(preview_module, "PHOTO_PREVIEW_PID", Mock(**{"read_text.return_value": "1234"})),
              patch.object(preview_module, "wait_for_photo_preview",
                           side_effect=[None, RuntimeError("no fresh frames")]) as preview,
              patch.object(photo_bracket.time, "sleep")):
            with self.assertRaisesRegex(RuntimeError, "no fresh frames"):
                preview_module.rebuild_photo_preview(self.camera, self.original, 2)
        self.camera.set_picture_format.assert_called_once()
        self.assertEqual([call.args[0] for call in preview.call_args_list], [1234, 1234])

    def test_burst_waits_for_a_fresh_preview_from_its_camera_process(self):
        with tempfile.TemporaryDirectory() as directory:
            ready = Path(directory) / "camera.pid"
            preview = Path(directory) / "computational-preview"
            ready.write_text("1234")
            attempts = []

            def answer(_interval):
                nonce, = struct.unpack_from("<Q", preview.read_bytes())
                producer, stamp = ((1233, time.monotonic_ns()), (1234, nonce - 1),
                                   (1234, time.monotonic_ns()))[len(attempts)]
                attempts.append(producer)
                preview.write_bytes(struct.pack("<QQQ", nonce, producer, stamp))

            with (patch.object(preview_module, "BURST_READY", ready),
                  patch.object(preview_module, "BURST_PREVIEW", preview),
                  patch.object(photo_bracket.time, "sleep", side_effect=answer)):
                preview_module.wait_for_burst_preview()
            self.assertEqual(attempts, [1233, 1234, 1234])
            self.assertFalse(preview.exists())

    def test_burst_does_not_submit_shutter_without_preview_receipt(self):
        with tempfile.TemporaryDirectory() as directory:
            shot = Path(directory) / "shot"
            receipt = Path(directory) / "receipt"
            with (patch.object(photo_bracket, "health"), patch.object(resources, "health"),
                  patch.object(photo_bracket, "settle"),
                  patch.object(photo_bracket, "BURST_SHOT", shot),
                  patch.object(photo_bracket, "BURST_RECEIPT", receipt),
                  patch.object(photo_bracket, "wait_for_burst_preview",
                               side_effect=RuntimeError("照片取景尚未连续出帧"))):
                with self.assertRaisesRegex(RuntimeError, "尚未连续出帧"):
                    photo_bracket.capture_middle_burst(self.camera, Mock(), Mock(), (0, 1))
            self.camera.start_burst.assert_not_called()
            self.assertFalse(shot.exists())

    def test_burst_control_and_picture_format_keep_distinct_settling(self):
        current = (0, 1)
        def set_burst(parameters):
            nonlocal current
            current = parameters
            return 0
        self.camera.burst_parameters.side_effect = lambda: current
        self.camera.set_burst_parameters.side_effect = set_burst
        with patch.object(photo_bracket.time, "sleep") as pause:
            self.assertTrue(photo_bracket.settle(
                self.camera, self.camera.burst_parameters, self.camera.set_burst_parameters,
                photo_bracket.MIDDLE_BURST, confirmations=1))
            pause.assert_not_called()
            self.assertTrue(photo_bracket.settle(
                self.camera, self.camera.picture_format, self.camera.set_picture_format,
                photo_bracket.with_picture_geometry(self.original, 4, 1)))
            pause.assert_called_once()

    def test_releases_a_previous_large_graph_before_checking_start_memory(self):
        self.original = struct.pack("<III", 0, 0, 4) + bytes(20)
        self.size = self.original

        def check_health(floor):
            if not self.camera.set_picture_format.called:
                self.assertEqual(floor, photo_bracket.ACTIVE_MEMORY)

        with (patch.object(photo_bracket, "health", side_effect=check_health) as guarded,
              patch.object(resources, "health", side_effect=guarded),
              patch.object(preview_module, "PHOTO_PREVIEW_PID", Mock(**{"read_text.return_value": "1234"})),
              patch.object(preview_module, "wait_for_photo_preview"),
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
        with patch.object(photo_bracket, "health"), patch.object(resources, "health"), self.assertRaisesRegex(RuntimeError, "范围"):
            photo_bracket.run_bracket(self.camera, Mock())
        self.camera.set_picture_format.assert_not_called()

    def test_refuses_jpeg_only_before_taking_a_bracket(self):
        self.camera.picture_storage_format.return_value = 1
        with (patch.object(photo_bracket, "health"), patch.object(resources, "health"),
              self.assertRaisesRegex(RuntimeError, "需要 RAW 格式")):
            photo_bracket.run_bracket(self.camera, Mock())
        self.camera.set_picture_format.assert_not_called()

    def test_refuses_stock_burst_before_changing_capture_settings(self):
        self.camera.burst_parameters.return_value = (1000, 5)
        with (patch.object(photo_bracket, "health"), patch.object(resources, "health"),
              patch.object(photo_bracket, "capture") as capture,
              self.assertRaisesRegex(RuntimeError, "连拍档位")):
            photo_bracket.run_bracket(self.camera, Mock())
        self.camera.set_picture_format.assert_not_called()
        self.camera.set_burst_parameters.assert_not_called()
        self.camera.set_exposure_bias.assert_not_called()
        capture.assert_not_called()
