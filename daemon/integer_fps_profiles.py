"""Prepare the AC204's normal 4K30 and 4K60 video profiles in RAM."""

import copy
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import sys
import tempfile


RUNTIME = Path("/run/magiclapse-fps")
GST_PROFILE = Path("/system/etc/gst_frwk_sp.json")
DEFAULT_SETTINGS = Path("/system/etc/dji_default_camera_ov50h40_us.json")
CURRENT_SETTINGS = Path("/data/camera/dji_current_camera_ov50h40_us.json")
TIMECODE_SETTINGS = Path("/data/camera/dji_tc_recovery.bin")
GST_DIGEST = "d449fe3993368b9d533681bc3ed42f0beba492dbb4e86fc040e804a4c8fc7769"
SETTINGS_DIGEST = "6e460f80e71bc64b1406a76b8350e8efa8b21bc5ad131921e68980b7b07b4c53"
RATES = ((30, 2997, 3, 14, 15), (60, 5994, 6, 16, 12))
UHD_16_9 = 0x10


def read_factory(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"unexpected factory file {path.name}")
    return json.loads(data)


def stream_profiles(settings):
    profiles = settings["stream_profile"]
    groups = profiles["video_stream_groups"]
    switches = profiles["stream_group_switch_map"]
    if len(groups) != 149 or len(switches) + len(RATES) > 150:
        raise ValueError("unexpected factory stream group limits")
    for hz, fractional, _, _, sensor_mode in RATES:
        source = f"video_3840x2160_{fractional}"
        name = f"video_3840x2160_{100 * hz}"
        group, = (item for item in groups if item["group_id"] == source)
        switch, = (row for row in switches if row[0] == source)
        if group["group_param"]["formal_sensormode"] != sensor_mode:
            raise ValueError(f"unexpected sensor mode for {source}")
        switches.append([name, *switch[1:]])
    return settings


def normal_video_camera(settings):
    video, = (node for node in settings["topmode"]["nodes"]
              if node["node_key"].split(";", 1)[0] == "01")
    default, = (node for node in video["custom_id"]["nodes"]
                if node["node_key"].split(";", 1)[0] == "00")
    camera, = (node for node in default["camdev"]["nodes"]
               if node["node_key"].split(";", 1)[0] == "00")
    return camera


def format_rational(encoded):
    fmt = bytes.fromhex(encoded)
    if len(fmt) != 26:
        return None
    return struct.unpack_from("<BII", fmt)


def add_video_formats(settings):
    camera = normal_video_camera(settings)
    for hz, _, _, _, _ in RATES:
        fractional = (UHD_16_9, hz * 1000, 1001)
        exact = (UHD_16_9, hz * 1000, 1000)
        matches = 0
        for node in camera["v_format"]["nodes"]:
            encoded, attributes = node["node_key"].split(";", 1)
            keys = encoded.split(",")
            formats = [format_rational(key) for key in keys]
            if fractional not in formats:
                continue
            matches += 1
            if exact not in formats:
                template = bytearray.fromhex(keys[formats.index(fractional)])
                struct.pack_into("<I", template, 5, 1000)
                keys.append(template.hex())
                node["node_key"] = ",".join(keys) + ";" + attributes
        if matches != 1:
            raise ValueError(f"missing unique 4K{hz} setting")

    cap = bytes.fromhex(camera["camcap_video_format"])
    if len(cap) < 7 or cap[:4] != b"\x02\x00\x00\x01":
        raise ValueError("unexpected video format capability header")
    length, count = struct.unpack_from("<HB", cap, 4)
    if length != 1 + 3 * count or len(cap) != 7 + 3 * count:
        raise ValueError("unexpected video format capability length")
    rows = list(struct.iter_unpack("<3B", cap[7:]))
    for _, _, fraction_enum, exact_enum, _ in RATES:
        _, _, flags = next(row for row in rows if row[:2] == (UHD_16_9, fraction_enum))
        if not any(row[:2] == (UHD_16_9, exact_enum) for row in rows):
            rows.append((UHD_16_9, exact_enum, flags))
    data = b"".join(struct.pack("<3B", *row) for row in rows)
    camera["camcap_video_format"] = (cap[:4] + struct.pack("<HB", 1 + len(data), len(rows)) + data).hex()
    return settings


