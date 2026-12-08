import os
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

from daemon import heif_service as heif, live_photo_service as live, photo_bracket
from daemon.camera_control import picture_geometry


class HeifJpegCleanupTest(unittest.TestCase):
    def test_live_receipt_matches_exact_shutter_and_keeps_the_pair_separate(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            receipt = root / "shutter"
            video = root / "live.heic.frames"
            receipt.touch()
            with patch.object(heif, "STAMP", receipt):
                self.assertEqual(heif.live_shutter(), (receipt.stat().st_mtime_ns, None))
                receipt.write_bytes(heif.LIVE_RECEIPT.pack(35))
                self.assertEqual(heif.live_shutter(), (receipt.stat().st_mtime_ns, 35))
            video.touch()
            with (patch.object(heif, "HEIC_READY", video),
                  patch.object(heif, "spool_header", side_effect=[(10, 11, 34), (12, 13, 35)])):
                self.assertEqual(heif.wait_for_live_spool(35), (12, 13, 35))
            self.assertFalse(video.exists())

    def test_live_pause_drains_video_before_encoding_and_clears_after_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            marker = Path(folder) / "live.heic.encoding"
            drained = []
            def check():
                self.assertTrue(marker.is_file())
                drained.append(True)

            with (patch.object(live, "HEIC_ENCODING", marker),
                  patch.object(live, "wait_live_photo_drained", side_effect=check),
                  self.assertRaisesRegex(RuntimeError, "test failure")):
                with live.pause_for_heic():
                    self.assertEqual(drained, [True])
                    self.assertTrue(marker.is_file())
                    raise RuntimeError("test failure")
            self.assertFalse(marker.exists())

    def test_only_removes_jpeg_after_verified_heic_is_published(self):
        for verified in (False, True):
            with self.subTest(verified=verified), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                jpeg = root / "photo.JPG"
                raw = root / "photo.DNG"
                frame = root / "capture.nv12"
                jpeg.write_bytes(b"original")
                raw.write_bytes(b"raw")
                frame.write_bytes(bytes(24))

                def encode(args, **options):
                    self.assertEqual(os.fstat(options["pass_fds"][1]).st_ino, jpeg.stat().st_ino)
                    Path(args[5]).write_bytes(b"\0\0\0\x0cftypheic")
                    return Mock(returncode=0, stdout="exif-verified\n" if verified else "")

                with (patch.object(heif, "memory_available", return_value=heif.ENCODE_MEMORY),
                      patch.object(heif.subprocess, "run", side_effect=encode)):
                    if verified:
                        result = heif.encode_native_still(frame, jpeg, (4, 4))
                        self.assertTrue(result.is_file())
                        self.assertFalse(jpeg.exists())
                    else:
                        with self.assertRaisesRegex(ValueError, "EXIF"):
                            heif.encode_native_still(frame, jpeg, (4, 4))
                        self.assertEqual(jpeg.read_bytes(), b"original")
                        self.assertFalse(jpeg.with_suffix(".HEIC").exists())
                self.assertEqual(raw.read_bytes(), b"raw")
                self.assertFalse((root / ".ml-heic-carriers").exists())


class HeifMemoryReleaseTest(unittest.TestCase):
    def setUp(self):
        mount = patch.object(heif, "disk_mount_id", return_value=100)
        self.mock_mount_id = mount.start()
        self.addCleanup(mount.stop)

    def media_mount(self, mount):
        real_stat = Path.stat

        def stat_with_mount(path, *args, **kwargs):
            result = real_stat(path, *args, **kwargs)
            if path == mount.parent:
                fields = list(result)
                fields[2] ^= 1  # st_dev of the filesystem below the mount
                return os.stat_result(fields)
            return result

        return patch.object(Path, "stat", new=stat_with_mount)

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
              patch.object(photo_bracket, "health") as health,
              patch.object(photo_bracket, "PHOTO_PREVIEW_PID", Mock(**{"read_text.return_value": "1234"})),
              patch.object(photo_bracket, "wait_for_photo_preview") as preview,
              patch.object(heif.time, "sleep")):
            heif.release_native_photo_memory((4000, 2256), 2)
        requests = [call.args[0] for call in camera.set_picture_format.call_args_list]
        self.assertEqual([picture_geometry(value) for value in requests], [(3, 0), (3, 1)])
        self.assertEqual([call.args[0] for call in health.call_args_list],
                         [photo_bracket.ACTIVE_MEMORY, photo_bracket.MEDIUM_MEMORY])
        self.assertEqual([call.args[0] for call in preview.call_args_list], [1234, 1234, 1234])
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
              patch.object(photo_bracket, "health") as health,
              patch.object(photo_bracket, "PHOTO_PREVIEW_PID", Mock(**{"read_text.return_value": "1234"})),
              patch.object(photo_bracket, "wait_for_photo_preview"),
              patch.object(heif.time, "sleep")):
            heif.release_native_photo_memory((7296, 5472), 2)
        self.assertEqual([call.args[0] for call in health.call_args_list],
                         [photo_bracket.ACTIVE_MEMORY, photo_bracket.MEDIUM_MEMORY])
        self.assertEqual(camera.picture_format(), original)

    def test_disk_capture_recovers_only_when_the_next_shot_needs_memory(self):
        with tempfile.TemporaryDirectory() as folder:
            volume = Path(folder) / "media"
            volume.mkdir()
            enabled = Path(folder) / "enabled"
            enabled.touch()
            shutter = Path(folder) / "shutter"
            shutter.touch()
            with (patch.object(heif, "ENABLED", enabled), patch.object(heif, "STAMP", shutter),
                  patch.object(heif, "DISK_FRAME", volume / ".scratch" / "frame.nv12"),
                  patch.object(heif, "native_capture_mode") as selection,
                  patch.object(heif, "memory_available") as available,
                  patch.object(heif, "release_native_photo_memory") as release):
                for dimensions, floor in (((3648, 2736), heif.DISK_CAPTURE_MEMORY),
                                          ((7296, 5472), heif.LARGE_RECOVERY_MEMORY),
                                          ((8000, 4512), heif.LARGE_RECOVERY_MEMORY)):
                    mode = (*dimensions, 2, 2)
                    selection.return_value = mode
                    available.return_value = floor - 1
                    heif.recover_disk_capture_memory(mode, dimensions, Mock())
                    release.assert_not_called()
                    with self.media_mount(volume):
                        heif.recover_disk_capture_memory(mode, dimensions, Mock())
                        release.assert_called_once_with(dimensions, 2)
                        release.reset_mock()
                        available.return_value = floor
                        heif.recover_disk_capture_memory(mode, dimensions, Mock())
                        release.assert_not_called()
                with self.media_mount(volume):
                    available.return_value = 850_000
                    selection.return_value = (4000, 2256, 2, 2)
                    heif.recover_disk_capture_memory(mode, dimensions, Mock())
                    selection.return_value = mode
                    shutter.unlink()
                    heif.recover_disk_capture_memory(mode, dimensions, Mock())
                    release.assert_not_called()

    def test_large_finish_releases_shutter_after_draining_live_and_rebuilding(self):
        mode = (8000, 4512, 2, 2)
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            volume = root / "media"
            volume.mkdir()
            enabled = root / "enabled"
            enabled.touch()
            shutter = root / "shutter"
            shutter.touch()
            rejected = root / "reject"
            rejected.touch()
            paused = root / "paused"
            log = Mock()

            def rebuild(dimensions, storage):
                self.assertEqual((dimensions, storage), (mode[:2], 2))
                self.assertTrue(shutter.exists())
                self.assertTrue(paused.exists())
                self.assertFalse(rejected.exists())
                raise RuntimeError("mock rebuild failure")

            with (patch.object(heif, "ENABLED", enabled), patch.object(heif, "STAMP", shutter),
                  patch.object(heif, "SLOT", root / "slot"), patch.object(heif, "REQUEST", root / "request"),
                  patch.object(heif, "READY", root / "ready"), patch.object(heif, "REJECT", rejected),
                  patch.object(heif, "HEIC_READY", root / "clip"), patch.object(live, "HEIC_ENCODING", paused),
                  patch.object(live, "wait_live_photo_drained") as drain, self.media_mount(volume),
                  patch.object(heif, "DISK_FRAME", volume / ".scratch" / "frame.nv12"),
                  patch.object(heif, "native_capture_mode", return_value=mode),
                  patch.object(heif, "memory_available", return_value=900_000),
                  patch.object(heif, "release_native_photo_memory", side_effect=rebuild) as release):
                self.assertTrue(heif.finish_native_heif_shot(mode, mode[:2], log, pause_live=True))
                drain.assert_called_once()
                release.assert_called_once()
            self.assertFalse(shutter.exists())
            self.assertFalse(paused.exists())
            log.assert_called_once_with("HEIC 缓冲恢复: mock rebuild failure")

    def test_disk_ticket_is_private_and_describes_the_reserved_file(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            armed = root / "enabled"
            armed.touch()
            slot = root / "slot.nv12"
            frame = root / "media" / "frame.nv12"
            with (patch.object(heif, "SLOT", slot), patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "ENABLED", armed), patch.object(heif, "STAMP", root / "shutter"),
                  self.media_mount(root),
                  patch.object(heif.os, "posix_fallocate", side_effect=lambda fd, _start, size:
                               os.ftruncate(fd, size), create=True)):
                heif.reserve_disk_frame(8193)
                info, length = heif.disk_frame_stat(slot.read_bytes())
            self.assertEqual(stat.S_IMODE(slot.stat().st_mode), 0o600)
            self.assertEqual(length, 8193)
            self.assertEqual(info.st_size, 12288)

    def test_disk_reservation_recovers_orphan_after_storage_returns(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            armed = root / "enabled"
            slot = root / "slot.nv12"
            frame = root / "media" / "frame.nv12"
            frame.parent.mkdir()
            armed.touch()
            frame.write_bytes(bytes(8192))
            # An interrupted mount can remove the ticket while the backing
            # inode is still open. The new ticket must refer to a new inode.
            with (frame.open("rb") as interrupted, patch.object(heif, "SLOT", slot),
                  patch.object(heif, "DISK_FRAME", frame), patch.object(heif, "ENABLED", armed),
                  patch.object(heif, "STAMP", root / "shutter"),
                  patch.object(heif, "REQUEST", root / "request"),
                  patch.object(heif, "READY", root / "ready"),
                  self.media_mount(root),
                  patch.object(heif.os, "posix_fallocate", side_effect=lambda fd, _start, size:
                               os.ftruncate(fd, size), create=True)):
                heif.reserve_disk_frame(8193)
                info, length = heif.disk_frame_stat(slot.read_bytes())
                self.assertNotEqual(info.st_ino, os.fstat(interrupted.fileno()).st_ino)
                self.assertEqual(length, 8193)

    def test_stale_disk_ticket_is_replaced_before_the_next_shutter(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            slot = root / "slot.nv12"
            shutter = root / "shutter"
            enabled = root / "enabled"
            enabled.touch()
            frame = root / "media" / "frame.nv12"
            frame.parent.mkdir()
            frame.touch()
            with frame.open("rb") as detached_frame:
                old = os.fstat(detached_frame.fileno())
                slot.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, old.st_dev, old.st_ino,
                                                       heif.DISK_CAPACITY, 100))
                replacement = frame.with_suffix(".replacement")
                replacement.touch()
                os.replace(replacement, frame)
                with (patch.object(heif, "SLOT", slot), patch.object(heif, "DISK_FRAME", frame),
                      patch.object(heif, "STAMP", shutter), patch.object(heif, "ENABLED", enabled),
                      patch.object(heif, "REQUEST", root / "request"),
                      patch.object(heif, "READY", root / "ready"),
                      patch.object(heif, "REJECT", root / "reject"), self.media_mount(root),
                      patch.object(heif, "memory_available", return_value=910000),
                      patch.object(heif.os, "posix_fallocate", side_effect=lambda fd, _start, size:
                                   os.ftruncate(fd, size), create=True)):
                    heif.reserve_native_frame(3648, 2736, 2)
                    current, length = heif.disk_frame_stat(slot.read_bytes())
                self.assertNotEqual(current.st_ino, old.st_ino)
                self.assertEqual(length, heif.DISK_CAPACITY)
            self.assertFalse(shutter.exists())

    def test_same_disk_and_inode_are_stale_on_a_new_mount(self):
        with tempfile.TemporaryDirectory() as folder:
            frame = Path(folder) / "frame.nv12"
            frame.touch()
            info = frame.stat()
            ticket = heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev, info.st_ino,
                                           heif.DISK_CAPACITY, 100)
            with patch.object(heif, "DISK_FRAME", frame):
                self.assertTrue(os.path.samestat(heif.disk_frame_stat(ticket)[0], info))
                self.mock_mount_id.return_value = 101
                with self.assertRaisesRegex(ValueError, "暂存已改变"):
                    heif.disk_frame_stat(ticket)

    def test_stale_ticket_recovery_does_not_take_an_active_shutter(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            slot = root / "slot.nv12"
            shutter = root / "shutter"
            slot.write_bytes(b"stale")
            shutter.touch()
            with (patch.object(heif, "SLOT", slot), patch.object(heif, "STAMP", shutter),
                  patch.object(heif, "clear_native_heif_shot") as clear):
                self.assertFalse(heif.retire_stale_disk_slot())
            clear.assert_not_called()
            self.assertTrue(shutter.exists())
            self.assertEqual(slot.read_bytes(), b"stale")

    def test_detached_internal_media_does_not_reserve_on_root_filesystem(self):
        with tempfile.TemporaryDirectory() as folder:
            frame = Path(folder) / "media" / "frame.nv12"
            with patch.object(heif, "DISK_FRAME", frame):
                heif.reserve_disk_frame(8193)
            self.assertFalse(frame.parent.exists())

    def test_ticket_is_released_if_media_becomes_read_only_during_cleanup(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            frame.touch()
            info = frame.stat()
            slot = root / "slot.nv12"
            slot.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev, info.st_ino,
                                                   heif.DISK_CAPACITY, 100))
            shutter = root / "shutter"
            shutter.touch()
            real_unlink = os.unlink

            def unplugged_unlink(path, **kwargs):
                if path == frame.name and "dir_fd" in kwargs:
                    raise PermissionError("USB owns the media volume")
                return real_unlink(path, **kwargs)

            with (patch.object(heif, "SLOT", slot), patch.object(heif, "STAMP", shutter),
                  patch.object(heif, "DISK_FRAME", frame), patch.object(heif, "REQUEST", root / "request"),
                  patch.object(heif, "READY", root / "ready"), patch.object(heif, "REJECT", root / "reject"),
                  patch.object(heif.os, "unlink", side_effect=unplugged_unlink)):
                self.assertTrue(heif.clear_native_heif_shot())
            self.assertTrue(frame.exists())
            self.assertFalse(shutter.exists())
            self.assertFalse(slot.exists())

    def test_disk_frame_reuses_the_preallocated_file_without_copy(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            pixels = bytes(range(48))
            frame.write_bytes(pixels + bytes(8192 - len(pixels)))
            info = frame.stat()
            ready = root / "ready.nv12"
            ready.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev, info.st_ino, len(pixels), 100))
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
                ready.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev, info.st_ino,
                                                        4000 * 2256 * 3 // 2, 100))
                self.assertEqual(heif.disk_capture_dimensions(), (4000, 2256))
                ready.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev, info.st_ino, 48, 100))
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
