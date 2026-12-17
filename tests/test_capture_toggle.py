import concurrent.futures
from itertools import chain, repeat
import json
import os
from pathlib import Path
import select
import socket
import tempfile
import threading
import unittest
from unittest.mock import Mock, mock_open, patch

from daemon import control_socket as control, magicaction5 as ml
from daemon.photo import interval as interval_capture, session as photo_session
from daemon.video.color import video_color as vc


class EndOfInput(BaseException):
    pass


class VideoColorTest(unittest.TestCase):
    def test_rejects_unnamed_saved_log_profile(self):
        with tempfile.TemporaryDirectory() as root:
            saved = Path(root) / "video-color-selection.json"
            saved.write_text('[61,"1006000000"]')
            with self.assertRaisesRegex(ValueError, "Invalid saved video color"):
                vc.read_video_color_selection(saved)

    def test_explicit_dlog_and_stock_selections(self):
        for current, saved, selection, expected, armed in (
            ((61, vc.LOG_CARRIER_FORMAT), None, "dlog", vc.LOG_CARRIER, ["dlog", 61, "1006000000"]),
            ((60, vc.LOG_CARRIER_FORMAT), ["dlog", 63, "0a06000000"], "dlog", vc.LOG_CARRIER, ["dlog", 60, "1006000000"]),
            (vc.LOG_CARRIER, ["dlog", 61, "0a06000000"], "dlog", vc.LOG_CARRIER, ["dlog", 61, "0a06000000"]),
            (vc.LOG_CARRIER, ["dlog", 61, "0a06000000"], "60", (60, bytes.fromhex("0a06000000")), None),
            (vc.LOG_CARRIER, ["dlog", 60, "0a06000000"], "61", (61, bytes.fromhex("0a06000000")), None),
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
                with (patch.object(vc, "VIDEO_LOG_RUNTIME", root),
                      patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                      patch.object(vc, "open", side_effect=read_file, create=True)):
                    vc.select_video_color(camera, selection, root)
                if expected == current:
                    camera.set_video_settings.assert_not_called()
                else:
                    camera.set_video_settings.assert_called_once_with(*expected)
                self.assertEqual(json.loads(armed_file.read_text()) if armed_file.exists() else None, armed)
                saved_file = runtime / "video-color-selection.json"
                self.assertEqual(json.loads(saved_file.read_text()) if saved_file.exists() else None, armed)

    def test_restore_after_runtime_directory_is_recreated(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root) / "run"
            runtime.mkdir()
            (runtime / "ready").write_text("123")
            saved = ["dlog", 60, "1003000000"]
            (Path(root) / "video-color-selection.json").write_text(json.dumps(saved))
            camera = ml.Camera()
            camera.video_settings = Mock(return_value=vc.LOG_CARRIER)
            camera.set_video_settings = Mock()
            with (patch.object(vc, "VIDEO_LOG_RUNTIME", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=lambda p, *a, **k:
                      mock_open(read_data="MemAvailable: 1000000 kB\n")() if p == "/proc/meminfo"
                      else open(p, *a, **k), create=True)):
                vc.select_video_color(camera, "restore", root)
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

            with (patch.object(vc, "VIDEO_LOG_RUNTIME", root),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "integer_mode_selected", return_value=False),
                  patch.object(vc, "open", side_effect=read_file, create=True)):
                camera.video_settings.return_value = (0, vc.LOG_CARRIER_FORMAT)
                with self.assertRaisesRegex(RuntimeError, "可用内存不足"):
                    vc.select_video_color(camera, "clog2", root)
                camera.set_video_settings.assert_not_called()
                available = 834_000
                vc.select_video_color(camera, "clog2", root)
                camera.set_video_settings.assert_called_once_with(*vc.LOG_CARRIER)
                camera.set_video_settings.reset_mock()
                camera.video_settings.return_value = vc.LOG_CARRIER
                available = 700_000
                vc.select_video_color(camera, "dlog", root)
                camera.set_video_settings.assert_not_called()
                self.assertEqual(vc.read_video_color_selection(runtime / "armed")[0], "dlog")

    def test_clog2_round_trip_retains_original_format_and_switches_between_log_profiles(self):
        with tempfile.TemporaryDirectory() as root:
            runtime = Path(root) / "run"
            runtime.mkdir()
            (runtime / "ready").write_text("123")
            capability = runtime / "clog2-ready"
            armed = runtime / "armed"
            saved = Path(root) / "video-color-selection.json"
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
            with (patch.object(vc, "VIDEO_LOG_RUNTIME", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=read_file, create=True)):
                with self.assertRaisesRegex(RuntimeError, "C-Log2 recorder unavailable"):
                    vc.select_video_color(camera, "clog2", root)
                camera.set_video_settings.assert_not_called()
                capability.touch()
                vc.select_video_color(camera, "clog2", root)
                self.assertEqual(current, vc.LOG_CARRIER)
                self.assertEqual(json.loads(saved.read_text()), ["clog2", 60, "0a06000000"])
                self.assertEqual(armed.read_bytes(), b'["clog2",60,"0a06000000"]')

                armed.unlink()
                vc.select_video_color(camera, "restore", root)
                self.assertEqual(armed.read_bytes(), saved.read_bytes())
                vc.select_video_color(camera, "dlog", root)
                self.assertEqual(json.loads(saved.read_text()), ["dlog", 60, "0a06000000"])
                vc.select_video_color(camera, "clog2", root)
                self.assertEqual(json.loads(saved.read_text()), ["clog2", 60, "0a06000000"])
                camera.set_video_settings.assert_called_once_with(*vc.LOG_CARRIER)

                vc.select_video_color(camera, "60", root)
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
            saved = Path(root) / "video-color-selection.json"
            original = b'["dlog",61,"1006000000"]'
            armed.write_bytes(original)
            saved.write_bytes(original)
            camera = Mock()
            camera.video_settings.return_value = vc.LOG_CARRIER
            real_save = vc.save_video_color_selection

            def fail_runtime_write(path, selection):
                if Path(path) == armed:
                    raise OSError("runtime file write failed")
                real_save(path, selection)

            def read_file(path, *args, **kwargs):
                if path == "/proc/meminfo":
                    return mock_open(read_data="MemAvailable: 1000000 kB\n")()
                return open(path, *args, **kwargs)

            with (patch.object(vc, "VIDEO_LOG_RUNTIME", str(runtime)),
                  patch.object(vc.os, "readlink", return_value="/usr/bin/qmmf-server"),
                  patch.object(vc, "open", side_effect=read_file, create=True),
                  patch.object(vc, "save_video_color_selection", side_effect=fail_runtime_write)):
                with self.assertRaisesRegex(OSError, "runtime file write failed"):
                    vc.select_video_color(camera, "clog2", root)
            camera.set_video_settings.assert_not_called()
            self.assertEqual(armed.read_bytes(), original)
            self.assertEqual(saved.read_bytes(), original)



