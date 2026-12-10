"""Install or restore the MagicAction5 image loader in the two stock AC204 slots."""

import hashlib
import json
import os
import sys
import tempfile
from pathlib import Path


DISPLAYS = (
    ("disp0", "/data/local/tmp/disp0_plugins_config.json.bak",
     "b196b2bd7415a2c4a4970a9292aac7e3b5b01e7f822aad4098aceed2ba6a41cf",
     "libmagicaction5_gui.so", "menu", "magicaction5-gui"),
    ("disp1", "/data/magicaction5/disp1_plugins_config.json.factory-ae59b686",
     "ae59b686e0d22bf37838660f74dfb467a4067c64329e2633dc6a3b917599a56c",
     "libmagicaction5_gui_front.so", "front-param", "magicaction5-gui-front"),
)


def replace(path, contents, permissions):
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=path.name + ".", delete=False) as out:
        staged = Path(out.name)
        try:
            out.write(contents)
            out.flush()
            os.chmod(staged, permissions)
            os.fsync(out.fileno())
            os.replace(staged, path)
        finally:
            if staged.exists():
                staged.unlink()


def plan(display, backup_name, digest, lib, mode, state):
    path = Path(f"/etc/{display}_plugins_config.json")
    backup = Path(backup_name)
    if path.is_symlink() or backup.is_symlink():
        raise ValueError(f"Unexpected symlink for {display}")
    current = path.read_bytes()
    stock = backup.read_bytes() if backup.exists() else current
    if hashlib.sha256(stock).hexdigest() != digest:
        raise ValueError(f"Unrecognized original configuration for {display}")
    desired = json.loads(stock)
    (slot,) = [item for item in desired["plugins_configs"]
               if item["creator_func_name"] == "gui_image_loader_create"]
    slot["plugin"] = "/data/magicaction5/" + lib
    slot["parameter"] = ["image_loader_id=1;", f"ac_mode={mode};", f"ac_state=/run/{state};"]
    installed = json.loads(current) == desired
    if not installed and current != stock:
        raise ValueError(f"Unrecognized installed configuration for {display}")
    return path, backup, stock, desired, installed


operation = sys.argv[1]
if operation not in ("check", "install", "rollback"):
    sys.exit(2)
for path, backup, stock, desired, installed in [plan(*display) for display in DISPLAYS]:
    if operation == "install" and not installed:
        if not backup.exists():
            with backup.open("xb") as out:
                out.write(stock)
                out.flush()
                os.fsync(out.fileno())
        replace(path, (json.dumps(desired, indent=4) + "\n").encode(), path.stat().st_mode & 0o777)
    elif operation == "rollback" and installed:
        replace(path, stock, path.stat().st_mode & 0o777)
