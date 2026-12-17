"""Pinned stock-library identities: the camera-side hooks must check exactly the
files the deploy script registers (a mistyped hash once made a hook a silent
passthrough)."""
import re
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]

HOOKS = {
    'daemon/video/color/video_proxy_restore.c': ('/usr/lib/libgst_frwk_base.so', 'FRWK'),
    'daemon/video/color/video_lrv_switch.c': ('/usr/lib/libgst_frwk_base.so', 'FRWK'),
    'daemon/photo/heic/heic_dcf_scan.c': ('/usr/lib/libdcam_fnm_ent2.so', None),
}


class PinnedStockHashes(unittest.TestCase):
    def test_hook_hashes_match_the_deploy_registry(self):
        registry = {}
        for sha, path in re.findall(r'([0-9a-f]{64}:(/usr/lib/[A-Za-z0-9_.]+))', (ROOT / 'deploy/photo-runtime-update.sh').read_text()):
            registry[path] = sha.split(':')[0]
        for library, _ in HOOKS.values():
            self.assertIn(library, registry)
        for source, (library, macro) in HOOKS.items():
            text = (ROOT / source).read_text()
            path = next(re.finditer(r'"' + re.escape(library) + r'"', text), None)
            self.assertIsNotNone(path, (source, library))
            literals = set(re.findall(r'"([0-9a-f]{64})"', text[:path.start()] + text[path.end():]))
            self.assertIn(registry[library], literals, (source, library))
            if macro:
                self.assertIn('#define %s_SHA "%s"' % (macro, registry[library]), text)



if __name__ == '__main__':
    unittest.main()
