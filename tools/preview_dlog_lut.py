#!/usr/bin/env python3
"""Bake D-Log SDR or Zenmuse X9 HLG for the shared C-Log2 viewfinder."""
import argparse
import hashlib
from pathlib import Path

import numpy as np

if __package__:
    from . import preview_hlg_lut as hlg
else:
    import preview_hlg_lut as hlg


X9_HLG_SHA256 = "c5d105941334d87e5474fbedc42dc25c2aa73559c37d7ba470a7aa279544eb4f"


def dlog_input(rgb):
    """Approximate the change of IPE0 tuning after the shared stock WB."""
    # Match the two post-gamma corrections and 257 rounded Gamma151 knots
    # in video_log_native.c, not the continuous camera transfer functions.
    canon = np.array([[.7326289542, .0699950745, .1973759712],
                      [.1028555478, .6888021868, .2083422654],
                      [.0458199768, .1349285283, .8192514950]])
    dji = np.array([[.9069783965, -.0007408585, .0937624620],
                    [.0557022316, .7767061057, .1675916626],
                    [-.0009384913, .0058087433, .9951297481]])
    x = np.arange(257) / 256
    c = .092864125 + .24136077 * np.log10(1 + 87.099375 * 16 * x)
    v = 10.2 * x
    d = np.where(v <= .0078, .0929 + 6.025 * v,
                 .584555 + .256663 * np.log10(.0108 + .9892 * v))
    p = np.clip((876 * d + 64 - 460) / 340, 0, 1)
    d -= (8 / 876) * (4 * p * (1 - p)) ** 2
    # Repeated quantized Canon knots correspond to a single input code.
    codes, groups = np.unique(np.rint(c * 1023), return_inverse=True)
    mapped = np.bincount(groups, np.rint(d * 1023)) / np.bincount(groups)
    source = rgb @ np.linalg.inv(canon).T
    converted = np.interp(source * 1023, codes, mapped) / 1023
    return np.clip(converted @ dji.T, 0, 1)


def _monitor_input(rgb, cube, levels):
    """Match the AC204 grey ramp without grading the three channels separately."""
    # Only shared-input knots 1..14 are distinct after the ISP black/white
    # clamps. Find the corresponding D-Log inputs on the DJI neutral axis.
    weights = np.array([.2126, .7152, .0722])
    i = np.arange(len(cube))
    target = np.interp(np.array(levels) / 1023, cube[i, i, i] @ weights, i / (len(cube) - 1))
    neutral = np.repeat(np.arange(1, 15)[:, None] / 16, 3, axis=1)
    axis = dlog_input(neutral) @ weights
    log = dlog_input(rgb)
    y = log @ weights
    return log + (np.interp(y, axis, target) - y)[..., None]


def compose(vig):
    # SDR scene match to the stock normal preview, with a soft shoulder.
    levels = [0, 12, 26, 51, 92, 162, 263, 386, 520, 644, 752, 852, 938, 980]
    cube = hlg.unpack_vig(vig)
    rgb = np.indices((17,) * 3).transpose(1, 2, 3, 0) / 16
    return hlg.encode_vig(hlg.sample_tetrahedral(cube, _monitor_input(rgb, cube, levels)))


def compose_hdr(cube_source, native_source):
    if hashlib.sha256(cube_source).hexdigest() != X9_HLG_SHA256:
        raise ValueError("expected the DJI Zenmuse X9 D-Log to Rec.2020 HLG v1.0 cube")
    if hashlib.sha256(native_source).hexdigest() != hlg.NATIVE_HLG_VIG_SHA256:
        raise ValueError("unexpected stock HLG VIG")
    cube = hlg.grid_from_nodes(hlg.load_cube(cube_source.decode("utf-8-sig").splitlines()))
    # Undo the HLG display YCbCr matrix before reconstructing D-Log RGB.
    # X9 already encodes HLG. Only the stock display transform follows it.
    # 10-bit HLG before the native VIG. Follow stock Gamma151 with a small
    # shadow/midtone lift and leave headroom above the last visible knot.
    levels = [25, 34, 47, 84, 126, 182, 260, 368, 498, 658, 776, 872, 962, 993]
    nodes = hlg.compose_nodes(cube, hlg.unpack_vig(native_source),
                              input_transform=lambda rgb: _monitor_input(rgb, cube, levels))
    return hlg.encode_vig(nodes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="D-Log SDR VIG or X9 HLG cube")
    parser.add_argument("--native-hlg", type=Path, help="stock HLG VIG for HDR output")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source = args.source.read_bytes()
    data = compose_hdr(source, args.native_hlg.read_bytes()) if args.native_hlg else compose(source)
    with args.output.open("xb") as f:
        f.write(data)
    print(hashlib.sha256(data).hexdigest(), args.output)
