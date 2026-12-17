import ctypes
import errno
import io
import importlib.util
import json
import os
from contextlib import contextmanager, nullcontext
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

from daemon.photo.heic import heif_dng as dng, heif_service as heif
from daemon.photo.live_photo import live_photo_pair as pair, live_photo_service as live
from daemon.photo import session


class RawSessionTest(unittest.TestCase):
    def test_restore_rearms_after_daemon_restart_with_live_camera_graph(self):
        photo = object.__new__(session.PhotoSession)
        camera = Mock()
        with (patch.object(photo, "raw_requested", return_value=True),
              patch.object(photo, "set_format") as select,
              patch.object(session, "native_heif_busy", return_value=False),
              patch.object(session, "native_heif_ready", return_value=True),
              patch.object(session, "native_capture_mode", side_effect=FileNotFoundError),
              patch.object(session, "direct_app_geometry", return_value=(7296, 5472))):
            photo.restore_raw(camera)
        select.assert_called_once_with(camera, 2)


class PhotoPublicationTest(unittest.TestCase):
    def test_exact_dng_publication_reports_file_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            dng_file = root / "DJI_20261211120000_0001_D.DNG"
            dng_file.write_bytes(b"complete DNG")
            receipt = root / "photo-published"
            info = dng_file.stat()
            with patch.object(heif, "PHOTO_PUBLISHED", receipt):
                self.assertTrue(heif.report_photo_publication(dng_file, dng_file, {"requested_wall_ns": 42}))
            self.assertEqual(stat.S_IMODE(receipt.stat().st_mode), 0o600)
            self.assertEqual(heif.PHOTO_PUBLICATION.unpack(receipt.read_bytes()),
                             (42, info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns))
            self.assertEqual(set(root.iterdir()), {dng_file, receipt})

    def test_fallback_dng_uses_no_catalog_reservation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            name = root / "DJI_20261211120000_0001_D.DNG"
            fallback = root / "DJI_20261211120000_0001_D_001.DNG"
            fallback.write_bytes(b"keep Bayer")
            receipt = root / "photo-published"
            with patch.object(heif, "PHOTO_PUBLISHED", receipt):
                self.assertFalse(heif.report_photo_publication(name, fallback, {"requested_wall_ns": 42}))
                self.assertFalse(heif.report_photo_publication(name.with_suffix(".HEIC"), fallback, {}))
            self.assertFalse(receipt.exists())
            self.assertEqual(fallback.read_bytes(), b"keep Bayer")

    def test_native_dng_name_is_accepted_by_raw_only_consumer(self):
        root = Path("/mnt/media_rw/emulated/DCIM/DJI_001")
        name = root / "DJI_20261211120000_0001_D.DNG"
        self.assertEqual(heif.direct_photo_path(str(name), {root}, raw_only=True), name)
        with self.assertRaises(ValueError):
            heif.direct_photo_path(str(name), {root})


