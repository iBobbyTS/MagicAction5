"""Prepare the AC204's integer video profiles in RAM."""

import copy
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import tempfile
import time


RUNTIME = Path("/run/magiclapse-fps")
RATE_PREFERENCE = Path("/data/magiclapse/integer-fps.selected")
GST_PROFILE = Path("/system/etc/gst_frwk_sp.json")
PLUGIN_PROFILE = Path("/system/etc/plugins.conf")
DEFAULT_SETTINGS = Path("/system/etc/dji_default_camera_ov50h40_us.json")
CURRENT_SETTINGS = Path("/data/camera/dji_current_camera_ov50h40_us.json")
TIMECODE_SETTINGS = Path("/data/camera/dji_tc_recovery.bin")
BURST_TRIAL = RUNTIME / "computational-burst-trial"
BURST_PREFERENCE = Path("/data/magiclapse/native-burst.enabled")
BURST_PROFILE = RUNTIME / "computational-burst-profile"
MIDDLE_BURST = (200, 3)
BURST_THREE = struct.pack("<IB", *MIDDLE_BURST).hex()
PREVIOUS_BURST_THREE = "e803000003"
BURST_FIVE = "e803000005"
GST_DIGEST = "d449fe3993368b9d533681bc3ed42f0beba492dbb4e86fc040e804a4c8fc7769"
PLUGIN_DIGEST = "0758506b2b3102cf9f086d39dd7b5db01469446be2218a0d053a2a22f8a6cc20"
SETTINGS_DIGEST = "6e460f80e71bc64b1406a76b8350e8efa8b21bc5ad131921e68980b7b07b4c53"
# fps, stock group suffix, stock enum, exact enum, formal sensor mode.
RATES = ((24, 2397, 1, 13, 17), (30, 2997, 3, 14, 15), (48, 4795, 4, 15, 14),
         (60, 5994, 6, 16, 12), (120, 11988, 7, 24, 27), (240, 23976, 8, 12, 2))
VIDEO_GEOMETRIES = {
    0x0A: ("1920x1080", False),
    0x10: ("3840x2160", False),
    0x2D: ("2688x1512", False),
    0x5F: ("2688x2016", True),
    0x67: ("3840x2880", True),
}
TRACK_GEOMETRIES = {0x42: "1080x1920", 0x43: "1512x2688"}
LAPSE_SIZES = (0x0A, 0x10, 0x2D)
TRACK_SIZES = (0x0A, 0x2D, *TRACK_GEOMETRIES)
NIGHT, TRACK, SLOW, STILL_LAPSE, MOTION_LAPSE = 0x28, 0x34, 0, 2, 0x0A
EXTRA_VIDEO_MODES = (NIGHT, TRACK, SLOW, STILL_LAPSE, MOTION_LAPSE)


def video_rates(resolution):
    return tuple(row for row in RATES if row[0] != 240 or resolution == 0x0A)


def mode_rates(mode, size):
    if mode == 1 and size in VIDEO_GEOMETRIES:
        return video_rates(size)
    if (mode == NIGHT and size in LAPSE_SIZES) or (mode == TRACK and size in TRACK_SIZES):
        return RATES[:4]
    if mode == SLOW and size in LAPSE_SIZES:
        return tuple(row for row in RATES[4:] if row[0] != 240 or size == 0x0A)
    if mode in (STILL_LAPSE, MOTION_LAPSE) and (size in LAPSE_SIZES or mode == STILL_LAPSE and size == 0x67):
        return RATES[1:2]
    return ()


def video_rate_variant(value, integer, mode=1):
    if len(value) != 5:
        return value
    for _, _, fraction, exact, _ in mode_rates(mode, value[0]):
        if value[1] in (fraction, exact):
            return value[:1] + bytes([exact if integer else fraction]) + value[2:]
    return value


