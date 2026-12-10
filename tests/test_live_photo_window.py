import io
import os
import struct
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from daemon.photo import session
from daemon.photo.live_photo import live_photo_pair as pair, live_photo_service as service
from daemon.photo.raw import preview_compactor
from tests.test_preview_compactor import sample_jpg


class LivePhotoWindowTest(unittest.TestCase):
    def test_burst_selection_requires_confirmed_single_shot(self):
        with tempfile.TemporaryDirectory() as folder:
            marker = Path(folder) / "live.burst"
            with patch.object(session, "BURST_SELECTION", marker):
                self.assertIsNone(session.read_burst_selection())
                marker.write_bytes(b"0")
                self.assertIs(session.read_burst_selection(), False)
                marker.write_bytes(b"1")
                self.assertIs(session.read_burst_selection(), True)
                marker.write_bytes(b"0")
                self.assertIs(session.read_burst_selection(), False)
                marker.write_bytes(b"")
                self.assertIsNone(session.read_burst_selection())

    def test_deselecting_live_photo_clears_the_retry_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            enabled, warm, failed = (root / name for name in ("enabled", "warm", "failed"))
            for marker in (enabled, warm, failed):
                marker.touch()
            with (patch.object(service, "ENABLE", enabled), patch.object(service, "WARM", warm),
                  patch.object(service, "FAILED", failed)):
                service.enable_live_photo(False)
            self.assertEqual(list(root.iterdir()), [])

    def test_compactor_waits_until_both_live_files_are_published(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root)
            still = folder / "DJI_20261207000000_0123_D.JPG"
            staged = folder / "live.frames.tmp"
            enabled = folder / "live.enabled"
            with patch.object(preview_compactor, "LIVE_RUNTIME", folder):
                self.assertFalse(preview_compactor.live_photo_needs_primary(still, 0.3))
                enabled.touch()
                self.assertTrue(preview_compactor.live_photo_needs_primary(still, 0.3))
                self.assertFalse(preview_compactor.live_photo_needs_primary(still, 6))
                staged.touch()
                enabled.unlink()
                self.assertTrue(preview_compactor.live_photo_needs_primary(still, 6))
                published = folder / "Live" / still.stem
                published.mkdir(parents=True)
                (published / still.name).touch()
                self.assertTrue(preview_compactor.live_photo_needs_primary(still, 6))
                (published / still.with_suffix(".MOV").name).touch()
                self.assertFalse(preview_compactor.live_photo_needs_primary(still, 6))

    def test_live_still_copies_primary_scan_without_the_small_preview(self):
        original, *_ = sample_jpg((3648, 2736), (960, 720))
        layout = preview_compactor.jpg_layout(original)
        scan, end = layout[:2]
        paired = io.BytesIO()
        pair_exif = pair._exif("pair-id")
        # The compactor fixture uses a short synthetic Exif block.
        with (patch.object(pair, "_COPY_BLOCK", 1),
              patch.object(pair, "_exif", return_value=pair_exif)):
            pair._write_jpeg(io.BytesIO(original), paired, len(original), "pair-id")
        data = paired.getvalue()
        out_scan, _, mpf, _ = preview_compactor.jpeg_header(data)
        self.assertIsNone(mpf)
        self.assertEqual(data[out_scan:], original[scan:end])
        compacted = preview_compactor.advance(original, layout)
        with (patch.object(pair, "_exif", return_value=pair_exif),
              self.assertRaisesRegex(ValueError, "缺少完整 JPEG 主图")):
            pair._write_jpeg(io.BytesIO(compacted), io.BytesIO(), len(compacted), "pair-id")

    def test_stock_qtmux_zero_duration_terminal_sample(self):
        # Keep the same packet count as the real camera witness and isolate
        # the terminal entry from the preceding run of nominal durations.
        timings = [(104, 33_333), (1, 0)]
        current = sum(count * delta for count, delta in timings)
        mdhd = struct.pack(">IIIIIHH", 0, 0, 0, 1_000_000, current, 0, 0)
        durations = pair._u32(0, len(timings), *(value for row in timings for value in row))
        table = pair._atom(b"stts", durations) + pair._atom(b"stsz", pair._u32(0, 12, 105))
        media = [
            (b"mdhd", mdhd),
            (b"hdlr", b"\0" * 8 + b"vide"),
            (b"minf", pair._atom(b"stbl", table)),
        ]
        repaired = pair._extend_terminal_video_sample(media, mdhd, current, current+33_333)
        changed = pair._unique(repaired, b"mdhd")
        self.assertEqual(struct.unpack_from(">I", changed, 16)[0], current+33_333)
        with self.assertRaisesRegex(ValueError, "exceeds"):
            pair._extend_terminal_video_sample(media, mdhd, current, current+2*33_333)

    def test_refuses_to_pair_two_stills_near_the_same_shutter(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root)
            timestamp = 1_700_000_000_000_000_000
            first = folder / "DJI_20261207000000_0123_D_A00.JPG"
            first.touch()
            os.utime(first, ns=(timestamp, timestamp))
            with patch.object(service, "media_folders", return_value=[folder]):
                self.assertEqual(service.selected_still(timestamp), first)
                second = folder / "DJI_20261207000000_0124_D_A00.JPG"
                second.touch()
                os.utime(second, ns=(timestamp, timestamp))
                with self.assertRaisesRegex(ValueError, "多张"):
                    service.selected_still(timestamp)
