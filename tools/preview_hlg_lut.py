#!/usr/bin/env python3
"""Bake Canon C-Log2 -> CMT HLG -> AC204 stock HLG VIG into one 17^3 VIG.

The HDR viewfinder now presents the same BT.2020 primaries, HLG transfer and
BT.2020 non-constant-luminance matrix (9/18/9) that the stock HLG mode uses.
The input pixels are unchanged, so decoding them with matrix 9 produces a
different RGB triplet than the old matrix 1 path.  The first stage maps that
BT.2020-decoded RGB back to the RGB that BT.709 would have produced before
evaluating the Canon CMT HLG cube.  The second stage samples the stock HLG
VIG at the cube result.  CMT HLG already contains the HLG transfer encoding;
no further OETF/EOTF is applied here.  Only the host converter lives in this
file; display metadata and hardware access are outside its responsibility.
"""
import argparse
import hashlib
import struct
from pathlib import Path

import numpy as np

try:
    from tools.preview_lut import BANK_SIZE, BLOB_SIZE, EDGE, HEADER_SIZE, NODES, load_cube, pack_vig
except ImportError:  # ``python3 tools/preview_hlg_lut.py``
    from preview_lut import BANK_SIZE, BLOB_SIZE, EDGE, HEADER_SIZE, NODES, load_cube, pack_vig


CMT_HLG_65_SHA256 = '3473c70b8112d2aff9361c56c04c840468625cbb3dcff79e98b9e6c5f1e451ce'
NATIVE_HLG_VIG_SHA256 = '4f4ed2aea9286b0ca47643fad7d4f1616548a3914f820293f41bbc935209e778'


def _rgb_to_ycbcr(kr, kb):
    """BT.2020/709 non-constant-luminance RGB -> Y'CbCr rows."""
    y = np.array([kr, 1 - kr - kb, kb], dtype=np.float64)
    return np.array([
        y,
        ([0.0, 0.0, 1.0] - y) / (2 - 2 * kb),
        ([1.0, 0.0, 0.0] - y) / (2 - 2 * kr),
    ], dtype=np.float64)


# The display has decoded the input with the BT.2020 NCL matrix.  To recover
# the RGB that matrix 1 would have produced for the same Y'CbCr:
#   RGB_709 = inv(m709) @ m2020 @ RGB_2020
# where m(kr, kb) is RGB -> Y'CbCr (Y', Cb, Cr row order).  This is the
# transpose-free inverse solve, not an RGB gamut conversion: neutral RGB is
# unchanged and row sums are one.
INPUT_CORRECTION = np.linalg.solve(
    _rgb_to_ycbcr(.2126, .0722), _rgb_to_ycbcr(.2627, .0593))


def grid_from_nodes(nodes):
    """Reshape red-fastest cube nodes to table[R, G, B] (axes R, G, B)."""
    values = np.asarray(nodes, dtype=np.float64)
    if values.ndim != 2 or values.shape[1] != 3:
        raise ValueError('expected a flat list of RGB nodes')
    edge = round(len(values) ** (1 / 3))
    if edge < 2 or edge ** 3 != len(values):
        raise ValueError('expected a square 3D LUT')
    # Source order is blue slowest and red fastest.  Transpose only the
    # spatial axes; keep the RGB tuple in the last axis.
    return values.reshape(edge, edge, edge, 3).transpose(2, 1, 0, 3).copy()


