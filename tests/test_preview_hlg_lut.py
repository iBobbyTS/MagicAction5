import hashlib
import itertools
import os
from pathlib import Path
import struct
import unittest

import numpy as np

from tools.preview_hlg_lut import (
    BANK_SIZE, BLOB_SIZE, EDGE, HEADER_SIZE, NODES, INPUT_CORRECTION,
    compose_nodes, convert, encode_vig, grid_from_nodes, sample_tetrahedral, unpack_vig,
)
from tools.preview_lut import pack_vig


def axes(edge):
    """table[R,G,B] coordinates in [0,1], with all three axes independent."""
    return np.indices((edge,) * 3).transpose(1, 2, 3, 0).astype(np.float64) / (edge - 1)


def rgb_to_ycbcr(kr, kb):
    """Independent RGB -> Y'CbCr (NCL) derivation for the prefix test."""
    y = np.array([kr, 1 - kr - kb, kb])
    return np.array([y, ([0, 0, 1] - y) / (2 - 2 * kb), ([1, 0, 0] - y) / (2 - 2 * kr)])


class InputMatrix(unittest.TestCase):
    def test_prefix_solves_matrix1_rgb_from_matrix9_decoded_rgb(self):
        decoded_709 = np.linalg.inv(rgb_to_ycbcr(.2126, .0722))
        decoded_2020 = np.linalg.inv(rgb_to_ycbcr(.2627, .0593))
        want = decoded_709 @ np.linalg.inv(decoded_2020)
        np.testing.assert_allclose(INPUT_CORRECTION, want, rtol=0, atol=1e-14)
        # The direction matters: M @ N(2020, YCbCr->RGB) must be T(709).
        np.testing.assert_allclose(INPUT_CORRECTION @ decoded_2020, decoded_709, rtol=0, atol=1e-14)
        np.testing.assert_allclose(INPUT_CORRECTION.sum(axis=1), 1, rtol=0, atol=1e-14)

    def test_non_grey_primaries_and_neutral_take_the_correct_direction(self):
        np.testing.assert_allclose(INPUT_CORRECTION @ [1, 0, 0],
                                   [1.0501, .05479396351282029, .00360245561815666], atol=1e-14)
        np.testing.assert_allclose(INPUT_CORRECTION @ [0, 1, 0],
                                   [-.04607052760070529, .9607428851559577, .00929754438184326], atol=1e-14)
        np.testing.assert_allclose(INPUT_CORRECTION @ [0, 0, 1],
                                   [-.00402947239929471, -.0155368486687779, .9871], atol=1e-14)
        for level in (.125, .5, .875):
            grey = np.array([level] * 3)
            np.testing.assert_allclose(INPUT_CORRECTION @ grey, grey, atol=1e-14)


class Tetrahedral(unittest.TestCase):
    def test_linear_table_matches_in_all_six_tetrahedra(self):
        table = axes(5)[..., ::-1]
        points = np.array(list(itertools.permutations((.7, .3, .1))))
        np.testing.assert_allclose(sample_tetrahedral(table, points), points[..., ::-1], atol=1e-14)

    def test_midpoint_uses_diagonal_average_not_trilinear_mix(self):
        table = np.random.default_rng(7).random((3, 3, 3, 3))
        got = sample_tetrahedral(table, np.array([.25, .25, .25]))
        np.testing.assert_allclose(got, (table[0, 0, 0] + table[1, 1, 1]) / 2, atol=1e-15)

    def test_coordinates_are_clamped_to_the_lut_domain(self):
        table = np.random.default_rng(8).random((3, 3, 3, 3))
        got = sample_tetrahedral(table, np.array([[-1., -1., -1.], [2., 2., 2.]]))
        np.testing.assert_allclose(got[0], table[0, 0, 0])
        np.testing.assert_allclose(got[1], table[2, 2, 2])


