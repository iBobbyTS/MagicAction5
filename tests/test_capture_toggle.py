import concurrent.futures
import json
from pathlib import Path
import select
import socket
import tempfile
import threading
import unittest
from unittest.mock import Mock, mock_open, patch

from daemon import control_socket as control, magiclapse as ml, video_color as vc


class EndOfInput(BaseException):
    pass


class DlogColorTest(unittest.TestCase):
    def test_explicit_dlog_and_stock_selections(self):
        for current, saved, selection, expected, armed in (
            ((61, vc.DLOG_FORMAT), None, "on", vc.DLOG_SOURCE, [61, "1006000000"]),
            ((60, vc.DLOG_FORMAT), [63, "0a06000000"], "on", vc.DLOG_SOURCE, [60, "1006000000"]),
            (vc.DLOG_SOURCE, [61, "0a06000000"], "on", vc.DLOG_SOURCE, [61, "0a06000000"]),
            (vc.DLOG_SOURCE, [61, "0a06000000"], "60", (60, bytes.fromhex("0a06000000")), None),
            (vc.DLOG_SOURCE, [60, "0a06000000"], "61", (61, bytes.fromhex("0a06000000")), None),
        ):
            with self.subTest(current=current, saved=saved, selection=selection), tempfile.TemporaryDirectory() as root:
                runtime = Path(root)
                (runtime / "ready").write_text("123")
                armed_file = runtime / "armed"
                if saved is not None:
                    armed_file.write_text(json.dumps(saved))
                meminfo = Path("/proc/meminfo")

                def read_file(path, *args, **kwargs):
                    if Path(path) == meminfo:
                        return mock_open(read_data="MemAvailable: 1000000 kB\n")()
                    return open(path, *args, **kwargs)

                camera = ml.Camera()
                camera.video_settings = Mock(return_value=current)
                camera.set_video_settings = Mock()
                with (patch.object(vc, "DLOG_RUN", root),
                      patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                      patch.object(vc, "open", side_effect=read_file, create=True)):
                    vc.select_dlog_color(camera, selection, root)
                if expected == current:
                    camera.set_video_settings.assert_not_called()
                else:
                    camera.set_video_settings.assert_called_once_with(*expected)
                self.assertEqual(json.loads(armed_file.read_text()) if armed_file.exists() else None, armed)
                saved_file = runtime / "dlog-selection.json"
                self.assertEqual(json.loads(saved_file.read_text()) if saved_file.exists() else None, armed)
                self.assertFalse((runtime / "pending").exists())

    def test_restore_after_runtime_directory_is_recreated(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root) / "run"
            runtime.mkdir()
            (runtime / "ready").write_text("123")
            saved = [60, "1003000000"]
            (Path(root) / "dlog-selection.json").write_text(json.dumps(saved))
            camera = ml.Camera()
            camera.video_settings = Mock(return_value=vc.DLOG_SOURCE)
            camera.set_video_settings = Mock()
            with (patch.object(vc, "DLOG_RUN", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=lambda p, *a, **k:
                      mock_open(read_data="MemAvailable: 1000000 kB\n")() if p == "/proc/meminfo"
                      else open(p, *a, **k), create=True)):
                vc.select_dlog_color(camera, "restore", root)
            camera.set_video_settings.assert_not_called()
            self.assertEqual(json.loads((runtime / "armed").read_text()), saved)


