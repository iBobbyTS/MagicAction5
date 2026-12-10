"""Factory three-shot mode used by computational photography."""
import hashlib
import os
from pathlib import Path
import stat
import struct

BURST_RUNTIME = Path("/run/magicaction5-fps")
BURST_TRIAL = BURST_RUNTIME / "computational-burst-trial"
BURST_PREFERENCE = Path("/data/magicaction5/native-burst.enabled")
BURST_PROFILE = BURST_RUNTIME / "computational-burst-profile"
MIDDLE_BURST = (200, 3)
BURST_THREE = struct.pack("<IB", *MIDDLE_BURST).hex()
PREVIOUS_BURST_THREE = "e803000003"
BURST_FIVE = "e803000005"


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


def publish_burst_profile(enabled):
    if enabled:
        try:
            info = BURST_PROFILE.lstat()
        except FileNotFoundError:
            fd = os.open(BURST_PROFILE, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
            os.close(fd)
        else:
            if not stat.S_ISREG(info.st_mode) or info.st_uid or stat.S_IMODE(info.st_mode) != 0o600 or info.st_size:
                raise ValueError("unexpected native burst activation marker")


def burst_profile_digest():
    return hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