class VigLayout(unittest.TestCase):
    def test_stock_four_bank_layout_round_trips_without_channel_or_axis_swaps(self):
        axis = np.indices((EDGE,) * 3).transpose(1, 2, 3, 0)
        wanted = np.stack((axis[..., 0] * 60, axis[..., 1] * 47, axis[..., 2] * 35), axis=-1) / 1023
        flat = wanted.transpose(2, 1, 0, 3).reshape(NODES, 3)
        data = pack_vig(flat)
        np.testing.assert_array_equal(unpack_vig(data), wanted)
        self.assertEqual(encode_vig(wanted), data)
        np.testing.assert_array_equal(grid_from_nodes(flat), wanted)
        self.assertEqual(data[:12], bytes(8) + struct.pack('<I', 1))
        self.assertEqual(data[12:HEADER_SIZE], bytes(HEADER_SIZE - 12))
        self.assertEqual(data[-4:], bytes(4))
        for bank in (1, 2, 3):
            start = HEADER_SIZE + bank * BANK_SIZE * 8 + (BANK_SIZE - 1) * 8
            self.assertEqual(data[start:start + 8], bytes(8))

    def test_unpack_rejects_layouts_other_than_the_known_stock_vig(self):
        valid = pack_vig([(r / 16, g / 16, b / 16)
                          for b in range(17) for g in range(17) for r in range(17)])
        mutations = {
            'size': valid[:-1],
            'mode': bytearray(valid),
            'header': bytearray(valid),
            'trailing': bytearray(valid),
            'padding': bytearray(valid),
            'unused bank': bytearray(valid),
            'value width': bytearray(valid),
        }
        mutations['mode'][8] = 2
        mutations['header'][12] = 1
        mutations['trailing'][-1] = 1
        mutations['padding'][HEADER_SIZE + 6] = 1
        mutations['unused bank'][HEADER_SIZE + BANK_SIZE * 8 + (BANK_SIZE - 1) * 8] = 1
        struct.pack_into('<H', mutations['value width'], HEADER_SIZE, 1024)
        for name, data in mutations.items():
            with self.subTest(name=name), self.assertRaises(ValueError):
                unpack_vig(bytes(data))

    def test_encode_rejects_nonfinite_wrong_shape_or_out_of_range_results(self):
        good = axes(EDGE)
        for bad in (good[..., :2], good[:-1], np.where(good == 0, np.nan, good)):
            with self.subTest(shape=bad.shape), self.assertRaises(ValueError):
                encode_vig(bad)
        with self.assertRaises(ValueError):
            encode_vig(good * 1.01)


class Composition(unittest.TestCase):
    def test_identity_tables_apply_only_the_matrix_prefix_and_no_extra_transfer_curve(self):
        table = axes(EDGE)
        out = compose_nodes(table, table)
        expected = np.clip(table @ INPUT_CORRECTION.T, 0, 1)
        np.testing.assert_allclose(out, expected, rtol=0, atol=1e-13)
        np.testing.assert_allclose(out[8, 8, 8], [.5, .5, .5], atol=1e-14)
        np.testing.assert_allclose(out[16, 0, 0], [1, .05479396351282029, .00360245561815666], atol=1e-13)
        np.testing.assert_allclose(out[0, 16, 0], [0, .9607428851559577, .00929754438184326], atol=1e-13)
        np.testing.assert_allclose(out[0, 0, 16], [0, 0, .9871], atol=1e-13)

    def test_composition_order_is_cube_then_native_after_the_prefix(self):
        cube = np.clip(axes(5) + .25, 0, 1)
        native = 1 - axes(EDGE)
        out = compose_nodes(cube, native)
        pre = np.clip(axes(EDGE) @ INPUT_CORRECTION.T, 0, 1)
        expected = np.clip(1 - np.clip(pre + .25, 0, 1), 0, 1)
        np.testing.assert_allclose(out, expected, rtol=0, atol=1e-13)
        # A swapped order or the old (un-prefixed) BT.709 decoding is a norm.
        no_prefix = np.clip(1 - np.clip(axes(EDGE) + .25, 0, 1), 0, 1)
        swapped = np.clip(.75 - np.clip(1 - axes(EDGE), 0, 1), 0, 1)
        self.assertGreater(np.max(np.abs(out - no_prefix)), .01)
        self.assertGreater(np.max(np.abs(out - swapped)), .01)

    def test_symmetric_gamma_tables_preserve_a_grey_and_monotone_axis(self):
        out = compose_nodes(axes(17) ** 1.5, axes(17) ** .5)
        grey = out[np.arange(17), np.arange(17), np.arange(17)]
        self.assertLess(np.max(np.ptp(grey, axis=1)), 1e-12)
        self.assertTrue(np.all(np.diff(grey, axis=0) >= -1e-14))
        self.assertEqual(grey[0].tolist(), [0., 0., 0.])
        np.testing.assert_allclose(grey[-1], [1., 1., 1.], atol=1e-14)

    def test_convert_rejects_unpinned_source_or_native_payloads(self):
        for cube, native in ((b'', b''), (b'not a cube', b'not a VIG')):
            with self.subTest(cube=cube[:8]), self.assertRaises(ValueError):
                convert(cube, native)


