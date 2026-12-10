import concurrent.futures
from itertools import chain, repeat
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


class VideoColorTest(unittest.TestCase):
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

    def test_log_memory_check_only_applies_when_reconfiguring_carrier(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root)
            (runtime / "ready").write_text("123")
            (runtime / "clog2-ready").touch()
            camera = Mock()
            available = 829_999

            def read_file(path, *args, **kwargs):
                if path == "/proc/meminfo":
                    return mock_open(read_data=f"MemAvailable: {available} kB\n")()
                return open(path, *args, **kwargs)

            with (patch.object(vc, "DLOG_RUN", root),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "integer_mode_selected", return_value=False),
                  patch.object(vc, "open", side_effect=read_file, create=True)):
                camera.video_settings.return_value = (0, vc.DLOG_FORMAT)
                with self.assertRaisesRegex(RuntimeError, "可用内存不足"):
                    vc.select_dlog_color(camera, "clog2", root)
                camera.set_video_settings.assert_not_called()
                available = 834_000
                vc.select_dlog_color(camera, "clog2", root)
                camera.set_video_settings.assert_called_once_with(*vc.DLOG_SOURCE)
                camera.set_video_settings.reset_mock()
                camera.video_settings.return_value = vc.DLOG_SOURCE
                available = 700_000
                vc.select_dlog_color(camera, "on", root)
                camera.set_video_settings.assert_not_called()
                self.assertEqual(vc.read_dlog_selection(runtime / "armed")[0], "on")

    def test_clog2_round_trip_retains_original_format_and_dlog_compatibility(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root) / "run"
            runtime.mkdir()
            (runtime / "ready").write_text("123")
            capability = runtime / "clog2-ready"
            armed = runtime / "armed"
            saved = Path(root) / "dlog-selection.json"
            stock = (60, bytes.fromhex("0a06000000"))
            current = stock
            camera = Mock()
            camera.video_settings.side_effect = lambda: current

            def set_video_settings(color, video_format):
                nonlocal current
                current = color, video_format

            def read_file(path, *args, **kwargs):
                if path == "/proc/meminfo":
                    return mock_open(read_data="MemAvailable: 1000000 kB\n")()
                if str(path).startswith("/sys/class/thermal/"):
                    self.fail("C-Log2 selection must not read a thermal sensor")
                return open(path, *args, **kwargs)

            camera.set_video_settings.side_effect = set_video_settings
            with (patch.object(vc, "DLOG_RUN", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=read_file, create=True)):
                with self.assertRaisesRegex(RuntimeError, "C-Log2 recorder unavailable"):
                    vc.select_dlog_color(camera, "clog2", root)
                camera.set_video_settings.assert_not_called()
                capability.touch()
                vc.select_dlog_color(camera, "clog2", root)
                self.assertEqual(current, vc.DLOG_SOURCE)
                self.assertEqual(json.loads(saved.read_text()), ["clog2", 60, "0a06000000"])
                self.assertEqual(armed.read_bytes(), b'["clog2",60,"0a06000000"]')

                armed.unlink()
                vc.select_dlog_color(camera, "restore", root)
                self.assertEqual(armed.read_bytes(), saved.read_bytes())
                vc.select_dlog_color(camera, "on", root)
                self.assertEqual(json.loads(saved.read_text()), [60, "0a06000000"])
                vc.select_dlog_color(camera, "clog2", root)
                self.assertEqual(json.loads(saved.read_text()), ["clog2", 60, "0a06000000"])
                camera.set_video_settings.assert_called_once_with(*vc.DLOG_SOURCE)

                vc.select_dlog_color(camera, "60", root)
                self.assertEqual(current, stock)
                self.assertFalse(saved.exists())
                self.assertFalse(armed.exists())

    def test_failed_clog2_switch_preserves_live_and_saved_dlog(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root) / "run"
            runtime.mkdir()
            (runtime / "ready").write_text("123")
            (runtime / "clog2-ready").touch()
            armed = runtime / "armed"
            saved = Path(root) / "dlog-selection.json"
            original = b'[61,"1006000000"]'
            armed.write_bytes(original)
            saved.write_bytes(original)
            camera = Mock()
            camera.video_settings.return_value = vc.DLOG_SOURCE
            real_save = vc.save_dlog_selection

            def fail_runtime_write(path, selection):
                if Path(path) == armed:
                    raise OSError("runtime file write failed")
                real_save(path, selection)

            def read_file(path, *args, **kwargs):
                if path == "/proc/meminfo":
                    return mock_open(read_data="MemAvailable: 1000000 kB\n")()
                return open(path, *args, **kwargs)

            with (patch.object(vc, "DLOG_RUN", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=read_file, create=True),
                  patch.object(vc, "save_dlog_selection", side_effect=fail_runtime_write)):
                with self.assertRaisesRegex(OSError, "runtime file write failed"):
                    vc.select_dlog_color(camera, "clog2", root)
            camera.set_video_settings.assert_not_called()
            self.assertEqual(armed.read_bytes(), original)
            self.assertEqual(saved.read_bytes(), original)


