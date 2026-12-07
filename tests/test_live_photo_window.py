import os
import struct
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from daemon import live_photo_pair as pair, live_photo_service as service


class LivePhotoWindowTest(unittest.TestCase):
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
