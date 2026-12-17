"""Run the camera startup and migration scripts against a private fake root."""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DEPLOY = ROOT / "deploy"
UNIT = "systemd/system/qmmf-server.service.d"
LOG = "95-magic-action5-video-log.conf"


class CameraBoot(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.conf = self.base / "etc" / UNIT / LOG
        self.legacy = self.base / "run" / UNIT / LOG
        self.init = self.base / "etc/initscripts/data-init"
        self.log = self.base / "calls"
        self.log.touch()
        for f in (self.conf, self.legacy, self.init):
            f.parent.mkdir(parents=True, exist_ok=True)
        self.stock = "#!/bin/sh\necho stock >> calls\nexit_code=7\n(exit $exit_code)\n"
        self.init.write_text(self.stock)
        self.init.chmod(0o755)
        self.conf.write_text("# MagicAction5 video log\n")

    def script(self, name):
        source = (DEPLOY / name).read_text()
        for path in ("/etc/", "/run/", "/data/"):
            source = source.replace(path, str(self.base) + path)
        return source

    def run_sh(self, source, mode, success=True):
        mocks = "\n".join([
            "getprop() { echo qcs8550_ac204; }",
            "flock() { :; }",
            'systemctl() { echo "$*" >> calls; }',
            'sha256sum() { shasum -a 256 "$1"; }',
        ])
        result = subprocess.run(["sh", "-s", "--", mode], input=mocks + "\n" + source,
                                cwd=self.base, capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stderr)

    def installer(self):
        source = self.script("camera-boot.sh").replace("/usr/bin/timeout 3 /bin/systemctl", "./timeout 3 /bin/systemctl")
        source = source.replace("/proc/uptime", "uptime")
        hook = source.split("<<'HOOK'\n")[1].split("\nHOOK\n")[0] + "\n"
        for key, text in (("stock", self.stock), ("installed", self.stock + hook)):
            digest = hashlib.sha256(text.encode()).hexdigest()
            source = re.sub("^" + key + "=[a-f0-9]{64}$", key + "=" + digest, source, flags=re.M)
        return source

    def test_install_once_timeout_preserves_stock_status_and_rollback(self):
        installer = self.installer()
        self.run_sh(installer, "install")
        self.run_sh(installer, "install")
        (self.base / "uptime").write_text("2.8 0\n")
        command = self.base / "timeout"
        command.write_text('#!/bin/sh\necho "$*" >> calls\nexit 124\n')
        command.chmod(0o755)
        for _ in range(2):
            self.assertEqual(subprocess.call([self.init], cwd=self.base), 7)
        self.assertEqual(self.log.read_text().splitlines(), ["stock", "3 /bin/systemctl daemon-reload", "stock"])
        self.assertEqual((self.base / "run/magicaction5-camera-reload").read_text().split()[-1], "124")
        self.run_sh(installer, "rollback")
        self.assertEqual(self.init.read_text(), self.stock)
        self.assertTrue(os.access(self.init, os.X_OK))

    def test_unknown_original_or_damaged_backup_is_not_used(self):
        installer = self.installer()
        self.init.write_text("different firmware")
        self.run_sh(installer, "install", False)
        self.assertEqual(self.init.read_text(), "different firmware")
        self.init.write_text(self.stock)
        self.run_sh(installer, "install")
        installed = self.init.read_bytes()
        Path(str(self.init) + ".ma5-original").write_text("changed")
        self.run_sh(installer, "rollback", False)
        self.assertEqual(self.init.read_bytes(), installed)

    def test_old_gui_boot_is_inert_even_when_not_ready(self):
        self.run_sh(self.script("video-log-runtime.sh"), "boot")
        self.assertEqual(self.log.read_text(), "")
        self.assertNotIn("video-log-runtime.sh boot", (ROOT / "gui/plugin.c").read_text())

    def test_legacy_override_migrates_without_restart_and_composes_fps(self):
        runtime = self.script("video-log-runtime.sh")
        self.conf.rename(self.legacy)
        libs = self.base / "data/magicaction5"
        libs.mkdir(parents=True)
        sensor = libs / "libmagicaction5_qmmf_capture.so"
        color = libs / "libmagicaction5_video_log_native.so"
        sensor.touch()
        color.touch()
        fps = self.conf.with_name("94-magic-action5-integer-fps.conf")
        fps.write_text("# MagicAction5 integer fps\n")
        self.run_sh(runtime, "fps-compose")
        self.assertFalse(self.legacy.exists())
        self.assertIn(f"LD_PRELOAD={sensor}:{color}:libqcom_adapter.so", self.conf.read_text())
        fps.unlink()
        self.run_sh(runtime, "fps-compose")
        self.assertIn(f"LD_PRELOAD={color}:libqcom_adapter.so", self.conf.read_text())
        self.conf.write_text("unmanaged")
        self.run_sh(runtime, "fps-compose", False)
        self.assertEqual(self.conf.read_text(), "unmanaged")
        self.assertEqual(self.log.read_text(), "")