class CaptureToggleTest(unittest.TestCase):
    def test_manual_interval_start_respects_selected_live_photo(self):
        camera = Mock()
        commands = [("start", None), EndOfInput]
        with (
            patch.object(ml, "Camera", return_value=camera),
            patch.object(ml, "open", mock_open(read_data='{"live_photo": 1}'), create=True),
            patch.object(ml, "receive_command", side_effect=commands),
            patch.object(ml, "write_status") as report,
            patch.object(ml, "log"),
            patch.object(ml.threading, "Thread"),
            patch.object(ml.select, "select"),
            self.assertRaises(EndOfInput),
        ):
            ml.run(Mock())
        camera.connect.assert_not_called()
        self.assertEqual(report.call_args_list[1].args[3], "间隔拍摄需要退出当前拍照功能")

    def test_interval_leaves_graph_untouched_until_photo_buffers_drain(self):
        camera = Mock()
        camera.profile.return_value = 5
        camera.picture_storage_format.return_value = 2
        camera.picture_format.return_value = bytes.fromhex("000000000000000003000000") + bytes(20)

        with patch.object(ml, "native_heif_busy", return_value=True), patch.object(
            ml, "wait_live_photo_drained"
        ) as wait:
            self.assertFalse(ml.prepare_interval(camera)[0])
            wait.assert_not_called()
        with patch.object(ml, "native_heif_busy", return_value=False), patch.object(
            ml, "wait_live_photo_drained", side_effect=RuntimeError("Live Photo 编码器尚未释放")
        ):
            self.assertFalse(ml.prepare_interval(camera)[0])
        camera.set_picture_storage_format.assert_not_called()
        camera.set_picture_format.assert_not_called()

        def check_before_rebuild():
            camera.set_picture_storage_format.assert_not_called()
            camera.set_picture_format.assert_not_called()

        with patch.object(ml, "native_heif_busy", return_value=False), patch.object(
            ml, "wait_live_photo_drained", side_effect=check_before_rebuild
        ), patch.object(ml.time, "sleep"):
            self.assertTrue(ml.prepare_interval(camera)[0])
        camera.set_picture_storage_format.assert_called_once_with(2)
        camera.set_picture_format.assert_called_once()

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

    def test_active_interval_stops_before_shutter_after_leaving_photo(self):
        for target in (1, None):
            camera = Mock(device=None)
            camera.profile.side_effect = [5, target]
            camera.picture_storage_format.return_value = 2
            camera.picture_format.return_value = None
            with (
                self.subTest(target=target),
                patch.object(ml, "Camera", return_value=camera),
                patch.object(ml, "open", mock_open(read_data='{"enabled":1}'), create=True),
                patch.object(ml, "receive_command", side_effect=[("startdelay", None), ("", None), EndOfInput]),
                patch.object(ml, "native_heif_busy", return_value=False),
                patch.object(ml, "wait_live_photo_drained"),
                patch.object(ml, "disable_native_heif"),
                patch.object(ml, "log"),
                patch.object(ml, "write_status") as report,
                patch.object(ml.threading, "Thread"),
                patch.object(ml.time, "sleep"),
                patch.object(ml.time, "monotonic", side_effect=chain([10, 10, 10], repeat(30))),
                patch.object(ml.select, "select"),
                self.assertRaises(EndOfInput),
            ):
                ml.run(Mock())
            camera.shoot_once.assert_not_called()
            camera.close.assert_called_once()
            self.assertEqual(report.call_args.args[:2], (False, 1))

    def test_shoot_once_requires_confirmed_completion(self):
        for states, times, expected in (
            ([1, 0], [0, 1, 2], (True, 0)),
            ([1], [0, 1, 16], (False, -1)),
            ([-9, 0], [0, 1, 2], (False, -9)),
        ):
            with (self.subTest(states=states), patch.object(ml.time, "monotonic", side_effect=times),
                  patch.object(ml.time, "sleep")):
                camera = ml.Camera()
                camera.start_capture = Mock(return_value=0)
                camera.capture_state = Mock(side_effect=states)
                self.assertEqual(camera.shoot_once(), expected)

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
            patch.object(ml.os, "replace"),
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
            rear_address = str(Path(root) / "rear")
            rear.bind(rear_address)
            (Path(root) / "cmd").write_text("profile")
            front.sendto(b"interval 20", endpoint)
            control.send_command(root, "startdelay")
            rear.sendto(b"dlog on", endpoint)
            control.send_command(root, "stop")
            self.assertEqual([control.receive_command(server, root) for _ in range(6)],
                             [("interval 20", None), ("startdelay", None), ("dlog on", rear_address),
                              ("stop", None), ("profile", None), ("", None)])

    def test_video_color_ack_follows_apply_and_camera_close(self):
        for error in (None, RuntimeError("Camera busy")):
            with (
                self.subTest(rejected=bool(error)),
                patch.object(ml, "Camera") as camera,
                patch.object(ml, "receive_command", side_effect=[("dlog clog2", "rear"), EndOfInput]),
                patch.object(ml, "select_dlog_color", side_effect=error) as select_color,
                patch.object(ml, "write_status"),
                patch.object(ml, "log"),
                patch.object(ml.threading, "Thread"),
                patch.object(ml.select, "select"),
            ):
                camera.return_value.device = None
                control_sock = Mock()

                def assert_processed_before_ack(payload, address):
                    self.assertEqual((payload, address), (b"ack", "rear"))
                    select_color.assert_called_once_with(camera.return_value, "clog2", ml.CFG_DIR)
                    camera.return_value.close.assert_called_once()

                control_sock.sendto.side_effect = assert_processed_before_ack
                with self.assertRaises(EndOfInput):
                    ml.run(control_sock)
                control_sock.sendto.assert_called_once()


if __name__ == "__main__":
    unittest.main()