def integer_mode_selected():
    try:
        info = RATE_PREFERENCE.lstat()
    except FileNotFoundError:
        return False
    return (stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid()
            and stat.S_IMODE(info.st_mode) == 0o600 and not info.st_size)


def save_integer_mode(integer):
    if integer:
        if integer_mode_selected():
            return
        fd = os.open(RATE_PREFERENCE, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    elif integer_mode_selected():
        RATE_PREFERENCE.unlink()


def select_video_rate_mode(camera, integer):
    mode = camera.profile()
    if mode != 1 and mode not in EXTRA_VIDEO_MODES:
        raise RuntimeError("当前拍摄模式不支持帧率切换")
    current = camera.video_format(mode)
    selected = video_rate_variant(current, integer, mode)
    previous = integer_mode_selected()
    # The native format and sensor handlers use the policy during the transition.
    try:
        save_integer_mode(integer)
        if selected != current:
            if camera.set_video_format(selected):
                raise RuntimeError("相机拒绝切换帧率模式")
            deadline = time.monotonic() + 3
            while camera.video_format(mode) != selected:
                if time.monotonic() >= deadline:
                    raise RuntimeError("相机未确认帧率切换")
                time.sleep(0.05)
    except (OSError, RuntimeError):
        save_integer_mode(previous)
        raise


def read_factory(path, digest):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"unexpected factory file {path.name}")
    return json.loads(data)


def night_plugin_profile():
    raw = PLUGIN_PROFILE.read_bytes()
    if hashlib.sha256(raw).hexdigest() != PLUGIN_DIGEST:
        raise ValueError("unexpected factory plugin settings")
    profile = raw.decode("utf-8")
    fractions = "5994,5000,4795,2997,2500,2397"
    pattern = rf'("fps"\s*:\s*"){fractions}"'
    profile, rules = re.subn(pattern, rf'\g<1>{fractions},6000,4800,3000,2400"', profile)
    # Preserve the original ISO ceiling for the equivalent 48 and 60 fps modes.
    def add_iso_aliases(match):
        formats = match[2].split(",")
        exact_aliases = [key[:-4] + {"4795": "4800", "5994": "6000"}[key[-4:]]
                         for key in formats if key.endswith(("_4795", "_5994"))]
        return match[1] + ",".join(formats + exact_aliases) + '"'

    profile, limits = re.subn(r'("v_format_only_support_iso_40000"\s*:\s*")([^"]*)"',
                              add_iso_aliases, profile)
    if rules != 3 or limits != 1:
        raise ValueError("unexpected factory night rate rules")
    return profile


def stream_profiles(settings):
    profiles = settings["stream_profile"]
    groups = profiles["video_stream_groups"]
    switches = profiles["stream_group_switch_map"]
    if len(groups) != 149 or len(switches) != 70:
        raise ValueError("unexpected factory stream group limits")
    for resolution, (size, full_height) in VIDEO_GEOMETRIES.items():
        for hz, fractional, _, _, sensor_mode in video_rates(resolution):
            source = f"video_{size}_{fractional}"
            name = f"video_{size}_{100 * hz}"
            group, = (item for item in groups if item["group_id"] == source)
            switch, = (row for row in switches if row[0] == source)
            expected_mode = 0 if full_height and hz == 120 else sensor_mode
            if group["group_param"]["formal_sensormode"] != expected_mode:
                raise ValueError(f"unexpected sensor mode for {source}")
            switches.append([name, *switch[1:]])
    for switch in list(switches):
        name = switch[0]
        if not name.endswith(("_lowlight", "_slowmotion")):
            continue
        _, size, fraction, suffix = name.split("_")
        mode = NIGHT if suffix == "lowlight" else SLOW
        resolution = next(code for code, (dimensions, _) in VIDEO_GEOMETRIES.items() if dimensions == size)
        for hz, stock, *_ in mode_rates(mode, resolution):
            if fraction == str(stock):
                switches.append([f"video_{size}_{100 * hz}_{suffix}", *switch[1:]])
    if len(switches) > 150:
        raise ValueError("unexpected integer stream switch limits")
    return settings