class PhotoSessionTest(unittest.TestCase):
    def test_failed_raw_selection_restores_heic_hdr_and_stock_settings(self):
        camera = Mock()
        mode = (3648, 2736, 2, 2)
        settings = {"mode": mode, "hdr": 2, "storage": 2, "preview": mode, "picture": b"original"}
        camera.picture_format.side_effect = lambda: settings["picture"]
        camera.set_picture_format.side_effect = lambda value: settings.update(picture=value)
        camera.picture_storage_format.side_effect = lambda: settings["storage"]
        camera.set_picture_storage_format.side_effect = lambda value: settings.update(storage=value)
        camera.burst_parameters.return_value = (0, 1)

        def set_stock_preview(_):
            settings.update(mode=None, hdr=0, preview=None, picture=b"changed")

        with (
            tempfile.TemporaryDirectory() as directory,
            patch.object(photo_session, "RAW_PREFERENCE", Path(directory) / "raw.selected"),
            patch.object(photo_session, "native_capture_mode", side_effect=lambda: settings["mode"]),
            patch.object(photo_session, "hdr_output_mode", side_effect=lambda: settings["hdr"]),
            patch.object(photo_session, "native_heif_busy", return_value=False),
            patch.object(photo_session, "read_burst_selection", return_value=False),
            patch.object(photo_session, "enable_live_photo") as enable_live,
            patch.object(photo_session, "wait_live_photo_drained") as drained,
            patch.object(photo_session, "exit_direct_heif_preview", side_effect=set_stock_preview),
            patch.object(photo_session, "select_raw_only", side_effect=RuntimeError("RAW 格式未生效")),
            patch.object(photo_session, "write_native_capture_mode",
                         side_effect=lambda *value: settings.update(mode=value)),
            patch.object(photo_session, "set_hdr_output_mode",
                         side_effect=lambda value: settings.update(hdr=value)),
            patch.object(photo_session, "refresh_native_heif_preview",
                         side_effect=lambda _: settings.update(preview=settings["mode"])) as refresh,
            patch("daemon.photo.settings.time.sleep"),
        ):
            photo = photo_session.PhotoSession(
                {"enabled": 0, "computational_photo": 0, "live_photo": 1}, Mock())
            with self.assertRaisesRegex(RuntimeError, "RAW 格式未生效"):
                photo.set_bracket(camera, True)
            enable_live.assert_called_once_with(False)
            drained.assert_called_once_with()
            self.assertEqual(settings, {"mode": mode, "hdr": 2, "storage": 2, "preview": mode,
                                        "picture": b"original"})
            self.assertEqual(photo.heic, 2)
            self.assertTrue(photo.hdr_requested)
            self.assertTrue(photo.live_available(True, photo.single_shot()))
            self.assertFalse(photo.bracket_requested)
            self.assertFalse(photo.transition_failed)

            refresh.side_effect = OSError("取景无响应")
            with self.assertRaisesRegex(RuntimeError, "RAW 格式未生效"):
                photo.set_bracket(camera, True)
            self.assertTrue(photo.transition_failed)
            self.assertFalse(photo.interval_available())
            self.assertFalse(photo.live_available(True, photo.single_shot()))

    def test_burst_suspends_and_restores_live_and_bracket_preferences(self):
        for chosen in ("live_photo", "computational_photo"):
            config = {"enabled": 0, "computational_photo": 0, "live_photo": 0}
            config[chosen] = 1
            with (self.subTest(chosen=chosen),
                  patch.object(photo_session, "native_capture_mode", side_effect=FileNotFoundError),
                  patch.object(photo_session, "disable_native_heif"),
                  patch.object(photo_session, "read_burst_selection") as selection):
                photo = photo_session.PhotoSession(config, Mock())
                for burst in (False, True, None, False):
                    selection.return_value = burst
                    self.assertEqual(photo.bracket_available(), chosen == "computational_photo" and burst is False)
                    self.assertEqual(photo.live_available(True, photo.single_shot()),
                                     chosen == "live_photo" and burst is False)
                self.assertEqual(photo.bracket_requested, chosen == "computational_photo")
                self.assertEqual(photo.live_requested, chosen == "live_photo")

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

        with patch.object(interval_capture, "native_heif_busy", return_value=True), patch.object(
            interval_capture, "wait_live_photo_drained"
        ) as wait:
            self.assertFalse(ml.prepare_interval(camera, Mock())[0])
            wait.assert_not_called()
        with patch.object(interval_capture, "native_heif_busy", return_value=False), patch.object(
            interval_capture, "wait_live_photo_drained", side_effect=RuntimeError("Live Photo 编码器尚未释放")
        ):
            self.assertFalse(ml.prepare_interval(camera, Mock())[0])
        camera.set_picture_storage_format.assert_not_called()
        camera.set_picture_format.assert_not_called()

        def check_before_rebuild():
            camera.set_picture_storage_format.assert_not_called()
            camera.set_picture_format.assert_not_called()

        with patch.object(interval_capture, "native_heif_busy", return_value=False), patch.object(
            interval_capture, "wait_live_photo_drained", side_effect=check_before_rebuild
        ), patch.object(ml.time, "sleep"):
            self.assertTrue(ml.prepare_interval(camera, Mock())[0])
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
                patch.object(interval_capture, "native_heif_busy", return_value=False),
                patch.object(interval_capture, "wait_live_photo_drained"),
                patch.object(photo_session, "disable_native_heif"),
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
        # AF_UNIX socket paths are limited to 104 bytes: use the short TMPDIR
        # supplied by the session, else the repository-local scratch directory.
        scratch = Path(os.environ.get("TMPDIR") or ".agent-work/tmp")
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
                server = str(path / "r" / "command.sock")
                worker = executor.submit(run_daemon)
                try:
                    self.assertTrue(waiting.wait(2))
                    for value, command in ((b"1", b"enable 1"), (b"0", b"enable 0")):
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
        event = interval_capture.struct.pack("<qqHHI", 0, 0, 1, 0x163, 1)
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
                    patch.object(interval_capture, "send_command") as send,
                    patch.object(interval_capture, "open", files, create=True),
                    patch.object(ml, "log"),
                    patch.object(ml.time, "time", return_value=100.0),
                    patch.object(ml.time, "monotonic", return_value=100.0),
                    patch.object(ml.select, "select", side_effect=[([10], [], []), EndOfInput]),
                    self.assertRaises(EndOfInput),
                ):
                    ml.key_monitor({"enabled": enabled, "running": running}, ml.RUN, ml.CFG_DIR, ml.log)

                if expected is None:
                    send.assert_not_called()
                else:
                    send.assert_called_once_with(ml.RUN, expected)

    def test_screen_and_shutter_share_command_socket_without_reading_old_file(self):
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
            rear.sendto(b"video-color dlog", endpoint)
            rear.sendto(b"interval-settings 1 20 1", endpoint)
            control.send_command(root, "stop")
            self.assertEqual([control.receive_command(server) for _ in range(6)],
                             [("interval 20", None), ("startdelay", None), ("video-color dlog", rear_address),
                              ("interval-settings 1 20 1", rear_address), ("stop", None), ("", None)])
            self.assertEqual((Path(root) / "cmd").read_text(), "profile")

    def test_removed_commands_do_not_change_camera_settings(self):
        commands = ((command, None) for command in (
            "0", "1", "enable", "dlog", "dlog on", "dlog clog2", "photo-heif 2",
        ))
        with (
            patch.object(ml, "Camera") as camera,
            patch.object(ml, "receive_command", side_effect=chain(commands, [EndOfInput])),
            patch.object(ml, "select_video_color") as select_color,
            patch.object(photo_session.PhotoSession, "set_interval") as set_interval,
            patch.object(photo_session.PhotoSession, "set_format") as set_format,
            patch.object(ml, "write_status"),
            patch.object(ml, "log"),
            patch.object(ml.threading, "Thread"),
            patch.object(ml.select, "select"),
        ):
            camera.return_value.device = None
            with self.assertRaises(EndOfInput):
                ml.run(Mock())
            select_color.assert_not_called()
            set_interval.assert_not_called()
            set_format.assert_not_called()
            camera.return_value.connect.assert_not_called()

    def test_proxy_record_and_restore_markers_are_independent(self):
        cases = ((None, None, "1", "1"), ({"proxy_record": 0}, None, "0", "1"),
                 ({"proxy_record": 0}, "proxy-record 1", "1", "1"), ({"proxy_restore": 0}, "proxy-restore 1", "1", "1"),
                 ({"proxy_record": 0, "proxy_restore": 0}, "proxy-restore 1", "0", "1"),
                 ({"proxy_record": 0}, "proxy-record 7", "0", "1"), ({"proxy_record": 0}, "proxy-record 01", "0", "1"))
        for stored, command, record, restore in cases:
            with (self.subTest(stored=stored, command=command), tempfile.TemporaryDirectory() as root,
                  patch.object(ml, "CFG_DIR", root), patch.object(ml, "PROXY_RESTORE", str(Path(root) / "run" / "proxy-restore")),
                  patch.object(ml, "PROXY_RECORD", str(Path(root) / "run" / "proxy-record")),
                  patch.object(ml, "Camera") as camera,
                  patch.object(ml, "receive_command", side_effect=[(command, "rear"), EndOfInput] if command else [EndOfInput]),
                  patch.object(ml, "write_status") as report, patch.object(ml, "log"),
                  patch.object(ml.threading, "Thread"), patch.object(ml.select, "select"),
                  patch.object(photo_session, "direct_app_geometry", return_value=None),
                  patch.object(photo_session, "disable_native_heif")):
                camera.return_value.device = None
                if stored is not None:
                    Path(root).mkdir(exist_ok=True)
                    (Path(root) / "config.json").write_text(json.dumps({"heic_quality": 4, "raw_lossless": 1, **stored}))
                with self.assertRaises(EndOfInput):
                    ml.run(Mock())
                run = Path(root) / "run"
                self.assertEqual((run / "proxy-record").read_text(), record)
                self.assertEqual((run / "proxy-restore").read_text(), restore)
                cfg = Path(root) / "config.json"
                if cfg.exists():
                    saved = json.loads(cfg.read_text())
                    if command in ("proxy-record 1", "proxy-restore 1"):
                        self.assertEqual((saved["proxy_record"], saved["proxy_restore"]), (int(record), int(restore)))
                    else:
                        self.assertEqual(saved, {"heic_quality": 4, "raw_lossless": 1, **stored})   # nothing rewritten
                status = report.call_args.kwargs["bracket"]
                self.assertEqual((status["proxy_record"], status["proxy_restore"]), (int(record), int(restore)))

    def test_markers_removed_while_running_are_published_again(self):
        # /run/magicaction5-video-log is qmmf-server's runtime directory: every stop empties it.
        with tempfile.TemporaryDirectory() as root, \
                patch.object(ml, "CFG_DIR", root), patch.object(ml, "PROXY_RESTORE", str(Path(root) / "run" / "proxy-restore")), \
                patch.object(ml, "PROXY_RECORD", str(Path(root) / "run" / "proxy-record")), patch.object(ml, "Camera"), \
                patch.object(ml, "log"), patch.object(ml.threading, "Thread"), patch.object(ml.select, "select"), \
                patch.object(photo_session, "direct_app_geometry", return_value=None), \
                patch.object(photo_session, "disable_native_heif"), patch.object(ml, "write_status") as report:
            (Path(root) / "config.json").write_text(json.dumps({"proxy_record": 0, "proxy_restore": 1}))
            calls = []

            def commands(sock):
                calls.append(1)
                if len(calls) == 1:
                    os.remove(Path(root) / "run" / "proxy-record")
                    os.remove(Path(root) / "run" / "proxy-restore")
                    return "", "rear"
                raise EndOfInput

            with patch.object(ml, "receive_command", side_effect=commands):
                with self.assertRaises(EndOfInput):
                    ml.run(Mock())
            self.assertGreater(len(calls), 1)
            run = Path(root) / "run"
            self.assertEqual(((run / "proxy-record").read_text(), (run / "proxy-restore").read_text()), ("0", "1"))

    def test_proxy_restore_marker_follows_saved_config_and_command(self):
        for stored, command, expected, saved in ((None, None, "1", None), (0, None, "0", 0),
                                                 (1, "proxy-restore 0", "0", 0), (1, "proxy-restore 5", "1", 1)):
            with (self.subTest(stored=stored, command=command), tempfile.TemporaryDirectory() as root,
                  patch.object(ml, "CFG_DIR", root), patch.object(ml, "PROXY_RESTORE", str(Path(root) / "run" / "proxy-restore")),
                  patch.object(ml, "Camera") as camera,
                  patch.object(ml, "receive_command", side_effect=[(command, "rear"), EndOfInput] if command else [EndOfInput]),
                  patch.object(ml, "write_status"), patch.object(ml, "log"),
                  patch.object(ml.threading, "Thread"), patch.object(ml.select, "select"),
                  patch.object(photo_session, "direct_app_geometry", return_value=None),
                  patch.object(photo_session, "disable_native_heif")):
                camera.return_value.device = None
                if stored is not None:
                    Path(root).mkdir(exist_ok=True)
                    (Path(root) / "config.json").write_text(json.dumps({"proxy_restore": stored, "heic_quality": 4, "raw_lossless": 1}))
                with self.assertRaises(EndOfInput):
                    ml.run(Mock())
                self.assertEqual((Path(root) / "run" / "proxy-restore").read_text(), expected)
                cfg = Path(root) / "config.json"
                self.assertEqual(json.loads(cfg.read_text())["proxy_restore"] if cfg.exists() else None, saved)

    def test_encoding_selection_persists_before_ack_and_rejects_busy_or_invalid_changes(self):
        from daemon.photo.heic import heif_service as encoder
        for command, busy, expected in [("heic-quality 3", False, (3, 1)), ("heic-quality 5", False, (4, 1)),
                                        ("raw-lossless 0", False, (4, 0)), ("raw-lossless 0", True, (4, 1)),
                                        ("heic-quality 0", True, (4, 1))]:
            with (self.subTest(command=command, busy=busy), tempfile.TemporaryDirectory() as root,
                  patch.object(encoder, "PHOTO_ENCODING", (4, 1)), patch.object(ml, "CFG_DIR", root),
                  patch.object(ml, "Camera") as camera, patch.object(ml, "native_heif_busy", return_value=busy),
                  patch.object(ml, "receive_command", side_effect=[(command, "rear"), EndOfInput]),
                  patch.object(ml, "write_status") as report, patch.object(ml, "log"),
                  patch.object(ml.threading, "Thread"), patch.object(ml.select, "select"),
                  patch.object(photo_session, "direct_app_geometry", return_value=None),
                  patch.object(photo_session, "disable_native_heif")):
                camera.return_value.device = None
                sock = Mock()
                def verify(*args):
                    self.assertEqual(encoder.PHOTO_ENCODING, expected)
                    status = report.call_args.kwargs["bracket"]
                    self.assertEqual((status["heic_quality"], status["raw_lossless"]), expected)
                    cfg = Path(root) / "config.json"
                    if expected != (4, 1):
                        saved = json.loads(cfg.read_text())
                        self.assertEqual((saved["heic_quality"], saved["raw_lossless"]), expected)
                    else:
                        self.assertFalse(cfg.exists())
                sock.sendto.side_effect = verify
                with self.assertRaises(EndOfInput):
                    ml.run(sock)
                sock.sendto.assert_called_once_with(b"ack", "rear")

    def test_interval_settings_commit_publishes_all_values_and_preserves_them_on_rejection(self):
        for busy, expected in ((False, (20, True, 1)), (True, (10, False, 0))):
            with (
                self.subTest(busy=busy),
                patch.object(ml, "Camera") as camera,
                patch.object(ml, "open", mock_open(read_data='{"interval": 10, "enabled": 0}'), create=True),
                patch.object(ml, "receive_command", side_effect=[("interval-settings 1 20 1", "rear"), EndOfInput]),
                patch.object(ml, "native_heif_busy", return_value=busy),
                patch.object(ml, "write_status") as report,
                patch.object(ml, "log"),
                patch.object(ml.threading, "Thread"),
                patch.object(ml.select, "select"),
                patch.object(ml.os, "replace") as save,
                patch.object(photo_session, "direct_app_geometry", return_value=None),
                patch.object(photo_session, "disable_native_heif") as disable_heif,
            ):
                camera.return_value.device = None
                control_sock = Mock()

                def verify_before_ack(payload, address):
                    self.assertEqual((payload, address), (b"ack", "rear"))
                    verify_selection()

                def verify_selection():
                    self.assertEqual((report.call_args.args[2], report.call_args.args[4],
                                      report.call_args.kwargs["bracket"]["interval_power"]), expected)

                control_sock.sendto.side_effect = verify_before_ack
                with self.assertRaises(EndOfInput):
                    ml.run(control_sock)
                verify_selection()
                self.assertEqual(save.call_count, 0 if busy else 1)
                # PhotoSession also clears transient native buffers on startup.
                self.assertEqual(disable_heif.call_count, 1 if busy else 2)
                control_sock.sendto.assert_called_once_with(b"ack", "rear")

    def test_video_color_ack_follows_apply_and_camera_close(self):
        for error in (None, RuntimeError("Camera busy")):
            with (
                self.subTest(rejected=bool(error)),
                patch.object(ml, "Camera") as camera,
                patch.object(ml, "receive_command", side_effect=[("video-color clog2", "rear"), EndOfInput]),
                patch.object(ml, "select_video_color", side_effect=error) as select_color,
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