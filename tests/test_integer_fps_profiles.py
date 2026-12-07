import copy
import struct
import unittest

from daemon import integer_fps_profiles as fps


def fractional_format(resolution, rate):
    return (struct.pack("<BII", resolution, rate * 1000, 1001)
            + bytes(9) + struct.pack("<II", rate * 1000, 1001)).hex()


def factory_settings():
    capabilities = bytearray()
    nodes = []
    current = fractional_format(0x67, 120) + ";"
    for resolution in fps.VIDEO_GEOMETRIES:
        alternatives = [fractional_format(resolution, rate) for rate, *_ in fps.RATES]
        nodes.append({"node_key": ",".join(alternatives) + ";name=factory;"})
        for _, _, fraction, _, _ in fps.RATES:
            capabilities.extend((resolution, fraction, 0))
    capability = b"\x02\x00\x00\x01" + struct.pack(
        "<HB", 1 + len(capabilities), len(capabilities) // 3) + capabilities
    camera = {"node_key": "00;", "v_format": {"nodes": nodes, "cur_node": current},
              "camcap_video_format": capability.hex()}
    default = {"node_key": "00;", "camdev": {"nodes": [camera]}}
    return {"topmode": {"nodes": [{"node_key": "01;", "custom_id": {"nodes": [default]}}]}}


class IntegerVideoFormatTest(unittest.TestCase):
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
            for rate, _, fraction, exact, _ in fps.RATES:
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
