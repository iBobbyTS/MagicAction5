import unittest
from unittest.mock import Mock, mock_open, patch

from daemon import magiclapse as ml


class EndOfInput(BaseException):
    pass


class CaptureToggleTest(unittest.TestCase):
    def test_enable_changes_only_when_idle(self):
        camera = Mock()
        camera.prepare.return_value = (True, "")
        camera.profile.return_value = 5
        commands = iter(("enable 1", "startdelay", "enable 0", "stop", "enable 0"))
        snapshots, saved = [], []
        listener = Mock()

        def next_command():
            try:
                return next(commands)
            except StopIteration:
                raise EndOfInput from None

        def snapshot(_):
            snapshots.append(listener.call_args.kwargs["args"][0].copy())

        with (
            patch.object(ml, "Camera", return_value=camera),
            patch.object(ml, "open", mock_open(read_data='{"enabled": 0}'), create=True),
            patch.object(ml.os, "makedirs"),
            patch.object(ml, "read_cmd", side_effect=next_command),
            patch.object(ml, "log"),
            patch.object(ml, "write_status"),
            patch.object(ml.threading, "Thread", listener),
            patch.object(ml.time, "monotonic", return_value=100.0),
            patch.object(ml.time, "sleep", side_effect=snapshot),
            patch.object(ml.json, "dump", side_effect=lambda cfg, _: saved.append(cfg["enabled"])),
            self.assertRaises(EndOfInput),
        ):
            ml.main()

        self.assertEqual([(s["enabled"], s["running"]) for s in snapshots],
                         [(True, False), (True, True), (True, True),
                          (True, False), (False, False)])
        self.assertEqual(saved, [1, 0])
        camera.close.assert_called_once_with()

    def test_record_key_can_stop_with_config_off(self):
        event = ml.struct.pack("<qqHHI", 0, 0, 1, 0x163, 1)
        for running, enabled, expected in (
            (False, False, None), (False, True, "startdelay"),
            (True, False, "stop"), (True, True, "stop"),
        ):
            with self.subTest(running=running, enabled=enabled):
                files = mock_open()

                def open_input(path, _):
                    if path == "/dev/input/event0":
                        return 10
                    raise FileNotFoundError(path)

                with (
                    patch.object(ml.os, "open", side_effect=open_input),
                    patch.object(ml.os, "read", return_value=event),
                    patch.object(ml.os, "rename") as rename,
                    patch.object(ml, "open", files, create=True),
                    patch.object(ml, "log"),
                    patch.object(ml.time, "time", return_value=100.0),
                    patch.object(ml.select, "select", side_effect=[([10], [], []), EndOfInput]),
                    self.assertRaises(EndOfInput),
                ):
                    ml.key_monitor({"enabled": enabled, "running": running})

                if expected is None:
                    rename.assert_not_called()
                else:
                    files().write.assert_called_with(expected)
                    rename.assert_called_once_with(ml.RUN + "/cmd.tmp", ml.RUN + "/cmd")


if __name__ == "__main__":
    unittest.main()
