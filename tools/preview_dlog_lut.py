#!/usr/bin/env python3
"""Bake the existing D-Log monitor look for the flat C-Log2 viewfinder."""
import argparse
import hashlib
from pathlib import Path

import numpy as np

if __package__:
    from .preview_hlg_lut import pack_vig, sample_tetrahedral, unpack_vig
else:
    from preview_hlg_lut import pack_vig, sample_tetrahedral, unpack_vig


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


def compose(vig):
    rgb = np.indices((17,) * 3).transpose(1, 2, 3, 0)[..., ::-1] / 16
    return pack_vig(sample_tetrahedral(unpack_vig(vig), dlog_input(rgb)).reshape(-1, 3))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dlog_vig", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = compose(args.dlog_vig.read_bytes())
    with args.output.open("xb") as f:
        f.write(data)
    print(hashlib.sha256(data).hexdigest(), args.output)
