"""The video setting markers (LRV recording / LRF restoration) must exist whenever
the camera-side hooks read them: at camera-service start and after the runtime
directory of qmmf-server has been emptied."""
import json
from pathlib import Path
import tempfile
import unittest

from daemon.video.color import video_settings_markers as markers

ROOT = Path(__file__).resolve().parents[1]


class VideoSettingsMarkers(unittest.TestCase):
    def test_published_from_the_saved_configuration(self):
        with tempfile.TemporaryDirectory() as root:
            cfg, run = Path(root) / 'cfg', Path(root) / 'run' / 'magicaction5-video-log'
            cfg.mkdir()
            self.assertEqual(markers.publish(cfg / 'config.json', run), {'proxy_restore': 1, 'proxy_record': 1})
            self.assertEqual((run / 'proxy-record').read_text(), '1')
            self.assertEqual((run / 'proxy-restore').read_text(), '1')
            self.assertEqual(oct((run / 'proxy-record').stat().st_mode & 0o777), '0o600')
            (cfg / 'config.json').write_text(json.dumps({'proxy_record': 0, 'proxy_restore': 1, 'heic_quality': 2}))
            markers.publish(cfg / 'config.json', run)
            self.assertEqual(((run / 'proxy-record').read_text(), (run / 'proxy-restore').read_text()), ('0', '1'))
            (cfg / 'config.json').write_text(json.dumps({'proxy_record': 1, 'proxy_restore': 0}))
            markers.publish(cfg / 'config.json', run)
            self.assertEqual(((run / 'proxy-record').read_text(), (run / 'proxy-restore').read_text()), ('1', '0'))
            self.assertEqual([p.name for p in run.iterdir()], ['proxy-record', 'proxy-restore'], 'no temporary files are left')

    def test_bad_or_missing_configuration_falls_back_to_the_stock_behaviour(self):
        with tempfile.TemporaryDirectory() as root:
            cfg, run = Path(root) / 'cfg', Path(root) / 'run'
            cfg.mkdir()
            self.assertEqual(markers.publish(cfg / 'config.json', run), {'proxy_restore': 1, 'proxy_record': 1})
            (cfg / 'config.json').write_text('{not json')
            self.assertEqual(markers.publish(cfg / 'config.json', run)['proxy_record'], 1)
            (cfg / 'config.json').write_text(json.dumps({'proxy_record': 'off', 'proxy_restore': None}))
            self.assertEqual(markers.publish(cfg / 'config.json', run), {'proxy_restore': 1, 'proxy_record': 1})

    def test_camera_service_publishes_the_markers_before_it_starts(self):
        unit = (ROOT / 'deploy/photo-app-runtime.sh').read_text()
        line = next(l for l in unit.splitlines() if l.startswith('ExecStartPre='))
        self.assertTrue(line.startswith('ExecStartPre=-'), 'a failing helper must never block the stock camera service')
        self.assertIn('/data/magicaction5/video/color/video_settings_markers.py', line)
        self.assertIn('video/color/video_settings_markers.py', (ROOT / 'deploy/deploy.sh').read_text())


if __name__ == '__main__':
    unittest.main()