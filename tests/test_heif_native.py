import os
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

from daemon import heif_service as heif
from daemon.camera_control import picture_geometry


class HeifMemoryReleaseTest(unittest.TestCase):
    def test_old_producer_pid_does_not_enable_heic_after_opt_out(self):
        with tempfile.TemporaryDirectory() as folder:
            native = Path(folder)
            (native / "producer.pid").write_text("920\n")
            marker = native / "native-heif.enabled"
            with (patch.object(heif, "NATIVE", native), patch.object(heif, "NATIVE_ENABLE", marker),
                  patch.object(heif.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(heif, "heif_ready", return_value=True)):
                self.assertFalse(heif.native_heif_ready())

    def test_middle_rebuild_restores_aspect_without_switching_to_large(self):
        camera = Mock()
        camera.connect.return_value = True
        camera.photo_idle.return_value = True
        camera.picture_storage_format.return_value = 2
        original = struct.pack("<III", 1, 0, 3) + bytes(20)
        camera.picture_format.return_value = original

        def set_format(value):
            camera.picture_format.return_value = value
            return 0

        camera.set_picture_format.side_effect = set_format
        with (patch.object(heif, "Camera", return_value=camera),
              patch.object(heif, "health") as health,
              patch.object(heif, "memory_available", return_value=920000),
              patch.object(heif.time, "sleep")):
            heif.release_native_photo_memory((4000, 2256), 2)
        requests = [call.args[0] for call in camera.set_picture_format.call_args_list]
        self.assertEqual([picture_geometry(value) for value in requests], [(3, 0), (3, 1)])
        self.assertEqual([call.args[0] for call in health.call_args_list],
                         [heif.ACTIVE_MEMORY, heif.MEDIUM_MEMORY])
        self.assertEqual(camera.picture_format(), original)
        camera.close.assert_called_once()

    def test_large_rebuild_checks_memory_again_before_restoring_large(self):
        camera = Mock()
        camera.connect.return_value = True
        camera.photo_idle.return_value = True
        camera.picture_storage_format.return_value = 2
        original = struct.pack("<III", 0, 0, 4) + bytes(20)
        camera.picture_format.return_value = original

        def set_format(value):
            camera.picture_format.return_value = value
            return 0

        camera.set_picture_format.side_effect = set_format
        with (patch.object(heif, "Camera", return_value=camera),
              patch.object(heif, "health") as health,
              patch.object(heif, "memory_available", return_value=950000),
              patch.object(heif.time, "sleep")):
            heif.release_native_photo_memory((7296, 5472), 2)
        self.assertEqual([call.args[0] for call in health.call_args_list],
                         [heif.ACTIVE_MEMORY, heif.MEDIUM_MEMORY])
        self.assertEqual(camera.picture_format(), original)

    def test_disk_ticket_is_private_and_describes_the_reserved_file(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            armed = root / "enabled"
            armed.touch()
            slot = root / "slot.nv12"
            frame = root / "media" / "frame.nv12"
            with (patch.object(heif, "SLOT", slot), patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "ENABLED", armed), patch.object(heif, "STAMP", root / "shutter"),
                  patch.object(heif.os, "posix_fallocate", side_effect=lambda fd, _start, size:
                               os.ftruncate(fd, size), create=True)):
                heif.reserve_disk_frame(8193)
                info, length = heif.disk_frame_stat(slot.read_bytes())
            self.assertEqual(stat.S_IMODE(slot.stat().st_mode), 0o600)
            self.assertEqual(length, 8193)
            self.assertEqual(info.st_size, 12288)

    def test_disk_frame_reuses_the_preallocated_file_without_copy(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            pixels = bytes(range(48))
            frame.write_bytes(pixels + bytes(8192 - len(pixels)))
            info = frame.stat()
            ready = root / "ready.nv12"
            ready.write_bytes(heif.DISK_TICKET.pack(b"MLDISK01", info.st_dev, info.st_ino, len(pixels)))
            with (patch.object(heif, "READY", ready), patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "clear_native_heif_shot", return_value=True) as clear):
                work, staged = heif.stage_native_frame(root / "capture.JPG", (8, 4), 2)
                with work:
                    self.assertEqual(staged.stat().st_ino, info.st_ino)
                    self.assertEqual(staged.read_bytes(), pixels)
                    self.assertFalse(frame.exists())
            clear.assert_called_once_with(keep_ticket=True)

    def test_disk_reservation_is_large_enough_after_a_size_change(self):
        with tempfile.TemporaryDirectory() as folder:
            absent = Path(folder) / "missing"
            with (patch.object(heif, "SLOT", absent), patch.object(heif, "STAMP", absent),
                  patch.object(heif, "memory_available", return_value=910000),
                  patch.object(heif, "reserve_disk_frame") as reserve):
                heif.reserve_native_frame(3648, 2736, 2)
            reserve.assert_called_once_with(7296 * 5472 * 3 // 2)

    def test_completed_disk_ticket_uses_geometry_from_capture(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            frame.touch()
            info = frame.stat()
            ready = root / "ready.nv12"
            with patch.object(heif, "READY", ready), patch.object(heif, "DISK_FRAME", frame):
                ready.write_bytes(heif.DISK_TICKET.pack(b"MLDISK01", info.st_dev, info.st_ino,
                                                        4000 * 2256 * 3 // 2))
                self.assertEqual(heif.disk_capture_dimensions(), (4000, 2256))
                ready.write_bytes(heif.DISK_TICKET.pack(b"MLDISK01", info.st_dev, info.st_ino, 48))
                with self.assertRaisesRegex(ValueError, "尺寸不受支持"):
                    heif.disk_capture_dimensions()

    def test_changed_capture_settings_are_preserved(self):
        camera = Mock()
        camera.connect.return_value = True
        camera.photo_idle.return_value = True
        camera.picture_format.return_value = struct.pack("<III", 0, 0, 3) + bytes(20)
        camera.picture_storage_format.return_value = 1
        with patch.object(heif, "Camera", return_value=camera):
            with self.assertRaisesRegex(RuntimeError, "照片格式已变更"):
                heif.release_native_photo_memory((3648, 2736), 2)
        camera.set_picture_format.assert_not_called()
        camera.close.assert_called_once()