class CaptureToggleTest(unittest.TestCase):
    def test_shutter_start_rejects_video_or_unknown_mode(self):
        for command in ("startdelay", "startphoto"):
            for profile in (1, None):
                with self.subTest(command=command, profile=profile):
                    camera = ml.Camera()
                    camera.set_profile = Mock(return_value=-1)
                    camera.set_picture_storage_format = Mock()
                    camera.connect = Mock(return_value=True)
                    camera.profile = Mock(return_value=profile)
                    camera.close = Mock()
                    with (
                        patch.object(ml, "Camera", return_value=camera),
                        patch.object(ml, "open", mock_open(read_data='{"enabled": 1}'), create=True),
                        patch.object(ml, "receive_command", side_effect=[(command, None), EndOfInput]),
                        patch.object(ml, "log"),
                        patch.object(ml, "write_status") as report,
                        patch.object(ml.threading, "Thread"),
                        patch.object(ml.time, "sleep"),
                        patch.object(ml.select, "select"),
                        self.assertRaises(EndOfInput),
                    ):
                        ml.run(Mock())
                    camera.connect.assert_called_once_with()
                    camera.profile.assert_called_once_with()
                    camera.set_profile.assert_not_called()
                    camera.set_picture_storage_format.assert_not_called()
                    camera.close.assert_called_once_with()
                    self.assertTrue(all(not call.args[0] for call in report.call_args_list))

    def test_enable_changes_only_when_idle(self):
        camera = Mock()
        camera.profile.return_value = 5
        commands = iter(("enable 1", "startdelay", "enable 0", "stop", "enable 0"))
        snapshots, saved, published = [], [], []
        listener = Mock()
        report = Mock()
        enable_sock = Mock()
        enable_sock.recvfrom.side_effect = BlockingIOError

        def next_command(*_):
            try:
                return next(commands), None
            except StopIteration:
                raise EndOfInput from None

        def snapshot(*_):
            snapshots.append(listener.call_args.kwargs["args"][0].copy())
            published.append(report.call_args.args[4])

        with (
            patch.object(ml, "Camera", return_value=camera),
            patch.object(ml, "open", mock_open(read_data='{"enabled": 0}'), create=True),
            patch.object(ml.os, "makedirs"),
            patch.object(ml, "receive_command", side_effect=next_command),
            patch.object(ml, "prepare_interval", return_value=(True, "")),
            patch.object(ml, "log"),
            patch.object(ml, "write_status", report),
            patch.object(ml.threading, "Thread", listener),
            patch.object(ml.time, "monotonic", return_value=100.0),
            patch.object(ml.select, "select", side_effect=snapshot),
            patch.object(ml.json, "dump", side_effect=lambda cfg, _: saved.append(cfg["enabled"])),
            self.assertRaises(EndOfInput),
        ):
            ml.run(enable_sock)

        self.assertEqual([(s["enabled"], s["running"]) for s in snapshots],
                         [(True, False), (True, True), (True, True),
                          (True, False), (False, False)])
        self.assertEqual(saved, [1, 0])
        self.assertEqual(published, [True, True, True, True, False])
        camera.close.assert_called_once_with()

    def test_enable_socket_wakes_wait_and_acks_published_config(self):
        scratch = Path(".agent-work/tmp")
        scratch.mkdir(parents=True, exist_ok=True)
        waiting = threading.Event()
        stop = threading.Event()
        real_select = select.select

        def wait_for_enable(readable, writable, exceptional, timeout):
            self.assertEqual(timeout, 0.25)
            waiting.set()
            # 扩大等待窗口，测试必须由 socket 就绪唤醒，而非碰巧等到定时轮询。
            return real_select(readable, writable, exceptional, 3)

        def run_daemon():
            def wait_or_stop(*args):
                if stop.is_set():
                    raise EndOfInput
                return wait_for_enable(*args)

            with patch.object(ml.select, "select", side_effect=wait_or_stop):
                try:
                    ml.main()
                except EndOfInput:
                    pass

        with tempfile.TemporaryDirectory(dir=scratch, prefix="enable-") as root:
            path = Path(root)
            with (
                patch.object(ml, "RUN", str(path / "r")),
                patch.object(ml, "CFG_DIR", str(path / "c")),
                patch.object(ml, "key_monitor"),
                patch.object(ml, "Camera") as camera,
                concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor,
                socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client,
            ):
                camera.return_value.device = None
                client.bind(str(path / "client"))
                client.settimeout(2)
                server = str(path / "r" / "enable.sock")
                worker = executor.submit(run_daemon)
                try:
                    self.assertTrue(waiting.wait(2))
                    for value, command in ((b"1", b"enable 1"), (b"0", b"0")):
                        client.sendto(command, server)
                        self.assertEqual(client.recv(16), b"ack")
                        cfg = json.loads((path / "c" / "config.json").read_text())
                        status = json.loads((path / "r" / "status.json").read_text())
                        self.assertEqual(cfg["enabled"], int(value))
                        self.assertEqual(status["enabled"], int(value))
                    camera.return_value.connect.assert_not_called()
                finally:
                    stop.set()
                    if waiting.is_set():
                        client.sendto(b"stop-test", server)
                    worker.result(timeout=4)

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
                    patch.object(ml, "send_command") as send,
                    patch.object(ml, "open", files, create=True),
                    patch.object(ml, "log"),
                    patch.object(ml.time, "time", return_value=100.0),
                    patch.object(ml.time, "monotonic", return_value=100.0),
                    patch.object(ml.select, "select", side_effect=[([10], [], []), EndOfInput]),
                    self.assertRaises(EndOfInput),
                ):
                    ml.key_monitor({"enabled": enabled, "running": running})

                if expected is None:
                    send.assert_not_called()
                else:
                    send.assert_called_once_with(ml.RUN, expected)

    def test_screen_and_shutter_commands_share_fifo(self):
        with (tempfile.TemporaryDirectory() as root,
              socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as server,
              socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as front,
              socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as rear):
            endpoint = str(Path(root) / control.SOCKET_NAME)
            server.bind(endpoint)
            server.setblocking(False)
            (Path(root) / "cmd").write_text("profile")
            front.sendto(b"interval 20", endpoint)
            control.send_command(root, "startdelay")
            rear.sendto(b"dlog on", endpoint)
            control.send_command(root, "stop")
            self.assertEqual([control.receive_command(server, root)[0] for _ in range(6)],
                             ["interval 20", "startdelay", "dlog on", "stop", "profile", ""])


if __name__ == "__main__":
    unittest.main()
