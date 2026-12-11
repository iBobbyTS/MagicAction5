"""Locate files produced by the original camera on either media store."""
import os

from .raw.preview_compactor import CLOSE, CREATE, DCF_DIR, ISDIR, MEDIA, MOVED_TO, Watch


def media_folders():
    # Watch both factory media stores so a storage change cannot be mistaken for a lost shot.
    for volume in [MEDIA, *(p for p in MEDIA.parent.iterdir() if p.name != MEDIA.name)]:
        root = volume / "DCIM"
        if not root.is_dir() or root.is_symlink() or volume.is_symlink():
            continue
        yield root
        yield from (folder for folder in root.iterdir()
                    if DCF_DIR.fullmatch(folder.name) and folder.is_dir() and not folder.is_symlink())


class ShotFiles:
    def __init__(self):
        self.watch = Watch()
        self.known = {}
        try:
            for folder in media_folders():
                self.add(folder)
            if not self.known:
                raise RuntimeError("找不到相机照片存储")
        except BaseException:
            self.watch.close()
            raise

    def add(self, folder):
        self.known[folder] = set(os.listdir(folder))
        self.watch.add(folder, CLOSE | CREATE | MOVED_TO)

    def drain(self):
        for folder, name, event in self.watch.read():
            path = folder / name
            if folder.name == "DCIM":
                if event & ISDIR and event & (CREATE | MOVED_TO) and DCF_DIR.fullmatch(name):
                    self.add(path)
            # Direct DNGs are synced and closed in staging before publication.
            elif ((event & CLOSE or event & MOVED_TO and path.suffix.upper() == ".DNG")
                  and name not in self.known[folder] and path.suffix.upper() in {".JPG", ".DNG"}):
                self.known[folder].add(name)
                yield path

    def close(self):
        self.watch.close()
