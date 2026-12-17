#!/usr/bin/env python3
"""Convert a full-range, red-fastest .cube to AC204's 17³ video-plane LUT.

The optional proxy table keeps every node of the source for the low-rate
video, which is restored in software. This only writes local payloads; no
display properties are changed. Neither table is the panel's 12-bit DSPP
table. Keep vendor input and output outside Git.
"""
import argparse
import hashlib
import math
from pathlib import Path
import struct


EDGE = 17
NODES = EDGE ** 3
BANK_SIZE = (NODES + 3) // 4
HEADER_SIZE = 204
BLOB_SIZE = 39536


def load_cube(lines):
    """Every node of a 17³, 33³ or 65³ grid, red changing fastest."""
    size = count = 0
    nodes = []
    for number, line in enumerate(lines, 1):
        fields = line.partition('#')[0].split()
        if not fields:
            continue
        key = fields[0]
        if key == 'TITLE' and not count:
            continue
        if key == 'LUT_3D_SIZE' and not size and len(fields) == 2:
            size = int(fields[1])
            if size not in (17, 33, 65):
                raise ValueError('expected a 17, 33 or 65 point 3D LUT')
            step = (size - 1) // (EDGE - 1)
            continue
        if key in ('DOMAIN_MIN', 'DOMAIN_MAX') and not count:
            if tuple(map(float, fields[1:])) != (float(key == 'DOMAIN_MAX'),) * 3:
                raise ValueError('only full-range RGB LUTs are supported')
            continue
        if not size or len(fields) != 3 or count >= size ** 3:
            raise ValueError(f'invalid 3D LUT at line {number}')
        rgb = tuple(map(float, fields))
        if not all(math.isfinite(v) and 0 <= v <= 1 for v in rgb):
            raise ValueError(f'out-of-range output at line {number}')
        nodes.append(rgb)
        count += 1
    if not size or count != size ** 3 or len(nodes) != size ** 3:
        raise ValueError('incomplete 3D LUT')
    return nodes


def sample_cube(lines):
    """The 17³ nodes are an exact subset of both 33³ and 65³ source grids."""
    size = len(nodes := load_cube(lines))
    if size == NODES:
        return nodes
    step = round((round(size ** (1 / 3)) - 1) / (EDGE - 1))
    edge = round(size ** (1 / 3))
    return [nodes[r + edge * (g + edge * b)]
            for b in range(0, edge, step) for g in range(0, edge, step) for r in range(0, edge, step)]


PROXY_MAGIC = b'MA5P'


def pack_proxy(lines, source):
    """Header: magic, version, edge, source SHA-256; then edge³ RGB bytes."""
    nodes = load_cube(lines)
    edge = round(len(nodes) ** (1 / 3))
    if edge ** 3 != len(nodes) or len(nodes) == NODES:
        raise ValueError('expected a full 33³ or 65³ grid')
    data = bytearray(PROXY_MAGIC + bytes([1, edge]) + bytes(2) + hashlib.sha256(source).digest())
    for rgb in nodes:
        data += bytes(int(v * 255 + 0.5) for v in rgb)
    return bytes(data)


def pack_vig(nodes):
    if len(nodes) != NODES:
        raise ValueError('invalid video-plane grid size')
    # SDE_VIG_3D_LUT_GAMUT_V6 mode 1, four interleaved banks. The last
    # three banks each have one unused entry. Scale/offset are disabled.
    data = bytearray(BLOB_SIZE)
    struct.pack_into('<QI', data, 0, 0, 1)
    for i, rgb in enumerate(nodes):
        r, g, b = (int(v * 1023 + 0.5) for v in rgb)
        offset = HEADER_SIZE + 8 * ((i % 4) * BANK_SIZE + i // 4)
        struct.pack_into('<II', data, offset, (g << 16) | b, r)
    return bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cube', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('proxy', type=Path, nargs='?', help='optional full-resolution table for the low-rate video')
    args = parser.parse_args()
    source = args.cube.read_bytes()
    lines = source.decode('utf-8-sig').splitlines()
    payload = pack_vig(sample_cube(lines))
    with args.output.open('xb') as f:
        f.write(payload)
    print('source', hashlib.sha256(source).hexdigest(), args.cube.name)
    print('VIG', hashlib.sha256(payload).hexdigest(), len(payload), args.output.name)
    if args.proxy:
        table = pack_proxy(lines, source)
        with args.proxy.open('xb') as f:
            f.write(table)
        print('proxy', hashlib.sha256(table).hexdigest(), len(table), args.proxy.name)


if __name__ == '__main__':
    main()