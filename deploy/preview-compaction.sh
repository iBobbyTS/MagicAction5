#!/usr/bin/env bash
# Optional Action 5 Pro companion. 'install' creates the files but does not enable it.
set -euo pipefail
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
CODE="$ROOT/daemon/photo/raw/preview_compactor.py"
UNIT="$ROOT/daemon/magicaction5-preview.service"
SER=123456789ABCDEF
remote() { adb -s "$SER" shell -T "$@"; }
check() {
    python3 - "$CODE" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1]); compile(p.read_bytes(), str(p), 'exec')
PY
    shasum -a 256 "$CODE" "$UNIT"
}
preflight() {
    check
    remote python3 -I -B - --check-device < "$CODE"
}
case "${1:-check}" in
    check) check ;;
    preflight) preflight ;;
    install)
        test "$#" = 1
        preflight
        # Install exclusively; do not overwrite existing files, settings or units.
        python3 - "$CODE" "$UNIT" <<'PY' | remote python3 -I -B -
import base64, sys
from pathlib import Path
payload = [base64.b64encode(Path(p).read_bytes()).decode() for p in sys.argv[1:]]
print('payload = '+repr(payload))
print('''
import base64, os, stat
from pathlib import Path
paths = [Path('/data/magicaction5/preview_compactor.py'), Path('/etc/systemd/system/magicaction5-preview.service')]
marker = Path('/data/magicaction5/preview-compaction.enabled')
if os.getuid() != 0 or os.path.lexists(marker):
    raise RuntimeError('root required; existing opt-in marker refused')
for p in paths:
    if not p.parent.is_dir() or p.parent.is_symlink() or os.path.lexists(p):
        raise RuntimeError('unsupported install destination: '+str(p))
created = []
try:
    for p, encoded in zip(paths, payload):
        fd = os.open(p, os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW|os.O_WRONLY, 0o644)
        created.append((p, os.fstat(fd)))
        with os.fdopen(fd, 'wb') as out:
            out.write(base64.b64decode(encoded, validate=True)); out.flush(); os.fsync(out.fileno())
        with p.open('rb') as f:
            if f.read() != base64.b64decode(encoded, validate=True):
                raise RuntimeError('install readback failed: '+str(p))
except BaseException:
    for p, before in reversed(created):
        if os.path.samestat(before,p.lstat()):
            p.unlink()
    raise
''')
PY
        remote systemctl daemon-reload
        printf '%s\n' 'Installed, inactive. No camera or GUI services were restarted.'
        ;;
    enable)
        if [ "$#" != 2 ] || [ "${2:-}" != --accept-main-jpg-removal ]; then
            echo 'Refusing to enable without --accept-main-jpg-removal' >&2
            exit 2
        fi
        preflight
        code_sha=$(shasum -a 256 "$CODE" | awk '{print $1}')
        unit_sha=$(shasum -a 256 "$UNIT" | awk '{print $1}')
        printf '%s  /data/magicaction5/preview_compactor.py\n%s  /etc/systemd/system/magicaction5-preview.service\n' "$code_sha" "$unit_sha" | remote sha256sum -c -
        remote 'set -e; umask 077; p=/data/magicaction5/preview-compaction.enabled; test ! -L "$p"; if [ -e "$p" ]; then test -f "$p"; else : > "$p"; fi; systemctl enable --now magicaction5-preview.service'
        ;;
    disable)
        test "$#" = 1
        remote systemctl disable --now magicaction5-preview.service
        remote 'set -e; p=/data/magicaction5/preview-compaction.enabled; if [ -e "$p" ]; then test ! -L "$p"; test "$(realpath "$p")" = /data/magicaction5/preview-compaction.enabled; unlink "$p"; fi'
        ;;
    *) echo 'usage: preview-compaction.sh check|preflight|install|enable --accept-main-jpg-removal|disable' >&2; exit 2 ;;
esac
