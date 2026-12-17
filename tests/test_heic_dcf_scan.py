"""The stock DCF scanner must keep .HEIC photos across restarts (host predicates)."""
import ctypes as C
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class HeicDcfScan(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        lib = Path(directory.name) / 'dcf.so'
        subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIC', '-shared', '-I', str(ROOT),
                        str(ROOT / 'daemon/photo/heic/heic_dcf_scan.c'), str(ROOT / 'gui/sha256.c'),
                        '-ldl', '-o', str(lib)], check=True)
        native = C.CDLL(str(lib))
        native.ml_heic_dcf_alias.argtypes = [C.c_char_p, C.c_char_p]
        native.ml_heic_dcf_classifier.argtypes = [C.c_uint64, C.c_uint64]
        native.DjiEntDCF_StrCmp.argtypes = [C.c_char_p, C.c_char_p, C.c_int]
        cls.native = native

    def test_only_the_heic_extension_is_matched_against_the_jpg_literal(self):
        alias = lambda a, b: self.native.ml_heic_dcf_alias(a, b)
        self.assertEqual(alias(b'.HEIC', b'.JPG'), 1)
        self.assertEqual(alias(b'.heic', b'.JPG'), 1)
        for left, right in ((b'.HEIC', b'.DNG'), (b'.HEIC', b'.JPEG'), (b'.JPG', b'.JPG'), (b'.HEICX', b'.JPG'),
                            (b'x.HEIC', b'.JPG'), (b'.HIF', b'.JPG'), (None, b'.JPG'), (b'.HEIC', None), (None, None)):
            self.assertEqual(alias(left, right), 0, (left, right))

    def test_classifier_ranges_are_half_open_and_need_the_image_base(self):
        inside = self.native.ml_heic_dcf_classifier
        base = 0x7f0000000000
        for offset in (0x2feb0, 0x30000, 0x3083c, 0x54f60, 0x553fc):
            self.assertEqual(inside(base + offset, base), 1, hex(offset))
        for offset in (0x2feac, 0x30840, 0x54f5c, 0x55400, 0x39a50, 0x5dcd0):
            self.assertEqual(inside(base + offset, base), 0, hex(offset))
        self.assertEqual(inside(0x2feb0, 0), 0)

    def test_without_the_stock_image_every_call_is_passed_through(self):
        compare = lambda a, b, n=4: self.native.DjiEntDCF_StrCmp(a, b, n)
        # The stock image is absent here, so nothing is aliased.
        self.assertNotEqual(compare(b'.HEIC', b'.JPG'), 0)
        self.assertEqual(compare(b'.JPG', b'.JPG'), 0)
        self.assertNotEqual(compare(b'.heic', b'.JPG'), 0)
        self.assertEqual(compare(None, b'.JPG'), -1)
        self.assertEqual(compare(b'.HEIC', None), -1)


if __name__ == '__main__':
    unittest.main()