class LensGainTest(unittest.TestCase):
    def test_raw_only_publication_keeps_both_shots_with_the_same_stock_name(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            first = root / "DJI_20261210120000_0001_D.DNG"
            first.write_bytes(b"first")
            stage = root / "stage"
            stage.write_bytes(b"second")
            fd = os.open(root, os.O_RDONLY)
            try:
                second = heif.publish_dng_file(stage, fd, first, unique_name=True)
            finally:
                os.close(fd)
            self.assertEqual(first.read_bytes(), b"first")
            self.assertEqual(second.read_bytes(), b"second")
            self.assertEqual(second.name, first.stem + "_001.DNG")

    def test_dng_corrects_falloff_without_applying_different_rgb_gains(self):
        rows, columns, channels = dng.GAIN_POINTS
        points = rows * columns
        planes = [tuple(base + point / 256 for point in range(points)) for base in (1, 2, 3)]
        isp_gain = sum(planes, ())
        expected = tuple(gain for point in zip(*planes) for gain in point)
        samples = struct.Struct(f">{points * channels}f")
        opcode = dng.lens_opcodes((4000, 2256), isp_gain)
        offset = struct.calcsize(">I4I10I4dI")
        self.assertEqual(samples.unpack_from(opcode, offset),
                         tuple(value for value in planes[1] for _ in range(channels)))

        matrix = dng.fractions(10, 1, 0, 0, 0, 1, 0, 0, 0, 1)
        calibration = {50721: matrix, 50722: matrix, 50714: dng.integers(3, 0, 0, 0, 0)}
        record = {"awb": (1, 1, 1), "predictive": 1, "adrc": 1}
        config = dng.hdr_render_settings(calibration, record, isp_gain)
        self.assertEqual(struct.unpack(f"<{points * channels}f", config[13 * 4:]), expected)


class DngPreviewTest(unittest.TestCase):
    def test_preview_ifd_points_to_jpeg_after_the_unchanged_bayer_strip(self):
        dimensions = (16, 12)
        bayer = b"\x12\x34" * (dimensions[0] * dimensions[1])
        jpeg = b"\xff\xd8test JPEG\xff\xd9"
        record = {"awb": (1, 1, 1), "predictive": 1, "adrc": 1}
        with tempfile.TemporaryFile() as stream:
            stream.seek(dng.HEADER_BYTES)
            stream.write(bayer)
            stream.flush()
            self.assertTrue(dng.write_header(stream.fileno(), dimensions, record, {}, {},
                                             (1,) * 663, preview=(jpeg, 960, 720)))
            stream.seek(0)
            data = stream.read()
        order, root_offset = dng.tiff(data, 0, len(data))
        root = dng.entries(data, order, root_offset, len(data))

        def long_ifd_value(tags, tag):
            return struct.unpack_from("<I", data, tags[tag][2])[0]

        raw_ifd = dng.entries(data, order, long_ifd_value(root, 330), len(data))
        self.assertEqual(long_ifd_value(raw_ifd, 273), dng.HEADER_BYTES)
        self.assertEqual(long_ifd_value(raw_ifd, 279), len(bayer))
        self.assertEqual(long_ifd_value(root, 273), dng.HEADER_BYTES + len(bayer))
        self.assertEqual(long_ifd_value(root, 279), len(jpeg))
        self.assertEqual(data[dng.HEADER_BYTES:], bayer + jpeg)

    def test_catalog_layout_points_to_both_same_exposure_jpegs(self):
        dimensions = (16, 12)
        bayer = b"\x12\x34" * (16 * 12)
        thumbnail = b"\xff\xd8small\xff\xd9"
        preview = b"\xff\xd8screen\xff\xd9"
        record = {"awb": (1, 1, 1), "predictive": 1, "adrc": 1}
        with tempfile.TemporaryFile() as stream:
            stream.seek(dng.HEADER_BYTES)
            stream.write(bayer)
            stream.flush()
            self.assertTrue(dng.write_header(stream.fileno(), dimensions, record, {}, {}, (1,) * 663,
                                             preview=(preview, 960, 720), thumbnail=(thumbnail, 160, 120)))
            stream.seek(0)
            data = stream.read()
        order, root_at = dng.tiff(data, 0, len(data))
        root = dng.entries(data, order, root_at, len(data))
        kind, count, pointer_at = root[330]
        self.assertEqual((kind, count), (4, 2))
        raw_at, screen_at = struct.unpack_from("<II", data, struct.unpack_from("<I", data, pointer_at)[0])
        raw = dng.entries(data, order, raw_at, len(data))
        screen = dng.entries(data, order, screen_at, len(data))
        self.assertEqual(struct.unpack_from("<H", data, root[274][2])[0], 1)
        for directory, width, height, payload in ((root, 160, 120, thumbnail), (raw, 16, 12, bayer),
                                                   (screen, 960, 720, preview)):
            v = lambda tag: struct.unpack_from("<I", data, directory[tag][2])[0]
            self.assertEqual((v(256), v(257), v(279)), (width, height, len(payload)))
            self.assertEqual(data[v(273):v(273) + len(payload)], payload)
        self.assertEqual(data[dng.HEADER_BYTES:], bayer + thumbnail + preview)

    def test_short_thumbnail_write_keeps_single_jpeg_and_bayer(self):
        dimensions = (16, 12)
        bayer = b"\x12\x34" * (16 * 12)
        thumbnail = b"\xff\xd8small\xff\xd9"
        preview = b"\xff\xd8screen\xff\xd9"
        record = {"awb": (1, 1, 1), "predictive": 1, "adrc": 1}
        pwrite = os.pwrite

        def short_thumb(fd, data, offset):
            return pwrite(fd, data[:3] if data == thumbnail else data, offset)

        with tempfile.TemporaryFile() as stream:
            stream.seek(dng.HEADER_BYTES)
            stream.write(bayer)
            stream.flush()
            with patch.object(dng.os, "pwrite", side_effect=short_thumb):
                self.assertTrue(dng.write_header(stream.fileno(), dimensions, record, {}, {}, (1,) * 663,
                                                 preview=(preview, 960, 720), thumbnail=(thumbnail, 160, 120)))
            stream.seek(0)
            data = stream.read()
        order, root_at = dng.tiff(data, 0, len(data))
        root = dng.entries(data, order, root_at, len(data))
        self.assertEqual(root[330][:2], (4, 1))
        self.assertEqual(data[dng.HEADER_BYTES:], bayer + preview)

    def test_thumbnail_encoding_error_keeps_the_main_preview(self):
        yuv = heif.DIRECT_FRAME_LAYOUT.pack(9, 960, 720) + bytes(960 * 720 * 3 // 2)
        preview = (b"preview", 960, 720)
        with (patch.object(heif, "direct_receipt", return_value=yuv),
              patch.object(heif, "encode_dng_jpeg", side_effect=[preview, OSError("test failure")]) as encode):
            self.assertEqual(heif.encode_dng_preview({"timestamp_ns": 9}, (3648, 2736)), (preview, None))
        thumb_args = encode.call_args.args
        self.assertEqual(thumb_args[1:], (160, 120))
        self.assertEqual(len(thumb_args[0]), 160 * 120 * 3 // 2)

    def test_nv21_thumbnail_preserves_chroma_order_and_aspect_ratio(self):
        for width, expected_height in ((960, 120), (1280, 90)):
            nv21 = bytes((17,)) * (width * 720) + b"\x99\x44" * (width * 720 // 4)
            thumb, w, h = heif.scale_dng_thumbnail(nv21, width, 720)
            self.assertEqual((w, h), (160, expected_height))
            self.assertEqual(thumb[:w*h], b"\x11" * (w*h))
            self.assertEqual(thumb[w*h:], b"\x99\x44" * (w*h//4))

    def test_preview_for_a_different_sensor_timestamp_is_not_encoded(self):
        yuv = heif.DIRECT_FRAME_LAYOUT.pack(9, 960, 720) + bytes(960 * 720 * 3 // 2)
        with (patch.object(heif, "direct_receipt", return_value=yuv),
              patch.object(heif.subprocess, "run") as encode):
            with self.assertRaisesRegex(ValueError, "Bayer 曝光不匹配"):
                heif.encode_dng_preview({"timestamp_ns": 10}, (3648, 2736))
        encode.assert_not_called()

    def test_short_optional_jpeg_write_still_saves_the_bayer_dng(self):
        dimensions = (16, 12)
        bayer = bytes(dimensions[0] * dimensions[1] * 2)
        record = {"awb": (1, 1, 1), "predictive": 1, "adrc": 1}
        pwrite = os.pwrite

        def write(fd, data, offset):
            return pwrite(fd, data[:5] if offset else data, offset)

        with tempfile.TemporaryFile() as stream:
            stream.seek(dng.HEADER_BYTES)
            stream.write(bayer)
            stream.flush()
            with patch.object(dng.os, "pwrite", side_effect=write):
                self.assertFalse(dng.write_header(stream.fileno(), dimensions, record, {}, {},
                                                  (1,) * 663, preview=(b"preview JPEG", 960, 720)))
            stream.seek(0)
            data = stream.read()
        order, root_offset = dng.tiff(data, 0, len(data))
        self.assertNotIn(330, dng.entries(data, order, root_offset, len(data)))
        self.assertEqual(data[dng.HEADER_BYTES:], bayer)


class HeifBurstTest(unittest.TestCase):
    def test_thumbnail_stripes_and_batch_use_one_session_without_frame_reordering(self):
        # Import the device worker with only its unavailable shared libraries stubbed.
        path = Path(heif.__file__).with_name("heif_grid.py")
        spec = importlib.util.spec_from_file_location("grid_worker", path)
        grid = importlib.util.module_from_spec(spec)
        with patch.object(ctypes, "CDLL"):
            spec.loader.exec_module(grid)
        small = grid.Thumbnail(640, 480)
        for index in range(3):
            y = ctypes.create_string_buffer(bytes([index]) * (640 * 160))
            uv = ctypes.create_string_buffer(bytes([50 + index, 100 + index]) * (640 * 40))
            small.sample(ctypes.addressof(y), ctypes.addressof(uv), index * 160, 160, 1)
        self.assertEqual(small.filled, 320 * 240 * 3 // 2)
        self.assertEqual(small.storage, b"".join(bytes([i]) * (320 * 80) for i in range(3)) +
                         b"".join(bytes([50 + i, 100 + i]) * (320 * 20) for i in range(3)))
        seen = []
        def encode(planes, *, final):
            seen.append((ctypes.string_at(planes[0], 1), final))
            return [seen[-1][0]]
        with tempfile.TemporaryDirectory() as folder:
            frames = [Path(folder) / name for name in ("03-110.tiles", "01-120.tiles", "02-130.tiles")]
            for i, frame in enumerate(frames):
                frame.with_suffix(".preview").write_bytes(bytes([i]) * len(small.storage))
            with patch.object(grid, "grid_encoder", return_value=nullcontext(encode)) as session:
                result = grid.burst_thumbnails(frames, "packer", 640, 480)
                session.assert_called_once_with(320, 240, "packer", chroma_order="NV21", layout=(1, 1),
                                                bitrate=1200000, auxiliary=True)
                self.assertEqual(seen, [(bytes([0]), False), (bytes([1]), False), (bytes([2]), True)])
                self.assertEqual(result, {frame: bytes([i]) for i, frame in enumerate(frames)})

    def test_large_three_shot_heic_raw_spills_before_encoding(self):
        cases = (
            ((7296, 5472), 3, 2, False, ["spill", "encoder_ready", "--encode-spilled-tiles"]),
            ((8000, 4512), 3, 2, False, ["spill", "encoder_ready", "--encode-spilled-tiles"]),
            ((7296, 5472), 2, 2, False, ["--encode-burst-tiles"]),
            ((7296, 5472), 3, 1, False, ["--encode-burst-tiles"]),
            ((7296, 5472), 3, 2, True, []),
        )
        for dimensions, count, storage, raw_only, expected in cases:
            with self.subTest(dimensions=dimensions, count=count, storage=storage, raw_only=raw_only):
                with tempfile.TemporaryDirectory() as folder:
                    root = Path(folder)
                    burst = root / "burst"
                    burst.mkdir()
                    wall = 1_800_000_000_000_000_000
                    interval = 1000 // (count - 1)
                    plan = burst / "plan"
                    plan.write_bytes(heif.BURST_PLAN.pack(wall, *dimensions, count, interval, storage, 0))
                    plan.chmod(0o600)
                    for name in ("submitted", "capture.done", "raw.done"):
                        (burst / name).touch()
                    pipeline = []
                    with (patch.object(heif, "BURST", burst),
                          patch.object(heif, "DISK_FRAME", root / "frame.nv12"),
                          patch.object(heif, "DIRECT_METADATA", root / "missing-metadata"),
                          patch.object(heif, "direct_shutter_active", return_value=True),
                          patch.object(heif, "direct_app_geometry", return_value=dimensions),
                          patch.object(heif, "media_folders", return_value=()),
                          patch.object(heif, "direct_burst_frames", return_value=[object()]),
                          patch.object(heif, "publish_direct_burst") as publish,
                          patch.object(heif, "spill_burst_raw_pair",
                                       side_effect=lambda *_: pipeline.append("spill")),
                          patch.object(heif, "wait_for_native_encoder",
                                       side_effect=lambda *_: pipeline.append("encoder_ready")),
                          patch.object(heif, "run_burst_worker",
                                       side_effect=lambda args, _: pipeline.append(args[4]))):
                        heif.save_direct_burst((*dimensions, 2, storage), wall, Mock(), raw_only=raw_only)
                    self.assertEqual(pipeline, expected)
                    publish.assert_called_once()

    def test_burst_publishes_current_geometry_after_aspect_change(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            burst = root / "burst"
            burst.mkdir()
            wall = 1_800_000_000_000_000_000
            plan = burst / "plan"
            plan.write_bytes(heif.BURST_PLAN.pack(wall, 4000, 2256, 5, 250, 2, 0))
            plan.chmod(0o600)
            for name in ("submitted", "capture.done", "raw.done"):
                (burst / name).touch()
            frames = [object()]
            with (patch.object(heif, "BURST", burst),
                  patch.object(heif, "DISK_FRAME", root / "frame.nv12"),
                  patch.object(heif, "DIRECT_METADATA", root / "missing-metadata"),
                  patch.object(heif, "direct_shutter_active", return_value=True),
                  patch.object(heif, "direct_app_geometry", return_value=(4000, 2256)) as geometry,
                  patch.object(heif, "run_burst_worker") as encode,
                  patch.object(heif, "media_folders", return_value=()),
                  patch.object(heif, "direct_burst_frames", return_value=frames),
                  patch.object(heif, "publish_direct_burst") as publish):
                heif.save_direct_burst((3648, 2736, 2, 2), wall, Mock())
                self.assertEqual(encode.call_args.args[0][-4:], ["4000", "2256", "5", "raw"])
                self.assertEqual(publish.call_args.kwargs["dimensions"], (4000, 2256))

                encode.reset_mock()
                publish.reset_mock()
                for active, storage in (((3648, 2736), 2), (None, 2), ((4000, 2256), 1)):
                    with self.subTest(active=active, storage=storage):
                        geometry.return_value = active
                        with self.assertRaisesRegex(ValueError, "HEIC 连拍规格无效"):
                            heif.save_direct_burst((3648, 2736, 2, storage), wall, Mock())
                encode.assert_not_called()
                publish.assert_not_called()

    def test_burst_companion_rejects_other_timestamp_and_preserves_chroma_pairs(self):
        with tempfile.TemporaryDirectory() as folder:
            frame = Path(folder) / "02-140.tiles"
            for dims, h in (((4000, 2256), 180), ((7296, 5472), 240)):
                nv21 = b"y" * (320 * h) + b"vu" * (320 * h // 4)
                path = frame.with_suffix(".preview")
                path.write_bytes(nv21)
                with patch.object(heif, "encode_dng_jpeg", side_effect=lambda *args: args):
                    with self.assertRaises(ValueError):
                        heif.burst_companion_preview(frame, 141, dims, None)
                    preview, small = heif.burst_companion_preview(frame, 140, dims, None)
                    self.assertEqual(preview, (nv21, 320, h))
                    self.assertEqual(small[1:], (160, h // 2))
                    self.assertEqual(small[0], b"y" * (80 * h) + b"vu" * (20 * h))
                    path.write_bytes(nv21[:-1])
                    with self.assertRaises(ValueError):
                        heif.burst_companion_preview(frame, 140, dims, None)

    def test_heic_burst_reports_only_actual_heic_files_in_exposure_order(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            parent = root / "DJI_20261211120000_0001_D.HEIC"
            frames = [(root / f"{order:02d}-{stamp}.tiles", root / f"{parent.stem}_{i:03d}.HEIC",
                       {"timestamp_ns": stamp, "requested_wall_ns": 77, "output": str(parent)})
                      for i, (order, stamp) in enumerate(((2, 10), (1, 20), (3, 30)), 1)]
            def pack(args, scratch):
                for frame, _, _ in frames:
                    (Path(args[2]) / frame.with_suffix(".HEIC").name).write_bytes(frame.stem.encode())
            receipt = root / "published"
            with (patch.object(heif, "run_burst_worker", side_effect=pack),
                  patch.object(heif, "capture_result_tiff", return_value=b"metadata"),
                  patch.object(heif, "PHOTO_PUBLISHED", receipt),
                  patch.object(Path, "is_relative_to", return_value=True)):
                heif.publish_direct_burst([], [], root, frames, Mock(), raw=None, dimensions=(4000, 2256))
            self.assertFalse(parent.exists())
            identities = list(heif.PHOTO_PUBLICATION.iter_unpack(receipt.read_bytes()))
            self.assertEqual(len(identities), 3)
            for identity, (frame, out, _) in zip(identities, frames):
                self.assertEqual(out.read_bytes(), frame.stem.encode())
                self.assertEqual(identity[0], 77)
                self.assertEqual(identity[2], out.stat().st_ino)

    def test_raw_burst_publishes_only_dng(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "12.rawz"
            output = root / "DJI_20261210120000_0001_D_001.HEIC"

            def stage(destination, frames, raw, dimensions, **options):
                self.assertTrue(options["raw_only"])
                (destination / frame.with_suffix(".DNG").name).write_bytes(b"Bayer")

            with (patch.object(heif, "stage_burst_dngs", side_effect=stage),
                  patch.object(heif, "run_burst_worker") as encode):
                heif.publish_direct_burst([], [], root, [(frame, output, {"timestamp_ns": 12})],
                                          Mock(), raw=root, dimensions=(3648, 2736), raw_only=True)
            encode.assert_not_called()
            self.assertEqual(output.with_suffix(".DNG").read_bytes(), b"Bayer")
            self.assertFalse(output.exists())

    def test_raw_burst_publishes_ordered_file_identities_after_all_frames(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            group = root / "DJI_20261210120000_0001_D.DNG"
            frames = [(root / f"{stamp}.rawz", root / f"{group.stem}_{index:03d}.HEIC",
                       {"timestamp_ns": stamp, "requested_wall_ns": 42, "output": str(group)})
                      for index, stamp in enumerate((18, 22, 26), 1)]
            receipt = root / "photo-published"

            def stage(destination, frames, *_args, **_kwargs):
                for frame, _, _ in frames:
                    (destination / frame.with_suffix(".DNG").name).write_bytes(frame.stem.encode())
                return True

            with (patch.object(heif, "stage_burst_dngs", side_effect=stage),
                  patch.object(heif, "PHOTO_PUBLISHED", receipt)):
                heif.publish_direct_burst([], [], root, frames, Mock(), raw=root,
                                          dimensions=(3648, 2736), raw_only=True)
            identities = list(heif.PHOTO_PUBLICATION.iter_unpack(receipt.read_bytes()))
            self.assertEqual(len(identities), 3)
            self.assertFalse(group.exists())
            for identity, (frame, output, _) in zip(identities, frames):
                dng = output.with_suffix(".DNG")
                self.assertEqual(dng.read_bytes(), frame.stem.encode())
                st = dng.stat()
                self.assertEqual(identity, (42, st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns))

    def test_pure_l43_nine_shot_uses_refined_reclaim_after_aspect_change(self):
        with tempfile.TemporaryDirectory() as folder:
            request = Path(folder) / "burst.headroom"
            request.write_bytes(heif.BURST_MEMORY_REQUEST.pack(7296, 5472, 1_248_936, 9))
            request.chmod(0o600)
            with (patch.object(heif, "BURST_HEADROOM", request),
                  patch.object(heif, "STAMP", Path(folder) / "shutter"),
                  patch.object(heif, "memory_available", return_value=1_105_000),
                  patch.object(heif, "direct_app_geometry", return_value=(7296, 5472)),
                  patch.object(heif, "recycle_large_burst_pool") as recycle,
                  patch.object(heif, "release_native_photo_memory") as reclaim):
                heif.recover_burst_headroom((8000, 4512, 2, 1), Mock())
            recycle.assert_not_called()
            reclaim.assert_called_once_with((7296, 5472), 1, 1_248_936, refine=True)
            self.assertFalse(request.exists())

    def test_burst_memory_recovery_rejects_request_from_previous_geometry(self):
        with tempfile.TemporaryDirectory() as folder:
            request = Path(folder) / "burst.headroom"
            request.write_bytes(heif.BURST_MEMORY_REQUEST.pack(3648, 2736, 1_048_576, 5))
            request.chmod(0o600)
            with (patch.object(heif, "BURST_HEADROOM", request),
                  patch.object(heif, "STAMP", Path(folder) / "shutter"),
                  patch.object(heif, "memory_available", return_value=1_000_000),
                  patch.object(heif, "direct_app_geometry", return_value=(4000, 2256)),
                  patch.object(heif, "release_native_photo_memory") as reclaim):
                heif.recover_burst_headroom((3648, 2736, 2, 2), Mock())
            reclaim.assert_not_called()
            self.assertFalse(request.exists())

    def test_nine_shot_reclaim_requires_fresh_preview_after_rejected_rebuild(self):
        for fresh in (True, False):
            with self.subTest(fresh=fresh), tempfile.TemporaryDirectory() as folder:
                request = Path(folder) / "burst.headroom"
                request.write_bytes(heif.BURST_MEMORY_REQUEST.pack(8000, 4512, 1_380_000, 9))
                request.chmod(0o600)
                loaded = Path(folder) / "live.pid"
                loaded.write_bytes(b"42")
                loaded.chmod(0o600)
                preview_error = None if fresh else RuntimeError("照片取景尚未连续出帧")
                with (patch.object(heif, "BURST_HEADROOM", request),
                      patch.object(heif, "LOADED", loaded),
                      patch.object(heif, "STAMP", Path(folder) / "shutter"),
                      patch.object(heif, "memory_available", return_value=1_300_000),
                      patch.object(heif, "direct_app_geometry", return_value=(8000, 4512)),
                      patch.object(heif, "recycle_large_burst_pool", side_effect=RuntimeError("重建未接受")),
                      patch.object(heif, "wait_for_photo_preview", side_effect=preview_error) as wait,
                      patch.object(heif, "release_native_photo_memory") as reclaim):
                    heif.recover_burst_headroom((8000, 4512, 2, 2), Mock())
                wait.assert_called_once_with(42)
                if fresh:
                    reclaim.assert_called_once_with((8000, 4512), 2, 1_380_000, refine=True)
                else:
                    reclaim.assert_not_called()
                self.assertFalse(request.exists())

    def test_failed_publication_releases_only_a_proven_native_drain(self):
        for returned in (True, False):
            with self.subTest(returned=returned), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                burst = root / "burst"
                burst.mkdir()
                raw = root / "raw"
                raw.mkdir()
                wall = 1_800_000_000_000_000_000
                plan = burst / "plan"
                plan.write_bytes(heif.BURST_PLAN.pack(wall, 7296, 5472, 9, 375, 2, 0))
                plan.chmod(0o600)
                for marker in ("capture.done", "abort", "raw.done"):
                    (burst / marker).touch()
                for marker, frames in (("submitted", 7), ("capture.drained", 7 if returned else 6)):
                    path = burst / marker
                    path.write_bytes(heif.BURST_COUNT.pack(wall, frames, 0))
                    path.chmod(0o600)
                receipt = root / "burst-drained"
                with (patch.object(heif, "BURST", burst), patch.object(heif, "NATIVE", root),
                      patch.object(heif, "BURST_DRAINED", receipt),
                      patch.object(heif, "burst_raw_directory", return_value=raw),
                      patch.object(heif, "burst_nv21_directory", return_value=root / "nv21"),
                      patch.object(heif.time, "monotonic", side_effect=iter(range(30))),
                      patch.object(heif.time, "sleep"),
                      patch.object(heif, "clear_native_heif_shot")):
                    heif.finish_direct_burst()
                self.assertEqual(receipt.exists(), returned)
                if returned:
                    self.assertEqual(receipt.read_bytes(), struct.pack("<Q", wall))
                self.assertFalse(burst.exists())

    def test_pairs_queued_frames_by_sensor_timestamp_and_shutter(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            output = root / "DJI_20261209120000_0001_D.HEIC"
            wall = 1_800_000_000_000_000_000
            for name in ("01-300.tiles", "02-100.tiles"):
                frame = root / name
                frame.write_bytes(bytes(24))
                frame.chmod(0o777)  # The internal exFAT mount reports its own mode.
            common = {"output": str(output)}
            records = [
                dict(common, timestamp_ns=100, requested_wall_ns=wall + 1, received_wall_ns=wall + 200),
                dict(common, timestamp_ns=300, requested_wall_ns=wall, received_wall_ns=wall + 800),
                dict(common, timestamp_ns=100, requested_wall_ns=wall, received_wall_ns=wall + 900),
            ]
            payload = lambda rows: "".join(json.dumps(row) + "\n" for row in rows).encode()
            self.assertIsNone(heif.direct_burst_frames(root, wall, 2, payload(records[:2]), {root}))
            result = heif.direct_burst_frames(root, wall, 2, payload(records), {root})
            self.assertEqual([(frame.name, name.name, record["frame_wall_ns"]) for frame, name, record in result],
                             [("02-100.tiles", output.stem + "_001.HEIC", wall + 600),
                              ("01-300.tiles", output.stem + "_002.HEIC", wall + 800)])
            duplicate = root / "01-100.tiles"
            duplicate.write_bytes(bytes(24))
            duplicate.chmod(0o600)
            with self.assertRaisesRegex(ValueError, "连拍帧无效"):
                heif.direct_burst_frames(root, wall, 2, payload(records), {root})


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

    def test_live_failure_only_ends_the_matching_shutter(self):
        with tempfile.TemporaryDirectory() as folder:
            video = Path(folder) / "live.heic.frames"
            failure = video.with_name("live.heic.failure")
            failure.write_bytes(b"34 encoder-discontinuity\n")
            failure.chmod(0o600)
            reports = []
            with (patch.object(heif, "HEIC_READY", video),
                  patch.object(heif, "spool_header", side_effect=[FileNotFoundError, (10, 11, 35)])):
                self.assertEqual(heif.wait_for_live_spool(35, reports.append), (10, 11, 35))
            self.assertEqual(reports, [])
            with patch.object(heif, "HEIC_READY", video):
                self.assertIsNone(heif.wait_for_live_spool(34, reports.append))
            self.assertIn("encoder-discontinuity", reports[0])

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
                self.assertFalse(any(path.is_dir() for path in root.iterdir()))

    def test_publishes_yuv_and_direct_tiff_without_a_jpeg_file(self):
        for pixel_format, verified in (("NV12", True), ("NV21", False), ("NV21", True)):
            with self.subTest(pixel_format=pixel_format, verified=verified), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                frame = root / "capture.nv12"
                metadata = root / "capture.tiff"
                output = root / "capture.HEIC"
                paired = root / "Live" / output.name
                paired.parent.mkdir()
                frame.write_bytes(bytes(24))
                tiff = b"II\x2a\x00\x08\x00\x00\x00" + bytes(6)
                metadata.write_bytes(tiff)
                identifier = "FD813F6B-2BEA-4496-A9B3-20D861A7F26D"

                def encode(args, **options):
                    frame_fd, exif_fd = options["pass_fds"]
                    self.assertEqual(args[4], f"{pixel_format.lower()}-fd:{frame_fd}")
                    self.assertEqual(args[9:], [f"tiff-fd:{exif_fd}", identifier])
                    self.assertEqual(os.pread(exif_fd, len(tiff), 0), tiff)
                    Path(args[5]).write_bytes(b"\x00\x00\x00\x0cftypheic")
                    return Mock(returncode=0, stdout="exif-verified\n" if verified else "")

                with (patch.object(heif, "memory_available", return_value=heif.ENCODE_MEMORY),
                      patch.object(heif.subprocess, "run", side_effect=encode)):
                    if verified:
                        self.assertEqual(
                            heif.publish_native_still(frame, output, (4, 4), metadata,
                                                      pixel_format=pixel_format, identifier=identifier, paired_still=paired),
                            output,
                        )
                        self.assertEqual(output.read_bytes(), paired.read_bytes())
                    else:
                        with self.assertRaisesRegex(ValueError, "EXIF"):
                            heif.publish_native_still(frame, output, (4, 4), metadata,
                                                      pixel_format=pixel_format, identifier=identifier, paired_still=paired)
                        self.assertFalse(output.exists())
                        self.assertFalse(paired.exists())
                self.assertEqual(metadata.read_bytes(), tiff)
                self.assertEqual(list(root.rglob("*.JPG")), [])

    def test_concurrent_destination_is_preserved(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            jpeg = root / "photo.JPG"
            frame = root / "capture.nv12"
            output = jpeg.with_suffix(".HEIC")
            jpeg.write_bytes(b"original")
            frame.write_bytes(bytes(24))
            publish = heif.publish_staged_still

            def encode(args, **options):
                Path(args[5]).write_bytes(b"\0\0\0\x0cftypheic")
                return Mock(returncode=0, stdout="exif-verified\n")

            def competing_write(stage, dst, name):
                output.write_bytes(b"concurrent photo")
                publish(stage, dst, name)

            with (patch.object(heif, "memory_available", return_value=heif.ENCODE_MEMORY),
                  patch.object(heif.subprocess, "run", side_effect=encode),
                  patch.object(heif, "publish_staged_still", side_effect=competing_write)):
                with self.assertRaises(FileExistsError):
                    heif.encode_native_still(frame, jpeg, (4, 4))
            self.assertEqual(output.read_bytes(), b"concurrent photo")
            self.assertEqual(jpeg.read_bytes(), b"original")

    def test_parallel_still_keeps_heic_private_until_raw_is_written(self):
        for failed in ("", "encode", "raw"):
            with self.subTest(failed=failed), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                frame = root / "capture.nv12"
                frame.write_bytes(bytes(24))
                metadata = root / "capture.tiff"
                metadata.write_bytes(b"TIFF")
                output = root / "capture.HEIC"
                raw = output.with_suffix(".DNG")
                events = []

                def encode(args, **options):
                    self.assertFalse(raw.exists())
                    events.append("encode")
                    Path(args[5]).write_bytes(b"\0\0\0\x0cftypheic")
                    return Mock(returncode=int(failed == "encode"), stderr="encode failed", stdout="exif-verified\n")

                def finish_raw():
                    self.assertFalse(output.exists())
                    events.append("raw")
                    if failed == "raw":
                        raise RuntimeError("raw failed")
                    raw.write_bytes(b"DNG")

                with (patch.object(heif, "memory_available", return_value=heif.ENCODE_MEMORY),
                      patch.object(heif.subprocess, "run", side_effect=encode)):
                    if failed:
                        with self.assertRaisesRegex(RuntimeError, failed + " failed"):
                            heif.publish_native_still(frame, output, (4, 4), metadata, finish_raw=finish_raw)
                    else:
                        heif.publish_native_still(frame, output, (4, 4), metadata, finish_raw=finish_raw)
                self.assertEqual(events, ["encode", "raw"])
                self.assertEqual(output.exists(), not failed)
                self.assertEqual(raw.exists(), failed != "raw")

    def test_direct_live_heic_and_movie_share_one_identifier(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            output = root / "capture.HEIC"
            frame = root / "capture.nv21"
            metadata = root / "capture.tiff"
            pair = root / "Live"
            pair.mkdir()
            frame.write_bytes(bytes(24))
            metadata.write_bytes(b"II\x2a\x00\x08\x00\x00\x00" + bytes(6))
            identifiers = []
            timing = (23, 42, 81)

            @contextmanager
            def stage(name, spool, capture_timing):
                self.assertEqual(name, output)
                self.assertEqual(capture_timing, timing)
                yield pair, root / "source.mov"

            def mux(movie, destination, identifier, still, visible_start, duration):
                self.assertEqual((still, visible_start, duration), (23, 42, heif.VISIBLE_NS))
                self.assertEqual(destination, pair / "capture.MOV")
                identifiers.append(identifier)

            def encode(args, **options):
                frame_fd, exif_fd = options["pass_fds"]
                self.assertEqual(args[4], f"nv21-fd:{frame_fd}")
                self.assertEqual(args[9], f"tiff-fd:{exif_fd}")
                identifiers.append(args[10])
                Path(args[5]).write_bytes(b"\0\0\0\x0cftypheic")
                return Mock(returncode=0, stdout="exif-verified\n")

            with (patch.object(heif, "stage_live_photo", side_effect=stage),
                  patch.object(heif, "write_paired_movie", side_effect=mux),
                  patch.object(heif, "memory_available", return_value=heif.ENCODE_MEMORY),
                  patch.object(heif.subprocess, "run", side_effect=encode)):
                result = heif.publish_live_heic(frame, output, (4, 4), metadata, timing,
                                                pixel_format="NV21")
            self.assertEqual(result, output)
            self.assertEqual(len(identifiers), 2)
            self.assertEqual(identifiers[0], identifiers[1])
            self.assertEqual((pair / output.name).read_bytes(), output.read_bytes())
            self.assertEqual(list(root.rglob("*.JPG")), [])


class HeifDirectCaptureTest(unittest.TestCase):
    def test_watcher_saves_matching_raw_when_heic_preparation_fails(self):
        class StopWatcher(Exception):
            pass

        for stage_failure, hdr_mode in ((True, 0), (False, 0), (False, 2), (False, 1)):
            with self.subTest(stage_failure=stage_failure, hdr_mode=hdr_mode), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                enabled, stamp, ready = (root / name for name in ("enabled", "stamp", "ready"))
                for path in (enabled, stamp, ready):
                    path.touch()
                output = root / "capture.HEIC"
                dimensions = (7296, 5472)
                record = {"timestamp_ns": 100}
                bayer = ((1, 2, 3), (4, 5, 6))
                events = []

                def save(path, size, source, fields, result):
                    self.assertEqual((size, source, result), (dimensions, record, bayer))
                    path.write_bytes(b"verified RAW")
                    events.append("raw")

                detail = RuntimeError("injected HEIC failure")
                with (
                    patch.multiple(heif, ENABLED=enabled, STAMP=stamp, READY=ready, BURST=root / "burst"),
                    patch.object(heif, "ShotFiles", return_value=Mock(drain=Mock(return_value=[]))),
                    patch.object(heif, "native_capture_mode", return_value=(*dimensions, 2, 2)),
                    patch.object(heif, "live_shutter", return_value=(1, None)),
                    patch.object(heif, "direct_shutter_active", return_value=True),
                    patch.object(heif, "disk_capture_dimensions", return_value=dimensions),
                    patch.object(heif, "direct_photo", return_value=(output, record)),
                    patch.object(heif, "direct_raw_result", return_value=bayer),
                    patch.object(heif, "hdr_output_mode", return_value=hdr_mode),
                    patch.object(heif, "stage_native_frame", side_effect=detail if stage_failure else None,
                                 return_value=(nullcontext(), root / "frame")),
                    patch.object(heif, "wait_for_native_encoder", side_effect=detail),
                    patch.object(heif, "capture_exif_fields", return_value={}),
                    patch.object(heif, "publish_direct_dng", side_effect=save),
                    patch.object(heif, "finish_native_heif_shot", side_effect=lambda *_, **kw: events.append("finish")),
                    patch.object(heif, "clear_native_heif_shot"),
                    patch.object(heif.time, "sleep", side_effect=StopWatcher),
                    self.assertRaises(StopWatcher),
                ):
                    heif.watch_native_heif(Mock())
                self.assertEqual(events, ["finish"] if hdr_mode == 1 else ["raw", "finish"])
                self.assertEqual(output.with_suffix(".DNG").is_file(), hdr_mode != 1)
                self.assertFalse(output.exists())

    def test_only_published_internal_stills_release_before_reclaim(self):
        class StopWatcher(Exception):
            pass

        for receipt_failed, hdr, storage in ((False, 0, 1), (True, 0, 1), (False, 1, 2), (False, 2, 2), (False, 0, 2)):
            with self.subTest(receipt_failed=receipt_failed, hdr=hdr, storage=storage), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                enabled, stamp, ready = (root / name for name in ("enabled", "stamp", "ready"))
                for path in (enabled, stamp, ready):
                    path.touch()
                source = Path("/mnt/media_rw/emulated/DCIM/DJI_001/shot.JPG")
                destination = source.with_suffix(".HEIC")
                record = {"timestamp_ns": 100}
                dimensions = (8000, 4512)
                mode = (*dimensions, 2, storage)
                log = Mock()

                with (
                    patch.multiple(heif, ENABLED=enabled, STAMP=stamp, READY=ready,
                                   BURST=root / "burst", RAW_OUTPUT=root / "raw-output"),
                    patch.object(heif, "ShotFiles", return_value=Mock(drain=Mock(return_value=[]))),
                    patch.object(heif, "native_capture_mode", return_value=mode),
                    patch.object(heif, "live_shutter", return_value=(1, None)),
                    patch.object(heif, "direct_shutter_active", return_value=True),
                    patch.object(heif, "disk_capture_dimensions", return_value=dimensions),
                    patch.object(heif, "direct_photo", return_value=(source, record)),
                    patch.object(heif, "hdr_output_mode", return_value=hdr),
                    patch.object(heif, "direct_raw_result", return_value=((1, 2, 3), (1,) * 663)),
                    patch.object(heif, "stage_native_frame", return_value=(nullcontext(), root / "frame")),
                    patch.object(heif, "wait_for_native_encoder"),
                    patch.object(heif, "publish_direct_heic", return_value=destination),
                    patch.object(heif, "report_photo_publication",
                                 side_effect=OSError("receipt failure") if receipt_failed else None) as report,
                    patch.object(heif, "finish_native_heif_shot", side_effect=StopWatcher) as finish,
                    self.assertRaises(StopWatcher),
                ):
                    heif.watch_native_heif(log)
                report.assert_called_once_with(source, destination, record)
                finish.assert_called_once_with(mode, dimensions, log, published_single_heic=not receipt_failed)

    def test_hdr_companion_is_written_once_after_render_even_on_encoder_error(self):
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                bayer = ((1, 2, 3), (1,) * 663)
                record = {"timestamp_ns": 42}
                output = root / "example.HEIC"
                events = []
                def render(*args, **kwargs):
                    self.assertEqual(kwargs["hdr_source"], (bayer, b"settings"))
                    self.assertTrue(kwargs["single_thumbnail"])
                    events.append("render")
                    if fail:
                        raise RuntimeError("injected failure")
                    kwargs["finish_raw"]()
                    return output
                with (patch.object(heif, "capture_exif_fields", return_value={}),
                      patch.object(heif, "direct_receipt", return_value=b"calibration"),
                      patch.object(dng, "parse_calibration", return_value={}),
                      patch.object(dng, "hdr_render_settings", return_value=b"settings"),
                      patch.object(heif, "encode_dng_preview", return_value=("view", "thumb")),
                      patch.object(heif, "publish_direct_dng", side_effect=lambda *a, **k: events.append("dng")) as save,
                      patch.object(heif, "publish_native_still", side_effect=render),
                      self.assertRaisesRegex(RuntimeError, "injected failure") if fail else nullcontext()):
                    heif.publish_direct_heic(root / "frame", output, (4000, 2256), record, None,
                                             raw_result=bayer, hdr_mode=2, single_thumbnail=True)
                self.assertEqual(events, ["render", "dng"])
                self.assertEqual(save.call_args.kwargs["thumbnail"], "thumb")
                self.assertEqual(save.call_args.kwargs["preview"], "view")

    def test_direct_shutter_must_reference_the_active_receipt(self):
        with tempfile.TemporaryDirectory() as folder:
            stamp = Path(folder) / "shutter"
            direct = Path(folder) / "direct.shutter"
            stamp.touch(mode=0o600)
            direct.touch(mode=0o600)
            with patch.multiple(heif, STAMP=stamp, DIRECT_SHUTTER=direct):
                self.assertFalse(heif.direct_shutter_active())
                direct.unlink()
                os.link(stamp, direct)
                self.assertTrue(heif.direct_shutter_active())
                stamp.unlink()
                self.assertFalse(heif.direct_shutter_active())

    def test_direct_frame_uses_the_matching_capture_metadata(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "direct.frame"
            metadata = root / "direct-metadata.jsonl"
            dcf = root / "DCIM" / "DJI_001"
            output = dcf / "DJI_20261208194804_0076_D.HEIC"
            row = dict(timestamp_ns=17, output=str(output), iso=566, exposure_ns=45454544)
            frame.write_bytes(heif.DIRECT_FRAME_LAYOUT.pack(17, 3648, 2736))
            metadata.write_text(json.dumps(dict(row, timestamp_ns=16)) + "\n")
            frame.chmod(0o600)
            metadata.chmod(0o600)
            with (patch.multiple(heif, DIRECT_FRAME=frame, DIRECT_METADATA=metadata),
                  patch.object(heif, "media_folders", return_value=(dcf,))):
                self.assertIsNone(heif.direct_photo((3648, 2736)))
                with metadata.open("a") as stream:
                    stream.write(json.dumps(row) + "\n")
                self.assertEqual(heif.direct_photo((3648, 2736)), (output, row))
                with self.assertRaises(ValueError):
                    heif.direct_photo((7296, 5472))

    def test_capture_exif_uses_exact_shutter_and_iso(self):
        tiff = heif.capture_result_tiff(dict(iso=566, exposure_ns=45454544))
        root, _ = pair._ifd(tiff, "<", 8)
        exif_offset, = struct.unpack_from("<I", root[0], 8)
        exif, _ = pair._ifd(tiff, "<", exif_offset)
        fields = {struct.unpack_from("<H", entry)[0]: entry for entry in exif}
        numerator, denominator = struct.unpack_from("<II", tiff, struct.unpack_from("<I", fields[0x829a], 8)[0])
        self.assertEqual(numerator * 1_000_000_000, denominator * 45_454_544)
        self.assertEqual(struct.unpack_from("<H", fields[0x8827], 8)[0], 566)
        self.assertNotIn(0x9003, fields)

    def test_direct_raw_requires_bayer_and_gain_from_the_heic_exposure(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            receipt = root / "direct-raw.frame"
            gain = root / "direct-gain.bin"
            receipt.write_bytes(heif.RAW_FRAME.pack(17, 3648, 2736, 1, 2, 3))
            gain.write_bytes(heif.RAW_GAIN.pack(16, *([1.0] * 663)))
            receipt.chmod(0o600)
            gain.chmod(0o600)
            with patch.multiple(heif, DIRECT_RAW_FRAME=receipt, DIRECT_GAIN=gain):
                self.assertIsNone(heif.direct_raw_result({"timestamp_ns": 17}, (3648, 2736)))
                with gain.open("ab") as stream:
                    stream.write(heif.RAW_GAIN.pack(17, *([2.0] * 663)))
                result = heif.direct_raw_result({"timestamp_ns": 17}, (3648, 2736))
                self.assertEqual(result, ((1, 2, 3), (2.0,) * 663))
                with self.assertRaisesRegex(ValueError, "Bayer"):
                    heif.direct_raw_result({"timestamp_ns": 16}, (3648, 2736))


class HeifMemoryReleaseTest(unittest.TestCase):
    def test_refined_reclaim_keeps_scanning_after_one_unavailable_range(self):
        for refine in (True, False):
            with self.subTest(refine=refine):
                available = 1_250_000

                def read_proc(path):
                    if path == Path("/proc/swaps"):
                        return "Filename Type Size Used Priority\n/dev/zram0 partition 1 0 0\n"
                    return "42" if path.name == "producer.pid" else ""

                def advise(*args):
                    nonlocal available
                    if syscall.call_count == 1:
                        ctypes.set_errno(errno.ENOMEM)
                        return -1
                    available = 1_435_000
                    return heif.PAGEOUT_BATCH

                syscall = Mock(side_effect=advise)
                batch = heif.PAGEOUT_BATCH
                pages = io.BytesIO()
                pages.fileno = lambda: 6
                with (patch.object(Path, "read_text", autospec=True, side_effect=read_proc),
                      patch.object(Path, "open", return_value=pages),
                      patch.object(heif, "open", create=True,
                                   side_effect=lambda *_: io.StringIO("SwapFree: 800000 kB\n")),
                      patch.object(heif, "memory_available", side_effect=lambda: available),
                      patch.object(heif, "qmmf_anonymous_ranges", return_value=[(batch, 3 * batch)]),
                      patch.object(heif, "_libc", Mock(syscall=syscall)),
                      patch.object(heif.os, "uname", return_value=Mock(machine="aarch64")),
                      patch.object(heif.os, "readlink", return_value="/usr/bin/qmmf-server"),
                      patch.object(heif.os, "pidfd_open", create=True, return_value=5),
                      patch.object(heif.os, "close"),
                      patch.object(heif.os, "sysconf", return_value=4096),
                      patch.object(heif.os, "pread", side_effect=lambda fd, n, off: struct.pack("<Q", 1 << 63) * (n // 8)),
                      patch.object(heif.time, "sleep")):
                    if refine:
                        heif.pageout_qmmf_anonymous(1_410_000, lambda: True, refine=True)
                    else:
                        with self.assertRaisesRegex(OSError, "相机匿名页回收失败"):
                            heif.pageout_qmmf_anonymous(1_410_000, lambda: True)
                self.assertEqual(syscall.call_count, 2 if refine else 1)

    def setUp(self):
        mount = patch.object(heif, "disk_mount_id", return_value=100)
        self.mock_mount_id = mount.start()
        self.addCleanup(mount.stop)
        scratch = self.enterContext(tempfile.TemporaryDirectory())
        self.enterContext(patch.object(heif, "REBUILD_LOCK", Path(scratch) / "rebuild.lock"))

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

    def test_heap_recovery_never_requests_a_photo_format_change(self):
        for geometry, dimensions, minimum in (
            ((3, 1), (4000, 2256), heif.DISK_CAPTURE_MEMORY),
            ((4, 0), (7296, 5472), heif.LARGE_RECOVERY_MEMORY),
        ):
            with self.subTest(geometry=geometry):
                camera = Mock()
                camera.connect.return_value = True
                camera.photo_idle.return_value = True
                camera.picture_storage_format.return_value = 2
                original = struct.pack("<III", geometry[1], 0, geometry[0]) + bytes(20)
                camera.picture_format.return_value = original

                refine = geometry == (4, 0)

                def reclaim(target, still_idle, *, refine):
                    self.assertEqual(target, minimum)
                    self.assertEqual(refine, geometry == (4, 0))
                    self.assertTrue(still_idle())
                    camera.picture_storage_format.return_value = 1
                    self.assertFalse(still_idle())

                with (patch.object(heif, "Camera", return_value=camera),
                      patch.object(heif, "pageout_qmmf_anonymous", side_effect=reclaim) as release):
                    heif.release_native_photo_memory(dimensions, 2, minimum, refine=refine)
                release.assert_called_once()
                camera.set_picture_format.assert_not_called()
                camera.set_picture_storage_format.assert_not_called()
                camera.close.assert_called_once()

    def test_pageout_ranges_exclude_file_backed_locked_and_device_mappings(self):
        def section(lo, hi, name, locked=0, flags="rd wr mr mw me ac", anonymous=32768):
            return (f"{lo:x}-{hi:x} rw-p 00000000 00:00 0 {name}\n"
                    f"Anonymous: {anonymous} kB\nLocked: {locked} kB\nVmFlags: {flags}\n")

        source = (section(0x10000000, 0x20000000, "[heap]") +
                  section(0x30000000, 0x36000000, "") +
                  section(0x40000000, 0x46000000, "/dmabuf:isp") +
                  section(0x50000000, 0x56000000, "", locked=1) +
                  section(0x60000000, 0x66000000, "", flags="rd wr mr mw io pf") +
                  section(0x70000000, 0x70300000, "", anonymous=3072) +
                  section(0x71000000, 0x71200000, "", locked=2048, anonymous=2048))
        ordinary = [(0x14000000, 0x20000000), (0x30000000, 0x36000000),
                    (0x10000000, 0x14000000)]
        self.assertEqual(heif.qmmf_anonymous_ranges(source), ordinary)
        self.assertEqual(heif.qmmf_anonymous_ranges(source, include_small=True),
                         ordinary + [(0x70000000, 0x70300000)])

    def test_encoder_reclaim_completes_drained_direct_capture_with_shutter_reserved(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        shutter = root / "shutter"
        direct = root / "direct.shutter"
        shutter.touch()
        direct.hardlink_to(shutter)
        dimensions = (3648, 2736)
        minimum = heif.single_photo_encoder_memory(dimensions, False)
        available = minimum - 1

        def reclaim(size, storage, target):
            nonlocal available
            self.assertEqual((size, storage, target), (dimensions, 1, minimum))
            self.assertTrue(shutter.exists())
            self.assertFalse(direct.exists())
            available = target

        with (patch.object(heif, "DIRECT_SHUTTER", direct),
              patch.object(heif, "memory_available", side_effect=lambda: available),
              patch.object(heif, "release_native_photo_memory", side_effect=reclaim) as release,
              patch.object(heif.time, "monotonic", side_effect=range(10))):
            heif.wait_for_native_encoder(dimensions, 1, Mock(), minimum=minimum, complete_direct_capture=True)
        release.assert_called_once_with(dimensions, 1, minimum)
        self.assertTrue(shutter.exists())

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
                        release.assert_called_once_with(dimensions, 2, floor)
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

    def test_published_single_heic_can_finish_before_reclaiming_for_next_shot(self):
        for dimensions, storage, minimum in (((4000, 2256), 1, heif.DISK_CAPTURE_MEMORY),
                                             ((4000, 2256), 2, heif.DISK_CAPTURE_MEMORY),
                                             ((8000, 4512), 1, heif.LARGE_RECOVERY_MEMORY)):
            for needs_recovery in (False, True):
                with (self.subTest(dimensions=dimensions, needs_recovery=needs_recovery),
                      tempfile.TemporaryDirectory() as folder):
                    root = Path(folder)
                    volume = root / "media"
                    volume.mkdir()
                    mode = (*dimensions, 2, storage)
                    raw = root / "direct.raw16"
                    if storage == 2:
                        raw.touch()
                    enabled, stamp, direct, receipt = (root / name for name in
                                                        ("enabled", "shutter", "direct.shutter", "photo-published"))
                    enabled.touch()
                    stamp.touch(mode=0o600)
                    os.link(stamp, direct)
                    receipt.write_bytes(b"published")
                    log = Mock()

                    def reclaim(size, actual_storage, target):
                        self.assertFalse(raw.exists())
                        self.assertEqual((size, actual_storage, target), (dimensions, storage, minimum))
                        self.assertFalse(heif.direct_shutter_active())
                        self.assertTrue(stamp.exists())
                        self.assertTrue(heif.native_heif_busy())
                        self.assertEqual(receipt.read_bytes(), b"published")
                        heif.reserve_native_frame(*mode[:3])
                        raise RuntimeError("simulated reclaim failure")

                    with (patch.multiple(heif, ENABLED=enabled, STAMP=stamp, DIRECT_SHUTTER=direct, DIRECT_RAW=raw,
                                         PHOTO_PUBLISHED=receipt, DISK_FRAME=volume / ".scratch" / "frame.nv12",
                                         SLOT=root / "slot", REQUEST=root / "request", READY=root / "ready",
                                         REJECT=root / "reject", HEIC_READY=root / "live-ready"),
                          self.media_mount(volume), patch.object(heif, "native_capture_mode", return_value=mode),
                          patch.object(heif, "memory_available", return_value=minimum - int(needs_recovery)),
                          patch.object(heif, "release_native_photo_memory", side_effect=reclaim) as release,
                          patch.object(heif, "reserve_disk_slot") as reserve):
                        self.assertTrue(heif.finish_native_heif_shot(mode, dimensions, log, published_single_heic=True))
                        reserve.assert_not_called()
                    self.assertEqual(release.call_count, int(needs_recovery))
                    self.assertFalse(stamp.exists())
                    self.assertFalse(direct.exists())
                    self.assertFalse(raw.exists())
                    self.assertEqual(receipt.read_bytes(), b"published")
                    if needs_recovery:
                        log.assert_called_once_with("HEIC 缓冲恢复: simulated reclaim failure")
                    else:
                        log.assert_not_called()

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

            def rebuild(dimensions, storage, minimum):
                self.assertEqual((dimensions, storage, minimum), (mode[:2], 2, heif.LARGE_RECOVERY_MEMORY))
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

    def test_disk_ticket_is_private_and_describes_the_volume_without_a_frame(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            armed = root / "enabled"
            armed.touch()
            slot = root / "slot.nv12"
            frame = root / "media" / "frame.nv12"
            with (patch.object(heif, "SLOT", slot), patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "ENABLED", armed), patch.object(heif, "STAMP", root / "shutter"),
                  self.media_mount(root)):
                heif.reserve_disk_slot()
                fd = os.open(frame.parent, os.O_RDONLY)
                try:
                    info, size = heif.disk_ticket_stat(slot.read_bytes(), fd, heif.VOLUME_MAGIC)
                finally:
                    os.close(fd)
            self.assertEqual(stat.S_IMODE(slot.stat().st_mode), 0o600)
            self.assertTrue(os.path.samestat(info, frame.parent.stat()))
            self.assertEqual(size, 0)
            self.assertFalse(frame.exists())

    def test_disk_reservation_recovers_orphan_after_storage_returns(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            armed = root / "enabled"
            slot = root / "slot.nv12"
            frame = root / "media" / "frame.nv12"
            frame.parent.mkdir()
            armed.touch()
            frame.write_bytes(bytes(8192))
            # The next slot must not publish an orphan, even if an old
            # writer still holds its inode.
            with (frame.open("rb") as interrupted, patch.object(heif, "SLOT", slot),
                  patch.object(heif, "DISK_FRAME", frame), patch.object(heif, "ENABLED", armed),
                  patch.object(heif, "STAMP", root / "shutter"),
                  patch.object(heif, "REQUEST", root / "request"),
                  patch.object(heif, "READY", root / "ready"),
                  self.media_mount(root)):
                heif.reserve_disk_slot()
                self.assertTrue(slot.exists())
                self.assertFalse(frame.exists())
                self.assertEqual(os.fstat(interrupted.fileno()).st_size, 8192)

    def test_stale_disk_ticket_is_replaced_before_the_next_shutter(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            slot = root / "slot.nv12"
            shutter = root / "shutter"
            enabled = root / "enabled"
            enabled.touch()
            frame = root / "media" / "frame.nv12"
            frame.parent.mkdir()
            old = frame.parent.stat()
            slot.write_bytes(heif.DISK_TICKET.pack(heif.VOLUME_MAGIC, old.st_dev, old.st_ino, 0, 100))
            frame.parent.rename(root / "detached")
            with (patch.object(heif, "SLOT", slot), patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "STAMP", shutter), patch.object(heif, "ENABLED", enabled),
                  patch.object(heif, "REQUEST", root / "request"),
                  patch.object(heif, "READY", root / "ready"),
                  patch.object(heif, "REJECT", root / "reject"), self.media_mount(root),
                  patch.object(heif, "memory_available", return_value=910000)):
                heif.reserve_native_frame(3648, 2736, 2)
                magic, _, inode, size, mount = heif.DISK_TICKET.unpack(slot.read_bytes())
            self.assertEqual((magic, inode, size, mount), (heif.VOLUME_MAGIC, frame.parent.stat().st_ino, 0, 100))
            self.assertNotEqual(inode, old.st_ino)
            self.assertFalse(frame.exists())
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
                heif.reserve_disk_slot()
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

    def test_failed_disk_capture_removes_only_its_partial_frame(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            request = root / "request"
            with (patch.object(heif, "DISK_FRAME", frame),
                  patch.object(heif, "SLOT", root / "slot"),
                  patch.object(heif, "REQUEST", request),
                  patch.object(heif, "READY", root / "ready")):
                for replaced in (False, True):
                    with self.subTest(replaced=replaced):
                        frame.write_bytes(b"partial")
                        with frame.open("rb") as original:
                            info = os.fstat(original.fileno())
                            request.write_bytes(heif.DISK_TICKET.pack(heif.DISK_MAGIC, info.st_dev,
                                                                      info.st_ino, 8192, 100))
                            if replaced:
                                replacement = root / "replacement"
                                replacement.write_bytes(b"other frame")
                                replacement.replace(frame)
                            self.assertTrue(heif.clear_native_heif_shot(keep_ticket=True))
                        self.assertFalse(request.exists())
                        if replaced:
                            self.assertEqual(frame.read_bytes(), b"other frame")
                        else:
                            self.assertFalse(frame.exists())

    def test_disk_frame_moves_the_captured_file_without_copy(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            frame = root / "frame.nv12"
            pixels = bytes(range(48))
            frame.write_bytes(pixels + bytes(4096 - len(pixels)))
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
                self.assertFalse(staged.exists())
            clear.assert_called_once_with(keep_ticket=True)

    def test_disk_slot_does_not_reserve_capacity_for_any_geometry(self):
        with tempfile.TemporaryDirectory() as folder:
            absent = Path(folder) / "missing"
            with (patch.object(heif, "SLOT", absent), patch.object(heif, "STAMP", absent),
                  patch.object(heif, "memory_available", return_value=910000),
                  patch.object(heif, "reserve_disk_slot") as reserve):
                heif.reserve_native_frame(3648, 2736, 2)
            reserve.assert_called_once_with()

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