def video_camera(settings, mode):
    video, = (node for node in settings["topmode"]["nodes"]
              if int(node["node_key"].split(";", 1)[0], 16) == mode)
    default, = (node for node in video["custom_id"]["nodes"]
                if node["node_key"].split(";", 1)[0] == "00")
    camera, = (node for node in default["camdev"]["nodes"]
               if node["node_key"].split(";", 1)[0] == "00")
    return camera


def normal_video_camera(settings):
    return video_camera(settings, 1)


def video_cameras(settings):
    for node in settings["topmode"]["nodes"]:
        mode = int(node["node_key"].split(";", 1)[0], 16)
        if mode == 1 or mode in EXTRA_VIDEO_MODES:
            yield mode, video_camera(settings, mode)


def burst_trial_enabled():
    for marker in (BURST_TRIAL, BURST_PREFERENCE):
        try:
            info = marker.lstat()
        except FileNotFoundError:
            continue
        if stat.S_ISREG(info.st_mode) and info.st_uid == 0 and stat.S_IMODE(info.st_mode) == 0o600 and not info.st_size:
            return True
    return False


def configure_middle_burst(settings, enabled):
    """Alias the factory short burst only in the normal M still size."""
    still, = (node for node in settings["topmode"]["nodes"] if node["node_key"].startswith("05;"))
    default, = (node for node in still["custom_id"]["nodes"] if node["node_key"].startswith("00;"))
    camera, = (node for node in default["camdev"]["nodes"] if node["node_key"].startswith("00;"))
    matched = 0
    for advance in camera.get("advance_mode", {}).get("nodes", ()):
        for storage in advance.get("p_storage_format", {}).get("nodes", ()):
            for size in storage.get("p_size", {}).get("nodes", ()):
                if "0300" not in size["node_key"].split(";", 1)[0].split(","):
                    continue
                burst = size.get("time_limited_burst_param", {})
                for node in burst.get("nodes", ()):
                    encoded, _, attributes = node["node_key"].partition(";")
                    keys = encoded.split(",")
                    if BURST_FIVE not in keys:
                        continue
                    matched += 1
                    keys = [key for key in keys if key not in (BURST_THREE, PREVIOUS_BURST_THREE)]
                    if enabled:
                        keys.append(BURST_THREE)
                    node["node_key"] = ",".join(keys) + ";" + attributes
                current, sep, attributes = burst.get("cur_node", "").partition(";")
                if current == PREVIOUS_BURST_THREE or (not enabled and current == BURST_THREE):
                    burst["cur_node"] = "0000000001" + sep + attributes
    if enabled and matched != 3:
        raise ValueError("unexpected AC204 middle-size burst settings")


def format_rational(encoded):
    fmt = bytes.fromhex(encoded)
    if len(fmt) != 26:
        return None
    return struct.unpack_from("<BII", fmt)


def restore_selected_integer_rate(settings):
    for mode, camera in video_cameras(settings):
        restore_camera_rate(camera["v_format"], mode)


def restore_camera_rate(video, mode):
    encoded, attributes = video["cur_node"].split(";", 1)
    rate = format_rational(encoded)
    if rate and rate[2] == 1001 and any(rate[1] == hz * 1000 for hz, *_ in mode_rates(mode, rate[0])):
        fmt = bytearray.fromhex(encoded)
        struct.pack_into("<I", fmt, 5, 1000)
        if struct.unpack_from("<II", fmt, 18) == (rate[1], 1001):
            struct.pack_into("<I", fmt, 22, 1000)
        elif mode == SLOW and struct.unpack_from("<II", fmt, 18) == (30000, 1001):
            struct.pack_into("<I", fmt, 22, 1000)
        video["cur_node"] = fmt.hex() + ";" + attributes