def remove_video_formats(settings):
    camera = normal_video_camera(settings)
    video = camera["v_format"]
    exact = {(UHD_16_9, rate * 1000, 1000) for rate, *_ in RATES}
    current, remainder = video["cur_node"].split(";", 1)
    if format_rational(current) in exact:
        fmt = bytearray.fromhex(current)
        struct.pack_into("<I", fmt, 5, 1001)
        if struct.unpack_from("<II", fmt, 18) == (struct.unpack_from("<I", fmt, 1)[0], 1000):
            struct.pack_into("<I", fmt, 22, 1001)
        video["cur_node"] = fmt.hex() + ";" + remainder

    for node in video["nodes"]:
        encoded, attributes = node["node_key"].split(";", 1)
        before = encoded.split(",")
        after = [key for key in before if format_rational(key) not in exact]
        if not after:
            raise ValueError("integer video settings have no factory alternatives")
        if after != before:
            node["node_key"] = ",".join(after) + ";" + attributes

    raw = bytes.fromhex(camera["camcap_video_format"])
    if len(raw) < 7 or raw[:4] != b"\x02\x00\x00\x01":
        raise ValueError("unexpected video format capability header")
    length, count = struct.unpack_from("<HB", raw, 4)
    if length != 1 + 3 * count or len(raw) != 7 + 3 * count:
        raise ValueError("unexpected video format capability length")
    exact_rows = {(UHD_16_9, enum) for _, _, _, enum, _ in RATES}
    kept = [row for row in struct.iter_unpack("<3B", raw[7:]) if row[:2] not in exact_rows]
    if len(kept) != count:
        data = b"".join(struct.pack("<3B", *row) for row in kept)
        camera["camcap_video_format"] = (raw[:4] + struct.pack("<HB", 1 + len(data), len(kept)) + data).hex()
    return settings


def publish(path, settings, preserve_existing=False):
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as file:
        staging = Path(file.name)
        try:
            if preserve_existing:
                info = path.stat(follow_symlinks=False)
                if not path.is_file() or path.is_symlink() or info.st_uid != 0 or info.st_gid != 0:
                    raise ValueError("unexpected physical camera settings file")
                os.fchmod(file.fileno(), info.st_mode & 0o777)
                for attr in os.listxattr(path, follow_symlinks=False):
                    original = os.getxattr(path, attr, follow_symlinks=False)
                    if attr not in os.listxattr(staging, follow_symlinks=False) or original != os.getxattr(staging, attr, follow_symlinks=False):
                        os.setxattr(staging, attr, original, follow_symlinks=False)
            json.dump(settings, file, ensure_ascii=False, separators=(",", ":"))
            file.flush()
            os.fsync(file.fileno())
            os.replace(staging, path)
        finally:
            staging.unlink(missing_ok=True)


def prepare():
    gst = stream_profiles(read_factory(GST_PROFILE, GST_DIGEST))
    default = add_video_formats(read_factory(DEFAULT_SETTINGS, SETTINGS_DIGEST))
    if CURRENT_SETTINGS.is_file() and CURRENT_SETTINGS.stat().st_size:
        current = json.loads(CURRENT_SETTINGS.read_bytes())
        if any(current[key] != default[key] for key in ("md5sum", "version", "usu_enable_version")):
            raise ValueError("unexpected current camera setting version")
        current = add_video_formats(current)
    else:
        current = default
    RUNTIME.mkdir(mode=0o700, exist_ok=True)
    if RUNTIME.is_symlink() or RUNTIME.stat().st_uid != 0 or RUNTIME.stat().st_mode & 0o077:
        raise ValueError("unexpected integer rate runtime directory")
    (RUNTIME / "timing-intent").unlink(missing_ok=True)
    (RUNTIME / "project-integer-rate").unlink(missing_ok=True)
    publish(RUNTIME / "gst-frwk-candidate.json", gst)
    publish(RUNTIME / "default-usf-candidate.json", default)
    publish(RUNTIME / "current-usf-candidate.json", current)


def restore_factory_formats():
    try:
        descriptor = os.open(TIMECODE_SETTINGS, os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW)
    except FileNotFoundError:
        descriptor = None
    if descriptor is not None:
        try:
            owner = os.fstat(descriptor)
            if not stat.S_ISREG(owner.st_mode) or owner.st_uid != 0 or owner.st_gid != 0:
                raise ValueError("unexpected timecode recovery file")
            data = os.pread(descriptor, 179, 0)
            if owner.st_size == len(data) == 179:
                numerator, denominator = struct.unpack_from("<II", data, 3)
                if numerator in (30000, 60000) and denominator == 1000:
                    if os.pwrite(descriptor, struct.pack("<I", 1001), 7) != 4:
                        raise OSError("could not restore the factory timecode rate")
                    os.fsync(descriptor)
        finally:
            os.close(descriptor)
    if not CURRENT_SETTINGS.exists():
        return
    current = json.loads(CURRENT_SETTINGS.read_bytes())
    if current.get("version") != "0051":
        raise ValueError("unexpected camera settings version")
    factory = remove_video_formats(copy.deepcopy(current))
    if factory != current:
        publish(CURRENT_SETTINGS, factory, preserve_existing=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--restore-factory-formats"]:
        restore_factory_formats()
    elif not sys.argv[1:]:
        prepare()
    else:
        sys.exit("expected --restore-factory-formats or no arguments")