@unittest.skipUnless(os.environ.get('MAGICACTION5_CMT_HLG_CUBE')
                     and os.environ.get('MAGICACTION5_NATIVE_HLG_VIG'),
                     'set MAGICACTION5_CMT_HLG_CUBE and MAGICACTION5_NATIVE_HLG_VIG')
class PinnedComposition(unittest.TestCase):
    def test_highlight_detail_keeps_black_and_spreads_the_window_range(self):
        cube = Path(os.environ['MAGICACTION5_CMT_HLG_CUBE']).read_bytes()
        native = Path(os.environ['MAGICACTION5_NATIVE_HLG_VIG']).read_bytes()
        data = convert(cube, native, highlight_detail=True)
        from daemon.video.color.preview_lut import CMT_HLG_DETAIL
        self.assertEqual(hashlib.sha256(data).hexdigest(), CMT_HLG_DETAIL)
        i = np.arange(17)
        grey = np.rint(unpack_vig(data)[i, i, i] * 1023).astype(int)
        self.assertTrue(np.all(np.ptp(grey, axis=1) <= 1))
        self.assertTrue(np.all(np.diff(grey, axis=0) >= 0))
        self.assertEqual(grey[[0, 4, 12, 13, 14], 0].tolist(), [0, 65, 632, 809, 1023])
        self.assertGreater(grey[14, 0] - grey[12, 0], 360)

    def test_pinned_sources_produce_the_reviewed_table_and_neutral_axis(self):
        cube = Path(os.environ['MAGICACTION5_CMT_HLG_CUBE']).read_bytes()
        native = Path(os.environ['MAGICACTION5_NATIVE_HLG_VIG']).read_bytes()
        payload = convert(cube, native)
        self.assertEqual(len(payload), BLOB_SIZE)
        self.assertEqual(hashlib.sha256(payload).hexdigest(),
                         '6400fef27783ce385f8c8ee6a015bb9a7994d52672fe6bdc64ff72a4eaaa5a14')
        payload_table = unpack_vig(payload)
        quantized = np.rint(payload_table * 1023).astype(np.int16)
        neutral = quantized[np.arange(17), np.arange(17), np.arange(17)]
        self.assertTrue(np.all(np.ptp(neutral, axis=1) <= 1))
        self.assertTrue(np.all(np.diff(neutral, axis=0) >= 0))
        self.assertEqual(neutral[0].tolist(), [0, 0, 0])
        self.assertEqual(neutral[4].tolist(), [65, 65, 65])
        self.assertEqual(neutral[8].tolist(), [372, 372, 372])
        self.assertEqual(neutral[13].tolist(), [954, 954, 954])
        np.testing.assert_array_equal(quantized[16, 0, 0], [1023, 57, 118])
        np.testing.assert_array_equal(quantized[0, 16, 0], [139, 1023, 20])
        np.testing.assert_array_equal(quantized[0, 0, 16], [0, 147, 838])


if __name__ == '__main__':
    unittest.main()
