"""Build a DNG header around the camera's already staged Bayer strip."""
from fractions import Fraction
import ctypes
import json
import math
import os
import stat
import struct

from ..raw.preview_compactor import entries, tiff

HEADER_BYTES = 8192
GAIN_POINTS = (13, 17, 3)
TIFF_BYTES = {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 7: 1, 9: 4, 10: 8}
# The stock DNG has body calibration in IFD0 and CFA declarations in its
# first SubIFD. Do not inherit previews, offsets, or per-frame values.
ROOT_TAGS = {271, 272, 50706, 50707, 50708, 50721, 50722, 50778, 50779}
CFA_TAGS = {33421, 33422, 50710, 50713, 50714, 50717, 50718}


def integers(kind, *values):
    code = {3: "H", 4: "I"}[kind]
    return kind, len(values), struct.pack("<" + code * len(values), *values)


def fractions(kind, *values):
    code = {5: "<II", 10: "<ii"}[kind]
    values = [Fraction(value).limit_denominator(10**8) for value in values]
    return kind, len(values), b"".join(struct.pack(code, f.numerator, f.denominator) for f in values)


def stock_calibration(path):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as source:
        info = os.fstat(source.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise ValueError("DNG 校准样本无效")
        data = source.read(128 * 1024)
    order, root_at = tiff(data, 0, len(data))
    if order != "<":
        raise ValueError("DNG 校准样本字节序无效")

    def value(tag):
        kind, n, offset = tag
        size = TIFF_BYTES.get(kind, 0) * n
        if not 0 < size <= 4096:
            raise ValueError("DNG 校准标签无效")
        if size > 4:
            offset, = struct.unpack_from("<I", data, offset)
        if not 8 <= offset <= len(data) - size:
            raise ValueError("DNG 校准标签超出文件范围")
        return kind, n, data[offset:offset+size]

    root = entries(data, order, root_at, len(data))
    if 330 not in root or root[330][:2] != (4, 2) or not ROOT_TAGS <= root.keys():
        raise ValueError("DNG 校准需要原厂 DNG 样本")
    raw_at, _ = struct.unpack("<II", value(root[330])[2])
    raw = entries(data, order, raw_at, len(data))
    if not CFA_TAGS <= raw.keys():
        raise ValueError("DNG 校准缺少 Bayer 标签")
    return validate_calibration({k: value(root[k]) for k in ROOT_TAGS} |
                                {k: value(raw[k]) for k in CFA_TAGS})


def validate_calibration(tags):
    if (tags.keys() != ROOT_TAGS | CFA_TAGS or tags[271] != (2, 4, b"DJI\0") or
            tags[272] != (2, 6, b"AC004\0") or tags[33422] != (1, 4, bytes((2, 1, 1, 0))) or
            tags[50717] != integers(3, 16383) or tags[50721][:2] != (10, 9) or tags[50722][:2] != (10, 9)):
        raise ValueError("DNG 校准样本与 Action 5 不匹配")
    return tags


def calibration_json(tags):
    return json.dumps({k: [kind, n, payload.hex()] for k, (kind, n, payload) in tags.items()},
                      separators=(",", ":")) + "\n"


def parse_calibration(data):
    try:
        tags = {int(k): (kind, n, bytes.fromhex(payload))
                for k, (kind, n, payload) in json.loads(data).items()}
    except (TypeError, AttributeError, ValueError) as exc:
        raise ValueError("DNG 校准记录无效") from exc
    return validate_calibration(tags)


def encode_tiff(root, exif, *sub_ifds):
    root = dict(root)
    exif_at = 8 + 6 + 12 * (len(root) + 1 + bool(sub_ifds))
    root[0x8769] = integers(4, exif_at)
    data_at = exif_at + 6 + 12 * len(exif)
    if sub_ifds:
        offsets = []
        for tags in sub_ifds:
            offsets.append(data_at)
            data_at += 6 + 12 * len(tags)
        root[330] = integers(4, *offsets)
    values = bytearray()

    def encode_ifd(tags):
        result = bytearray(struct.pack("<H", len(tags)))
        for tag, (kind, count, payload) in sorted(tags.items()):
            if TIFF_BYTES.get(kind, 0) * count != len(payload):
                raise ValueError("无效的 TIFF 标签尺寸")
            if len(payload) <= 4:
                inline = payload.ljust(4, b"\0")
            else:
                inline = struct.pack("<I", data_at + len(values))
                values.extend(payload)
                if len(values) % 2:
                    values.append(0)
            result.extend(struct.pack("<HHI", tag, kind, count) + inline)
        return result + bytes(4)

    directories = b"".join(encode_ifd(tags) for tags in (root, exif, *sub_ifds))
    return b"II*\0" + struct.pack("<I", 8) + directories + values


def lens_gain_samples(gain):
    """Convert the ISP's separate R, G and B planes to RGB at each grid point."""
    rows, columns, channels = GAIN_POINTS
    points = rows * columns
    if len(gain) != points * channels or not all(.1 <= value <= 16 for value in gain):
        raise ValueError("RAW 缺少同帧镜头增益")
    return tuple(gain[channel * points + point]
                 for point in range(points) for channel in range(channels))


def lens_opcodes(dimensions, gain):
    width, height = dimensions
    rows, columns, channels = GAIN_POINTS
    # The ISP's unequal channel gains add a green cast at the RAW corners.
    # Apply the green plane equally to RGB to retain the measured falloff
    # correction without changing the local colour balance.
    green = lens_gain_samples(gain)[1::channels]
    samples = struct.pack(f">{rows*columns*channels}f",
                          *(value for value in green for _ in range(channels)))
    geometry = struct.pack(">10I4dI", 0, 0, height, width, 0, channels, 1, 1, rows, columns,
                           1/(rows-1), 1/(columns-1), 0, 0, channels)
    # The original files declare identity rectilinear warp for all three
    # channels. The measured gain map varies per exposure and comes from ISP.
    identity = struct.pack(">I20d", channels, *((1.0, 0, 0, 0, 0, 0) * channels), 0.5, 0.5)
    return (struct.pack(">I4I", 2, 9, 0x01030000, 0, len(geometry)+len(samples)) +
            geometry + samples + struct.pack(">4I", 1, 0x01030000, 0, len(identity)) + identity)


def jpeg_directory(jpeg, width, height, offset):
    return {
        254: integers(4, 1), 256: integers(4, width), 257: integers(4, height),
        258: integers(3, 8, 8, 8), 259: integers(3, 7), 262: integers(3, 6),
        273: integers(4, offset), 277: integers(3, 3), 278: integers(4, height),
        279: integers(4, len(jpeg)), 284: integers(3, 1), 530: integers(3, 2, 2),
        531: integers(3, 1), 50970: integers(4, 2),
        532: fractions(5, 0, 255, 128, 255, 128, 255),
    }


TILE_ROWS = 48


def compress_tiles(packer, source, destination, dimensions):
    width, height = dimensions
    if not (0 < width <= 8000 and width % 16 == 0 and 0 < height <= 5472 and height % TILE_ROWS == 0):
        raise ValueError("不支持的无损 RAW 分块尺寸")
    encode = ctypes.CDLL(str(packer)).ml_dng_lossless_tiles
    encode.argtypes = ([ctypes.c_int] * 2 + [ctypes.c_uint] * 4 +
                       [ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint])
    encode.restype = ctypes.c_int
    sizes = (ctypes.c_uint32 * (height // TILE_ROWS))()
    rc = encode(source, destination, width, height, TILE_ROWS, HEADER_BYTES, sizes, len(sizes))
    if rc:
        raise OSError(-rc, os.strerror(-rc))
    return tuple(sizes)


def write_header(fd, dimensions, record, exif, calibration, gain, *, preview=None, thumbnail=None,
                 tiles=None):
    width, height = dimensions
    r, g, b = record.get("awb", (0, 0, 0))
    predictive, adrc = record.get("predictive", 0), record.get("adrc", 0)
    if not all(type(v) in (int, float) and 0 < v <= 64 for v in (r, g, b, predictive, adrc)):
        raise ValueError("DNG 缺少本帧白平衡或基准曝光")
    payload = width * height * 2
    opcodes = lens_opcodes(dimensions, gain)
    tags = dict(calibration)
    tags.update({
        0xfe: integers(4, 0), 0x100: integers(4, width), 0x101: integers(4, height),
        0x102: integers(3, 16), 0x103: integers(3, 1), 0x106: integers(3, 32803),
        0x111: integers(4, HEADER_BYTES), 0x115: integers(3, 1),
        0x116: integers(4, height), 0x117: integers(4, payload), 0x11c: integers(3, 1),
        0xc61f: fractions(5, 0, 0), 0xc620: fractions(5, width, height),
        0xc628: fractions(5, g/r, 1, g/b),
        0xc62a: fractions(10, math.log2(predictive * adrc)),
        0xc62b: fractions(5, 1), 0xc62c: fractions(5, 1),
        0xc68d: integers(4, 0, 0, height, width), 0xc74e: (7, len(opcodes), opcodes),
    })
    if tiles is not None:
        # Keep JPEG thumbnail/preview strips separate from the tiled CFA SubIFD.
        # Multiple JPEG strips in the CFA IFD only decode the first strip in LibRaw.
        if (not tiles or len(tiles) * TILE_ROWS != height or min(tiles) <= 0 or
                sum(tiles) >= payload or os.fstat(fd).st_size != HEADER_BYTES + sum(tiles)):
            raise ValueError("无效的无损 RAW 数据范围")
        offsets = []
        payload = 0
        for count in tiles:
            offsets.append(HEADER_BYTES + payload)
            payload += count
        for tag in (273, 278, 279):
            del tags[tag]
        tags.update({258: integers(3, 14), 259: integers(3, 7),
                     322: integers(4, width), 323: integers(4, TILE_ROWS),
                     324: integers(4, *offsets), 325: integers(4, *tiles)})
    end = HEADER_BYTES + payload
    if preview is not None:
        # Never invalidate the completed Bayer strip for a failed preview.
        try:
            if thumbnail is not None and os.pwrite(fd, thumbnail[0], end) != len(thumbnail[0]):
                thumbnail = None
        except OSError:
            thumbnail = None
        preview_at = end + (len(thumbnail[0]) if thumbnail is not None else 0)
        try:
            if os.pwrite(fd, preview[0], preview_at) != len(preview[0]):
                preview = None
        except OSError:
            preview = None
    if preview is None:
        head = encode_tiff(tags, exif)
    else:
        root_tags = ROOT_TAGS | {0xc628, 0xc62a, 0xc62b, 0xc62c}
        root = {tag: tags.pop(tag) for tag in root_tags if tag in tags}
        # The bytes are already in their stored top-left orientation. The
        # stock catalog requires this tag even when no rotation is needed.
        root[274] = integers(3, 1)
        if thumbnail is None:
            root.update(jpeg_directory(*preview, end))
            head = encode_tiff(root, exif, tags)
        else:
            root.update(jpeg_directory(*thumbnail, end))
            root.pop(278)  # The stock thumbnail is a single complete strip.
            head = encode_tiff(root, exif, tags, jpeg_directory(*preview, preview_at))
        end = preview_at + len(preview[0])
    if len(head) > HEADER_BYTES or os.pwrite(fd, head, 0) != len(head):
        raise OSError("DNG 文件头写入不完整")
    os.ftruncate(fd, end)
    os.fsync(fd)
    return preview is not None


def hdr_render_settings(calibration, record, gain):
    """Pack the RAW colour transform and measured lens shading for the HDR worker."""
    def matrix(tag):
        return tuple(n / d for n, d in struct.iter_unpack("<ii", calibration[tag][2]))

    def multiply(left, right):
        columns = len(right) // 3
        return tuple(sum(left[3*y+k] * right[columns*k+x] for k in range(3))
                     for y in range(3) for x in range(columns))

    def inverse(m):
        a, b, c, d, e, f, g, h, i = m
        adjugate = (e*i-f*h, c*h-b*i, b*f-c*e, f*g-d*i, a*i-c*g, c*d-a*f,
                    d*h-e*g, b*g-a*h, a*e-b*d)
        determinant = sum(m[k] * adjugate[k*3] for k in range(3))
        if abs(determinant) < 1e-6:
            raise ValueError("HDR RAW 色彩矩阵不可逆")
        return tuple(value / determinant for value in adjugate)

    awb = record["awb"]
    if len(awb) != 3 or not all(math.isfinite(v) and 0 < v <= 64 for v in awb):
        raise ValueError("HDR RAW 白平衡无效")
    gain = lens_gain_samples(gain)
    neutral = tuple(awb[1] / v for v in awb)
    a, d65 = matrix(50721), matrix(50722)
    xyz_from_camera = inverse(d65)
    for _ in range(3):
        xyz = multiply(xyz_from_camera, neutral)
        total = sum(xyz)
        if total <= 0 or xyz[1] <= 0:
            raise ValueError("HDR RAW 白点无效")
        x, y = xyz[0]/total, xyz[1]/total
        n = (x-.3320) / max(y-.1858, .001)
        kelvin = min(6504, max(2856, 449*n**3 + 3525*n*n + 6823.3*n + 5520.33))
        weight = (1/kelvin - 1/6504) / (1/2856 - 1/6504)
        xyz_from_camera = inverse(tuple(cold + (warm-cold)*weight for warm, cold in zip(a, d65)))
    source_white = multiply(xyz_from_camera, neutral)
    if source_white[1] <= 0:
        raise ValueError("HDR RAW 白点亮度无效")
    white = tuple(v/source_white[1] for v in source_white)
    bradford = (.8951,.2664,-.1614, -.7502,1.7135,.0367, .0389,-.0685,1.0296)
    src = multiply(bradford, white)
    dst = multiply(bradford, (.95047,1,1.08883))
    if min(src) <= 0:
        raise ValueError("HDR RAW 无法转换白点")
    adaptation = multiply(inverse(bradford), tuple(bradford[3*y+x]*dst[y]/src[y]
                                                  for y in range(3) for x in range(3)))
    srgb = (3.2404542,-1.5371385,-.4985314, -.969266,1.8760108,.041556,
            .0556434,-.2040259,1.0572252)
    exposure = record["predictive"] * record["adrc"]
    if not math.isfinite(exposure) or exposure <= 0:
        raise ValueError("HDR RAW 基准曝光无效")
    scale = min(12, max(1.5, 2.5*math.sqrt(exposure))) / source_white[1]
    transform = multiply(srgb, multiply(adaptation, xyz_from_camera))
    black_kind, count, black_data = calibration[50714]
    if black_kind == 5:
        black = tuple(n/d for n,d in struct.iter_unpack("<II", black_data))
    elif black_kind in (3, 4):
        black = struct.unpack("<" + ("H" if black_kind == 3 else "I")*count, black_data)
    else:
        raise ValueError("HDR RAW 黑电平格式无效")
    if len(black) != 4 or any(value < 0 or value >= 16383 for value in black):
        raise ValueError("HDR RAW 黑电平无效")
    rgb_black = (black[3], (black[1]+black[2])*.5, black[0])
    return struct.pack(f"<{13+len(gain)}f", *(v*scale for v in transform), *rgb_black, 16383., *gain)
