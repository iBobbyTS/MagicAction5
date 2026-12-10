import copy
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from daemon.photo.bracket import burst_profiles as burst
from daemon.video.frame_rate import integer_fps_profiles as fps


def fractional_format(resolution, rate):
    return (struct.pack("<BII", resolution, rate * 1000, 1001)
            + bytes(9) + struct.pack("<II", rate * 1000, 1001)).hex()


def factory_settings():
    capabilities = bytearray()
    nodes = []
    current = fractional_format(0x67, 120) + ";"
    for resolution in fps.VIDEO_GEOMETRIES:
        alternatives = [fractional_format(resolution, rate) for rate, *_ in fps.video_rates(resolution)]
        nodes.append({"node_key": ",".join(alternatives) + ";name=factory;"})
        for _, _, fraction, _, _ in fps.video_rates(resolution):
            capabilities.extend((resolution, fraction, 0))
    capability = b"\x02\x00\x00\x01" + struct.pack(
        "<HB", 1 + len(capabilities), len(capabilities) // 3) + capabilities
    camera = {"node_key": "00;", "v_format": {"nodes": nodes, "cur_node": current},
              "camcap_video_format": capability.hex()}
    default = {"node_key": "00;", "camdev": {"nodes": [camera]}}
    return {"topmode": {"nodes": [{"node_key": "01;", "custom_id": {"nodes": [default]}}]}}


class IntegerVideoFormatTest(unittest.TestCase):
    def test_shared_settings_receipt_changes_when_photo_burst_profile_changes(self):
        with patch.object(fps, "burst_profile_digest", side_effect=["old", "new", "new"]):
            old = fps.settings_source(True)
            updated = fps.settings_source(True)
            disabled = fps.settings_source(False)
        self.assertEqual(old.split(":")[1:], ["old", "1"])
        self.assertEqual(updated.split(":")[1:], ["new", "1"])
        self.assertEqual(disabled.split(":")[1:], ["new", "0"])

    def test_photo_profile_round_trip_only_changes_middle_size(self):
        def size(key):
            return {"node_key": key + ";", "time_limited_burst_param": {
                "nodes": [{"node_key": burst.BURST_FIVE + ";factory"}],
                "cur_node": "0000000001;factory",
            }}

        middle = [size("0300") for _ in range(3)]
        large = size("0400")
        branch = {"node_key": "00;", "advance_mode": {"nodes": [
            {"p_storage_format": {"nodes": [{"p_size": {"nodes": [*middle, large]}}]}},
        ]}}
        still = {"node_key": "05;", "custom_id": {"nodes": [
            {"node_key": "00;", "camdev": {"nodes": [branch]}},
        ]}}
        settings = {"topmode": {"nodes": [still]}}
        original = copy.deepcopy(settings)
        burst.configure_middle_burst(settings, True)
        for node in middle:
            self.assertIn(burst.BURST_THREE, node["time_limited_burst_param"]["nodes"][0]["node_key"])
        self.assertNotIn(burst.BURST_THREE, large["time_limited_burst_param"]["nodes"][0]["node_key"])
        burst.configure_middle_burst(settings, False)
        self.assertEqual(settings, original)

    def test_rollback_starts_services_even_if_restore_fails_after_stop(self):
        script = (Path(__file__).resolve().parents[1] / "deploy/integer-fps-runtime.sh").read_text()
        # All device commands are replaced. The overrides are reported as present.
        stubs = """
getprop() { echo qcs8550_ac204; }
test() {
    case "$1" in -f) return 0 ;; -e) return 1 ;; esac
    builtin test "$@"
}
function [ {
    case "$1" in -f) return 0 ;; esac
    builtin [ "$@"
}
timeout() {
    shift
    case "$1:${5-}" in
        /usr/bin/python3:--check-factory-formats) echo check; return "${CHECK_STATUS:-0}" ;;
        /usr/bin/python3:--restore-factory-formats) echo restore; return 78 ;;
        systemctl:*) "$@" ;;
        *) return 126 ;;
    esac
}
systemctl() { echo "$*"; }
rm() { echo remove-overrides; }
sh() { echo compose; }
"""
        for mode in ("rollback", "recover"):
            with self.subTest(mode=mode):
                result = subprocess.run(
                    ["bash", "-s", "--", mode], input=stubs + script,
                    text=True, capture_output=True,
                )
                self.assertEqual(result.returncode, 78, result.stderr)
                events = result.stdout.splitlines()
                self.assertEqual(events[:1], ["check"] if mode == "rollback" else ["stop dji_camera3.service"])
                self.assertLess(events.index("restore"), events.index("remove-overrides"))
                self.assertEqual(events[-2:], ["start qmmf-server.service", "start dji_camera3.service"])
                self.assertIn("rollback incomplete", result.stderr)
        rejected = subprocess.run(
            ["bash", "-s", "--", "rollback"], input="CHECK_STATUS=77\n" + stubs + script,
            text=True, capture_output=True,
        )
        self.assertEqual((rejected.returncode, rejected.stdout), (77, "check\n"))

    def test_night_rules_accept_exact_rates_and_keep_the_iso_limit(self):
        original = b"""{
            "first": {"fps": "5994,5000,4795,2997,2500,2397"},
            "second": {"fps":"5994,5000,4795,2997,2500,2397"},
            "third": {"fps": "5994,5000,4795,2997,2500,2397"},
            "v_format_only_support_iso_40000": "1920x1080_4795,1920x1080_5000,1920x1080_5994",
            "unrelated": "5994"
        }"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "plugins.conf"
            source.write_bytes(original)
            digest = hashlib.sha256(original).hexdigest()
            with patch.object(fps, "PLUGIN_PROFILE", source), patch.object(fps, "PLUGIN_DIGEST", digest):
                result = fps.night_plugin_profile()
            self.assertEqual(source.read_bytes(), original)
        self.assertEqual(result.count("5994,5000,4795,2997,2500,2397,6000,4800,3000,2400"), 3)
        self.assertIn("1920x1080_5994,1920x1080_4800,1920x1080_6000", result)
        self.assertIn('"unrelated": "5994"', result)

    def test_special_rates_keep_factory_resolutions_and_integer_pal_rates(self):
        for mode, size, stock, exact in (
                (fps.NIGHT, 0x10, 6, 16), (fps.TRACK, 0x43, 1, 13),
                (fps.SLOW, 0x10, 7, 24), (fps.SLOW, 0x0A, 8, 12),
                (fps.STILL_LAPSE, 0x67, 3, 14), (fps.MOTION_LAPSE, 0x2D, 3, 14)):
            fractional = bytes([size, stock, 1, 2, 3])
            integer = bytes([size, exact, 1, 2, 3])
            self.assertEqual(fps.video_rate_variant(fractional, True, mode), integer)
            self.assertEqual(fps.video_rate_variant(integer, False, mode), fractional)
            for untouched in (bytes([size, 2, 1, 2, 3]), bytes([size, 5, 1, 2, 3])):
                self.assertEqual(fps.video_rate_variant(untouched, True, mode), untouched)
        for mode, size, stock in ((fps.NIGHT, 0x67, 3), (fps.TRACK, 0x10, 3),
                                  (fps.SLOW, 0x10, 8), (fps.MOTION_LAPSE, 0x0A, 6)):
            value = bytes([size, stock, 0, 0, 0])
            self.assertEqual(fps.video_rate_variant(value, True, mode), value)

    def test_aliases_for_all_normal_sizes_round_trip_to_factory(self):
        factory = factory_settings()
        candidate = fps.add_video_formats(copy.deepcopy(factory))
        camera = fps.normal_video_camera(candidate)
        capabilities = set(struct.iter_unpack("<3B", bytes.fromhex(camera["camcap_video_format"])[7:]))
        formats = {
            fps.format_rational(key)
            for node in camera["v_format"]["nodes"]
            for key in node["node_key"].split(";", 1)[0].split(",")
        }
        for resolution in fps.VIDEO_GEOMETRIES:
            for rate, _, fraction, exact, _ in fps.video_rates(resolution):
                self.assertIn((resolution, rate * 1000, 1000), formats)
                self.assertIn((resolution, exact, 0), capabilities)
                selected = bytes([resolution, fraction, 1, 2, 3])
                integer = bytes([resolution, exact, 1, 2, 3])
                self.assertEqual(fps.video_rate_variant(selected, True), integer)
                self.assertEqual(fps.video_rate_variant(integer, False), selected)
        fps.restore_selected_integer_rate(candidate)
        current = camera["v_format"]["cur_node"].split(";", 1)[0]
        self.assertEqual(fps.format_rational(current), (0x67, 120000, 1000))
        self.assertEqual(fps.remove_video_formats(candidate), factory)

    def test_240_fps_only_aliases_1080p(self):
        factory = factory_settings()
        camera = fps.normal_video_camera(factory)
        camera["v_format"]["cur_node"] = fractional_format(0x0A, 240) + ";"
        candidate = fps.add_video_formats(copy.deepcopy(factory))
        camera = fps.normal_video_camera(candidate)
        fps.restore_selected_integer_rate(candidate)
        current = bytes.fromhex(camera["v_format"]["cur_node"].split(";")[0])
        self.assertEqual(struct.unpack_from("<BII", current), (0x0A, 240000, 1000))
        self.assertEqual(struct.unpack_from("<II", current, 18), (240000, 1000))
        for resolution in (0x10, 0x2D, 0x5F, 0x67):
            requested = bytes([resolution, 8, 0, 0, 0])
            self.assertEqual(fps.video_rate_variant(requested, True), requested)
        self.assertEqual(fps.remove_video_formats(candidate), factory)