def unpack_vig(data):
    """Validate a mode-1 VIG and return float table[R, G, B, 0..2].

    The stock SDE_VIG_3D_LUT_GAMUT_V6 payload has a 204-byte header with
    mode 1 and scale/offset disabled.  Four interleaved banks hold 17^3
    10-bit RGB triples as <B,G,R,0> 16-bit lanes.  The final slot of banks
    1..3 is unused and must stay zero.  Reject layouts that do not match
    this known stock table instead of guessing at their contents.
    """
    data = bytes(data)
    if len(data) != BLOB_SIZE:
        raise ValueError('invalid VIG size')
    if (data[:8] != bytes(8) or struct.unpack_from('<I', data, 8)[0] != 1
            or any(data[12:HEADER_SIZE])):
        raise ValueError('expected mode-1 VIG with scale and offset disabled')
    if data[-4:] != bytes(4):
        raise ValueError('nonzero trailing VIG bytes')
    words = np.frombuffer(data, dtype='<u2', count=4 * BANK_SIZE * 4,
                          offset=HEADER_SIZE).reshape(4, BANK_SIZE, 4)
    if np.any(words[..., 3]):
        raise ValueError('nonzero VIG padding word')
    if np.any(words[..., :3] > 1023):
        raise ValueError('VIG value exceeds 10 bits')
    if any(np.any(words[bank, -1]) for bank in (1, 2, 3)):
        raise ValueError('nonzero unused VIG bank slot')

    flat = np.empty((NODES, 4), dtype=np.uint16)
    for bank in range(4):
        destination = flat[bank::4]
        destination[:] = words[bank, :len(destination)]
    rgb = flat[:, [2, 1, 0]].astype(np.float64) / 1023.0
    # File order is red fastest; reshape makes the slow axes (B, G, R) and
    # the transpose exposes the natural table[R, G, B] indexing.
    return rgb.reshape(EDGE, EDGE, EDGE, 3).transpose(2, 1, 0, 3).copy()


def sample_tetrahedral(table, rgb):
    """Sample table[R, G, B] with the same six tetrahedra as proxy restore.

    Coordinates are clamped to the cube domain.  On the neutral diagonal this
    walks only the diagonal nodes, avoiding the small colour cast that
    trilinear interpolation of the sharp HLG shoulder produces.
    """
    table = np.asarray(table, dtype=np.float64)
    coords = np.asarray(rgb, dtype=np.float64)
    if table.ndim != 4 or table.shape[:3] != (table.shape[0],) * 3 or table.shape[3] != 3:
        raise ValueError('expected an N^3 RGB table')
    if table.shape[0] < 2:
        raise ValueError('LUT needs at least two points per axis')
    if coords.ndim < 1 or coords.shape[-1] != 3 or not np.all(np.isfinite(coords)):
        raise ValueError('expected finite RGB coordinates')

    last = table.shape[0] - 1
    position = np.clip(coords, 0.0, 1.0) * last
    lower = np.minimum(position.astype(np.int64), last - 1)
    fraction = position - lower
    fr, fg, fb = (fraction[..., i] for i in range(3))

    def corner(dr, dg, db):
        return table[lower[..., 0] + dr, lower[..., 1] + dg, lower[..., 2] + db]

    c000, c100, c010, c001 = corner(0, 0, 0), corner(1, 0, 0), corner(0, 1, 0), corner(0, 0, 1)
    c110, c101, c011, c111 = corner(1, 1, 0), corner(1, 0, 1), corner(0, 1, 1), corner(1, 1, 1)
    rg, rb, gb = fr >= fg, fr >= fb, fg >= fb
    cases = [rg & gb, rg & ~gb & rb, rg & ~gb & ~rb, ~rg & rb, ~rg & ~rb & gb, ~rg & ~rb & ~gb]
    ca = np.select([m[..., None] for m in cases], [c100, c100, c001, c010, c010, c001])
    cb = np.select([m[..., None] for m in cases], [c110, c101, c101, c110, c011, c011])
    wa = np.select(cases, [fr, fr, fb, fg, fg, fb])
    wb = np.select(cases, [fg, fb, fr, fr, fb, fg])
    rest = fr + fg + fb - wa - wb
    return c000 + wa[..., None] * (ca - c000) + wb[..., None] * (cb - ca) + rest[..., None] * (c111 - cb)


def _viewfinder_input(cube, rgb):
    """Match the AC204 1600% preview range without changing capture exposure."""
    # Desired 10-bit HLG values before the stock display transform. Keep
    # CMT shadows, ease the midtones down and let bright window detail
    # use more of the upper range. The camera clips around Log code .852.
    target = np.array([0, 13, 40, 79, 137, 220, 325, 443, 551, 640, 714, 778, 851, 939])
    i = np.arange(len(cube))
    axis = np.linspace(0, 1, EDGE)
    shaped = axis.copy()
    shaped[1:len(target)] = np.interp(target[1:] / 1023, cube[i, i, i, 0], i / (len(cube) - 1))
    # A shared shift in Log RGB preserves channel differences. Do not
    # independently bend R/G/B or apply a second HLG transfer.
    y = rgb @ [.2126, .7152, .0722]
    return rgb - (y - np.interp(y, axis, shaped))[..., None]


