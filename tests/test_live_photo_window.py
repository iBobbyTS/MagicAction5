import os
import struct
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from daemon import live_photo_pair as pair, live_photo_service as service
from daemon import live_photo_timeline as timeline


class LivePhotoWindowTest(unittest.TestCase):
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

    def test_shutter_gaps_preserve_two_intervals_and_the_photo_clock(self):
        stamp = 1_000_000_000
        durations = [50_000_000] * 30 + [150_000_000, 1_010_000_000] + [40_000_000] * 8 + [20_000_000]
        self.assertEqual(sum(durations), timeline.VISIBLE_NS)
        with tempfile.TemporaryDirectory() as root:
            spool = Path(root) / "live.frames"
            blob = bytearray(timeline.HEADER.pack(b"MLLIVE1\0", stamp, stamp,
                                                 stamp + timeline.VISIBLE_NS, 1_500_000_000, 18))
            for index, duration in enumerate(durations):
                blob += timeline.PACKET.pack(stamp, duration, int(index == 0), 1) + b"x"
                stamp += duration
            spool.write_bytes(blob)
            still, leading, wall, frames = timeline.read_spool(spool)
            self.assertEqual((still, leading, wall), (1_500_000_000, 0, 18))
            self.assertEqual(timeline.shutter_gaps(frames, still), {30, 31})
            self.assertEqual(frames[32][0], 2_660_000_000)
            with self.assertRaisesRegex(ValueError, "断流"):
                timeline.shutter_gaps(frames, 500_000_000)
            spool.write_bytes(blob[:-1])
            with self.assertRaisesRegex(ValueError, "帧时间或大小"):
                timeline.read_spool(spool)

    def test_post_window_frame_can_anchor_the_last_visible_gap(self):
        start = 1_000_000_000
        end = start + timeline.VISIBLE_NS
        path_end = end + 300_000_000
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "live.frames"
            blob = bytearray(timeline.HEADER.pack(b"MLLIVE1\0", start, start, end, 1_500_000_000, 18))
            for index in range(28):
                pts = start + index * 50_000_000
                duration = 50_000_000 if index < 27 else end - pts
                blob += timeline.PACKET.pack(pts, duration, int(index == 0), 1) + b"x"
            blob += timeline.PACKET.pack(path_end, 0, timeline.TAIL_ANCHOR, 1) + b"y"
            path.write_bytes(blob)
            replay = Path(root) / "decode.data"
            with replay.open("wb") as encoded:
                still, leading, _, frames = timeline.read_spool(path, encoded)
            self.assertEqual((still, leading), (1_500_000_000, 0))
            self.assertEqual(sum(frames[-2]), timeline.VISIBLE_NS)
            self.assertEqual(frames[-1], (3_300_000_000, 0))
            self.assertEqual(timeline.shutter_gaps(frames, still), {27})
            self.assertEqual(replay.read_bytes(), b"x" * 28 + b"y")
            path.write_bytes(blob + b"z")
            with self.assertRaisesRegex(ValueError, "锚点无效"):
                timeline.read_spool(path)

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