def add_video_formats(settings):
    for mode, camera in video_cameras(settings):
        add_camera_formats(camera, mode)
    return settings


def add_camera_formats(camera, mode):
    for resolution in (*VIDEO_GEOMETRIES, *TRACK_GEOMETRIES):
        for hz, _, _, _, _ in mode_rates(mode, resolution):
            fractional = (resolution, hz * 1000, 1001)
            exact = (resolution, hz * 1000, 1000)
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
                    if struct.unpack_from("<II", template, 18) == (hz * 1000, 1001):
                        struct.pack_into("<I", template, 22, 1000)
                    keys.append(template.hex())
                    node["node_key"] = ",".join(keys) + ";" + attributes
            if matches != 1:
                raise ValueError(f"missing unique {resolution:#04x} {hz} fps setting")

    cap = bytes.fromhex(camera["camcap_video_format"])
    if len(cap) < 7 or cap[:4] != b"\x02\x00\x00\x01":
        raise ValueError("unexpected video format capability header")
    length, count = struct.unpack_from("<HB", cap, 4)
    if length != 1 + 3 * count or len(cap) != 7 + 3 * count:
        raise ValueError("unexpected video format capability length")
    rows = list(struct.iter_unpack("<3B", cap[7:]))
    for resolution in (*VIDEO_GEOMETRIES, *TRACK_GEOMETRIES):
        for _, _, fraction_enum, exact_enum, _ in mode_rates(mode, resolution):
            _, _, flags = next(row for row in rows if row[:2] == (resolution, fraction_enum))
            if not any(row[:2] == (resolution, exact_enum) for row in rows):
                rows.append((resolution, exact_enum, flags))
    data = b"".join(struct.pack("<3B", *row) for row in rows)
    camera["camcap_video_format"] = (cap[:4] + struct.pack("<HB", 1 + len(data), len(rows)) + data).hex()


def remove_video_formats(settings):
    for mode, camera in video_cameras(settings):
        remove_camera_formats(camera, mode)
    return settings


def remove_camera_formats(camera, mode):
    video = camera["v_format"]
    exact = {(resolution, rate * 1000, 1000)
             for resolution in (*VIDEO_GEOMETRIES, *TRACK_GEOMETRIES) for rate, *_ in mode_rates(mode, resolution)}
    current, remainder = video["cur_node"].split(";", 1)
    if format_rational(current) in exact:
        fmt = bytearray.fromhex(current)
        struct.pack_into("<I", fmt, 5, 1001)
        if struct.unpack_from("<II", fmt, 18) == (struct.unpack_from("<I", fmt, 1)[0], 1000):
            struct.pack_into("<I", fmt, 22, 1001)
        elif mode == SLOW and struct.unpack_from("<II", fmt, 18) == (30000, 1000):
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
    exact_rows = {(resolution, enum)
                  for resolution in (*VIDEO_GEOMETRIES, *TRACK_GEOMETRIES)
                  for _, _, _, enum, _ in mode_rates(mode, resolution)}
    kept = [row for row in struct.iter_unpack("<3B", raw[7:]) if row[:2] not in exact_rows]
    if len(kept) != count:
        data = b"".join(struct.pack("<3B", *row) for row in kept)
        camera["camcap_video_format"] = (raw[:4] + struct.pack("<HB", 1 + len(data), len(kept)) + data).hex()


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
            if isinstance(settings, str):
                file.write(settings)
            else:
                json.dump(settings, file, ensure_ascii=False, separators=(",", ":"))
            file.flush()
            os.fsync(file.fileno())
            os.replace(staging, path)
        finally:
            staging.unlink(missing_ok=True)


