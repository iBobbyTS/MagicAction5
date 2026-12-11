import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from daemon.photo import interval_power


class IntervalPowerTest(unittest.TestCase):
    def test_raw_only_waits_for_dng_and_ignores_jpeg(self):
        with tempfile.TemporaryDirectory() as root:
            preview = interval_power.IntervalPreview(root, self.fail)
            camera = Mock()
            with patch.object(interval_power, "ShotFiles"):
                preview.begin(raw_only=True)
            preview.files.drain.side_effect = [[Path(root) / "other.JPG"], [Path(root) / "shot.DNG"]]
            with (patch.object(preview, "pause") as pause,
                  patch.object(interval_power.time, "monotonic", return_value=100)):
                preview.tick(camera, 110)
                pause.assert_not_called()
                preview.tick(camera, 110)
                pause.assert_called_once_with(camera)

    def test_preview_waits_for_the_raw_pair_and_resumes_before_next_shot(self):
        with tempfile.TemporaryDirectory() as root:
            log = Mock()
            preview = interval_power.IntervalPreview(root, log)
            camera = Mock()
            preview.files = Mock()
            preview.files.drain.side_effect = [
                iter([Path(root) / "a.JPG"]), iter([Path(root) / "b.DNG"]),
                iter([Path(root) / "a.DNG"]), iter([]),
            ]
            with (patch.object(preview, "pause", side_effect=lambda _: preview.ownership.touch()) as pause,
                  patch.object(preview, "resume", side_effect=lambda _: preview.ownership.unlink()) as resume,
                  patch.object(interval_power.time, "monotonic", return_value=100) as clock):
                preview.preparing_shot = False
                preview.tick(camera, 110)
                clock.return_value = 101
                preview.tick(camera, 110)
                pause.assert_not_called()
                clock.return_value = 102
                preview.tick(camera, 110)
                pause.assert_called_once_with(camera)
                clock.return_value = 108.1
                preview.tick(camera, 110)
                resume.assert_not_called()
                clock.return_value = 108.2
                preview.tick(camera, 110)
                resume.assert_called_once_with(camera)
                preview.before_shot()
                self.assertFalse(preview.writes)

    def test_late_writes_leave_preview_running_even_on_a_long_interval(self):
        with tempfile.TemporaryDirectory() as root:
            preview = interval_power.IntervalPreview(root, self.fail)
            preview.preparing_shot = False
            preview.files = Mock()
            preview.files.drain.return_value = [Path(root) / "a.JPG", Path(root) / "a.DNG"]
            with (patch.object(preview, "pause") as pause,
                  patch.object(interval_power.time, "monotonic", return_value=195)):
                # Wake at 200. Exactly five seconds left is insufficient.
                preview.tick(Mock(), 200 + interval_power.START_BEFORE_SHOT)
                pause.assert_not_called()

    def test_preview_waits_for_native_idle_while_there_is_time(self):
        with tempfile.TemporaryDirectory() as root:
            preview = interval_power.IntervalPreview(root, self.fail)
            preview.preparing_shot = False
            preview.files = Mock()
            preview.files.drain.return_value = [Path(root) / "a.JPG", Path(root) / "a.DNG"]
            camera = Mock()
            camera.photo_idle.side_effect = [False, True]
            with (patch.object(preview, "pause") as pause,
                  patch.object(interval_power.time, "monotonic", return_value=100)):
                preview.tick(camera, 110)
                pause.assert_not_called()
                preview.tick(camera, 110)
                pause.assert_called_once_with(camera)

    def test_native_idle_check_can_consume_the_remaining_pause_window(self):
        with tempfile.TemporaryDirectory() as root:
            preview = interval_power.IntervalPreview(root, self.fail)
            preview.preparing_shot = False
            preview.files = Mock()
            preview.files.drain.return_value = [Path(root) / "a.JPG", Path(root) / "a.DNG"]
            camera = Mock()
            with (patch.object(preview, "pause") as pause,
                  patch.object(interval_power.time, "monotonic", side_effect=[194.9, 195])):
                preview.tick(camera, 200 + interval_power.START_BEFORE_SHOT)
                camera.photo_idle.assert_called_once_with()
                pause.assert_not_called()

    def test_only_restores_power_settings_owned_by_the_session(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            rear, front = root / "rear", root / "front"
            rear.write_text("0\n")
            front.write_text("4\n")
            flags = root / "flags"
            flags.write_text("0x1002\n")
            radio = root / "rfkill0"
            radio.mkdir()
            (radio / "type").write_text("wlan\n")
            (radio / "name").write_text("brcmfmac-wifi\n")
            soft = radio / "soft"
            soft.write_text("0\n")
            camera = Mock()
            camera.profile.return_value = 5
            camera.set_picture_format.return_value = 0
            with (patch.object(interval_power, "PANEL_POWER", (rear, front)),
                  patch.object(interval_power, "WIFI_FLAGS", flags),
                  patch.object(interval_power, "RFKILL", root),
                  patch.object(interval_power, "CAMERA_RUNTIME", root)):
                session = interval_power.IntervalPower(root, self.fail)
                session.start(camera)
                self.assertEqual((rear.read_text(), soft.read_text()), ("4\n", "1\n"))
                self.assertTrue(session.audio_lease.exists())
                camera.set_picture_format.assert_called_once_with(camera.picture_format.return_value)
                # A restarted daemon recovers settings left by the old session.
                interval_power.IntervalPower(root, self.fail).restore(camera)
                self.assertEqual((rear.read_text(), front.read_text(), soft.read_text()), ("0\n", "4\n", "0\n"))
                self.assertFalse(session.audio_lease.exists())
                self.assertEqual(camera.set_picture_format.call_count, 2)
                self.assertFalse(session.lease.exists())

                flags.write_text("0x1003\n")
                session.start(camera)
                self.assertEqual(soft.read_text(), "0\n")
                session.restore(camera)

    def test_usb_pause_is_recoverable_after_daemon_restart(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            mode, online = root / "mode", root / "online"
            mode.write_text("peripheral\n")
            online.write_text("1\n")
            (root / "f1").symlink_to("../functions/ffs.adb")
            camera = Mock()
            with (patch.object(interval_power, "USB_MODE", mode),
                  patch.object(interval_power, "USB_ONLINE", online),
                  patch.object(interval_power, "USB_CONFIG", root),
                  patch.object(interval_power.IntervalPower, "switches", return_value={}),
                  patch.object(interval_power.IntervalPower, "apply_audio")):
                session = interval_power.IntervalPower(root, self.fail)
                session.start(camera)
                self.assertEqual(mode.read_text(), "none\n")
                self.assertEqual(json.loads(session.lease.read_text())[interval_power.USB_LEASE], "peripheral")
                interval_power.IntervalPower(root, self.fail).restore(camera)
                self.assertEqual(mode.read_text(), "peripheral\n")
                self.assertFalse(session.lease.exists())

                session.start(camera)
                mode.write_text("host\n")
                session.restore(camera)
                self.assertEqual(mode.read_text(), "host\n")

    def test_usb_pause_preserves_mtp_or_disconnected_usb(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            mode, online = root / "mode", root / "online"
            mode.write_text("peripheral\n")
            (root / "f1").symlink_to("../functions/ffs.adb")
            with (patch.object(interval_power, "USB_MODE", mode),
                  patch.object(interval_power, "USB_ONLINE", online),
                  patch.object(interval_power, "USB_CONFIG", root)):
                session = interval_power.IntervalPower(root, self.fail)
                online.write_text("0\n")
                session.pause_usb({})
                self.assertEqual(mode.read_text(), "peripheral\n")
                online.write_text("1\n")
                (root / "f2").symlink_to("../functions/ffs.mtp")
                session.pause_usb({})
                self.assertEqual(mode.read_text(), "peripheral\n")
                self.assertFalse(session.lease.exists())