def compose_nodes(cube, native_hlg, *, highlight_detail=False, input_transform=None):
    """Evaluate prefix matrix -> Log input shaping -> HLG cube -> stock HLG VIG.

    Both inputs are table[R, G, B] arrays.  A node of the result is the
    display value for that uniform RGB input driven through the new HDR
    metadata path.  Values outside the cube domain after the matrix are
    clipped, matching the bounded 3D-LUT domain.
    """
    cube = np.asarray(cube, dtype=np.float64)
    native_hlg = np.asarray(native_hlg, dtype=np.float64)
    if native_hlg.shape != (EDGE, EDGE, EDGE, 3):
        raise ValueError('expected the stock 17^3 HLG VIG grid')
    grid = np.indices((EDGE, EDGE, EDGE)).transpose(1, 2, 3, 0) / (EDGE - 1)
    corrected = np.clip(grid @ INPUT_CORRECTION.T, 0.0, 1.0)
    if input_transform is not None:
        if highlight_detail:
            raise ValueError("highlight detail requires the unmodified CMT input")
        corrected = input_transform(corrected)
    elif highlight_detail:
        corrected = _viewfinder_input(cube, corrected)
    hlg = sample_tetrahedral(cube, corrected)
    result = sample_tetrahedral(native_hlg, hlg)
    return np.clip(result, 0.0, 1.0)


def encode_vig(nodes):
    """Quantize [R,G,B] result nodes into the preserved stock VIG layout."""
    grid = np.asarray(nodes, dtype=np.float64)
    if grid.shape != (EDGE, EDGE, EDGE, 3) or not np.all(np.isfinite(grid)):
        raise ValueError('expected a finite 17^3 RGB result grid')
    if grid.min() < 0.0 or grid.max() > 1.0:
        raise ValueError('result node outside the VIG range')
    # pack_vig wants red-fastest flat nodes.  This transpose is the inverse
    # of grid_from_nodes and keeps the four-bank interleave in preview_lut.
    flat = grid.transpose(2, 1, 0, 3).reshape(NODES, 3)
    return pack_vig(flat)


def convert(cube_source, native_source, *, highlight_detail=False):
    """Return the composed VIG for the pinned Canon and stock HLG sources."""
    if hashlib.sha256(cube_source).hexdigest() != CMT_HLG_65_SHA256:
        raise ValueError('unexpected Canon C-Log2 to CMT HLG 65 cube')
    if hashlib.sha256(native_source).hexdigest() != NATIVE_HLG_VIG_SHA256:
        raise ValueError('unexpected stock HLG VIG')
    cube = grid_from_nodes(load_cube(cube_source.decode('utf-8-sig').splitlines()))
    if cube.shape[0] != 65:
        raise ValueError('expected the 65^3 Canon CMT HLG cube')
    native = unpack_vig(native_source)
    payload = encode_vig(compose_nodes(cube, native, highlight_detail=highlight_detail))
    if payload[:HEADER_SIZE] != native_source[:HEADER_SIZE]:
        raise ValueError('VIG header would change')
    if len(payload) != BLOB_SIZE:
        raise ValueError('invalid composed VIG size')
    return payload


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cube', type=Path, help='Canon C-Log2 to CMT HLG 65^3 v1.0 cube')
    parser.add_argument('native', type=Path, help='stock HLG SDE_VIG_3D_LUT_GAMUT_V6 payload')
    parser.add_argument('output', type=Path, help='new 17^3 display VIG to create')
    parser.add_argument('--highlight-detail', action='store_true',
                        help='shape AC204 viewfinder highlights before CMT HLG')
    args = parser.parse_args()
    source = args.cube.read_bytes()
    native = args.native.read_bytes()
    try:
        payload = convert(source, native, highlight_detail=args.highlight_detail)
    except ValueError as error:
        parser.error(str(error))
    with args.output.open('xb') as handle:
        handle.write(payload)
    print('cube', hashlib.sha256(source).hexdigest(), args.cube.name)
    print('native', hashlib.sha256(native).hexdigest(), args.native.name)
    print('VIG', hashlib.sha256(payload).hexdigest(), len(payload), args.output.name)


if __name__ == '__main__':
    main()