def prepare():
    gst = stream_profiles(read_factory(GST_PROFILE, GST_DIGEST))
    plugin = night_plugin_profile()
    default = add_video_formats(read_factory(DEFAULT_SETTINGS, SETTINGS_DIGEST))
    if CURRENT_SETTINGS.is_file() and CURRENT_SETTINGS.stat().st_size:
        current = json.loads(CURRENT_SETTINGS.read_bytes())
        if any(current[key] != default[key] for key in ("md5sum", "version", "usu_enable_version")):
            raise ValueError("unexpected current camera setting version")
        current = add_video_formats(current)
    else:
        current = default
    if integer_mode_selected():
        restore_selected_integer_rate(current)
    burst_trial = burst_trial_enabled()
    configure_middle_burst(default, burst_trial)
    if current is not default:
        configure_middle_burst(current, burst_trial)
    RUNTIME.mkdir(mode=0o700, exist_ok=True)
    if RUNTIME.is_symlink() or RUNTIME.stat().st_uid != 0 or RUNTIME.stat().st_mode & 0o077:
        raise ValueError("unexpected integer rate runtime directory")
    (RUNTIME / "timing-intent").unlink(missing_ok=True)
    (RUNTIME / "project-integer-rate").unlink(missing_ok=True)
    publish(RUNTIME / "gst-frwk-candidate.json", gst)
    publish(RUNTIME / "plugins-candidate.conf", plugin)
    publish(RUNTIME / "default-usf-candidate.json", default)
    publish(RUNTIME / "current-usf-candidate.json", current)
    if burst_trial:
        try:
            info = BURST_PROFILE.lstat()
        except FileNotFoundError:
            fd = os.open(BURST_PROFILE, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
            os.close(fd)
        else:
            if not stat.S_ISREG(info.st_mode) or info.st_uid or stat.S_IMODE(info.st_mode) != 0o600 or info.st_size:
                raise ValueError("unexpected native burst activation marker")
    receipt = RUNTIME / "settings-source"
    receipt.write_text(f"{hashlib.sha256(Path(__file__).read_bytes()).hexdigest()}:{int(burst_trial)}\n")


def restore_factory_formats(*, check_only=False):
    current = factory = None
    if CURRENT_SETTINGS.exists():
        info = CURRENT_SETTINGS.lstat()
        if not stat.S_ISREG(info.st_mode) or info.st_uid != 0 or info.st_gid != 0:
            raise ValueError("unexpected physical camera settings file")
        current = json.loads(CURRENT_SETTINGS.read_bytes())
        if current.get("version") != "0051":
            raise ValueError("unexpected camera settings version")
        factory = remove_video_formats(copy.deepcopy(current))
        configure_middle_burst(factory, False)
    try:
        access = os.O_RDONLY if check_only else os.O_RDWR
        descriptor = os.open(TIMECODE_SETTINGS, access | os.O_CLOEXEC | os.O_NOFOLLOW)
    except FileNotFoundError:
        descriptor = None
    if descriptor is not None:
        try:
            owner = os.fstat(descriptor)
            if not stat.S_ISREG(owner.st_mode) or owner.st_uid != 0 or owner.st_gid != 0:
                raise ValueError("unexpected timecode recovery file")
            data = os.pread(descriptor, 179, 0)
            if not check_only and owner.st_size == len(data) == 179:
                numerator, denominator = struct.unpack_from("<II", data, 3)
                if denominator == 1000 and any(numerator == hz * 1000 for hz, *_ in RATES):
                    if os.pwrite(descriptor, struct.pack("<I", 1001), 7) != 4:
                        raise OSError("could not restore the factory timecode rate")
                    os.fsync(descriptor)
        finally:
            os.close(descriptor)
    if not check_only:
        if factory != current:
            publish(CURRENT_SETTINGS, factory, preserve_existing=True)
        BURST_PROFILE.unlink(missing_ok=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--restore-factory-formats"]:
        restore_factory_formats()
    elif sys.argv[1:] == ["--check-factory-formats"]:
        restore_factory_formats(check_only=True)
    elif not sys.argv[1:]:
        prepare()
    else:
        sys.exit("expected --check-factory-formats, --restore-factory-formats or no arguments")
