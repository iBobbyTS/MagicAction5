"""Existing photo memory and camera thermal checks."""
from pathlib import Path
import time

THERMAL = Path("/sys/class/thermal/thermal_zone60/temp")


class PhotoMemoryError(RuntimeError):
    pass


def memory_available():
    with open("/proc/meminfo") as stream:
        return next(int(row.split()[1]) for row in stream if row.startswith("MemAvailable:"))


def health(floor):
    available = memory_available()
    if THERMAL.with_name("type").read_text().strip() != "camera-0":
        raise RuntimeError("无法核对相机温度")
    temperature = int(THERMAL.read_text())
    if temperature >= 65_000:
        raise RuntimeError(f"相机温度超限 ({temperature / 1000:.1f} °C)")
    if available < floor:
        raise PhotoMemoryError(f"相机内存不足 ({available} KiB)")


def wait_for_photo_memory(floor, timeout):
    deadline = time.monotonic() + timeout
    while True:
        try:
            health(floor)
            return
        except RuntimeError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.15)
