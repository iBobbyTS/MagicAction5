#!/usr/bin/python3
"""Publish the video setting markers before the camera service starts.

The hooks in the camera process latch "LRV recording" when the stock engine is
created, so the marker has to exist by then. /run/magicaction5-video-log belongs
to qmmf-server and is empty after every boot or stop, so neither the daemon nor
the hooks can rely on it. Only json and os are used: this runs while the camera
stack is coming up and must not touch it. Default for both settings: on."""
import json
import os

CFG = "/data/magicaction5/config.json"
RUN = "/run/magicaction5-video-log"


def publish(config=CFG, run_dir=RUN):
    settings = {"proxy_restore": 1, "proxy_record": 1}
    try:
        with open(config) as stream:
            stored = json.load(stream)
        if isinstance(stored, dict):
            for key in settings:
                if stored.get(key) in (0, 1):
                    settings[key] = int(stored[key])
    except (OSError, ValueError):
        pass
    os.makedirs(run_dir, mode=0o700, exist_ok=True)
    for key, value in settings.items():
        marker = os.path.join(run_dir, key.replace("_", "-"))
        tmp = marker + ".tmp"
        with open(tmp, "w") as stream:
            stream.write(str(value))
        os.chmod(tmp, 0o600)
        os.rename(tmp, marker)
    return settings


if __name__ == "__main__":
    publish()
