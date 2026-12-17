"""LRV recording switch: with the switch off the proxy encoder is fed a slideshow."""
import ctypes as C
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

# A stand-in for glib: the interposer must forward every emission to it.
FAKE_REAL = r"""
#include <stdarg.h>
#include <stdint.h>
void *last_instance, *last_sample;
const char *last_signal;
unsigned calls;
void g_signal_emit_by_name(void *instance, const char *signal, ...)
{
    va_list ap;
    va_start(ap, signal);
    void *sample = va_arg(ap, void *);
    int *answer = va_arg(ap, int *);
    va_end(ap);
    last_instance = instance;
    last_signal = signal;
    last_sample = sample;
    calls++;
    if (answer)
        *answer = 1;
}
"""


class LrvSwitch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        real = Path(directory.name) / 'real.so'
        lib = Path(directory.name) / 'lrv.so'
        subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIC', '-shared', '-x', 'c', '-', '-o', str(real)],
                       input=FAKE_REAL, text=True, check=True, capture_output=True)
        subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', '-fPIC', '-shared', '-I', str(ROOT / 'daemon/video/color'),
                        str(ROOT / 'daemon/video/color/video_lrv_switch.c'), str(ROOT / 'gui/sha256.c'), '-o', str(lib)],
                       text=True, check=True, capture_output=True)
        # On the camera the switch is a preload and RTLD_NEXT finds glib behind it;
        # macOS dyld does not resolve that here, so the stand-in is loaded first
        # and the switch falls back to the default lookup.
        cls.real = C.CDLL(str(real), mode=C.RTLD_GLOBAL)
        native = C.CDLL(str(lib), mode=C.RTLD_GLOBAL)
        P = C.c_void_p
        i64, u = C.c_int64, C.c_ulong

        class Clip(C.Structure):
            _fields_ = [('off', C.c_int), ('last_ns', i64)]

        class Thin(C.Structure):
            _fields_ = [('last_ns', i64), ('last_keep_ns', i64), ('kept', C.c_uint)]

        class State(C.Structure):
            _fields_ = [('clip', Clip), ('thin', Thin), ('clips', u), ('kept', u), ('held', u)]

        char = C.c_char_p
        native.ml_lrv_switch_off.argtypes = [char]; native.ml_lrv_switch_off.restype = C.c_int
        native.ml_lrv_clip_off.argtypes = [C.POINTER(Clip), char, i64]; native.ml_lrv_clip_off.restype = C.c_int
        native.ml_lrv_keep_sample.argtypes = [C.POINTER(Thin), C.c_int, i64]; native.ml_lrv_keep_sample.restype = C.c_int
        native.ml_lrv_decide.argtypes = [C.POINTER(State), char, i64]; native.ml_lrv_decide.restype = C.c_int
        native.ml_lrv_hold_sample.argtypes = []; native.ml_lrv_hold_sample.restype = C.c_int
        native.g_signal_emit_by_name.argtypes = [P, char, P, P]; native.g_signal_emit_by_name.restype = None
        cls.native, cls.State, cls.P = native, State, P
        # what the stand-in was asked to emit (data symbols, read in place)
        cls.seen = dict(instance=P.in_dll(cls.real, 'last_instance'), sample=P.in_dll(cls.real, 'last_sample'),
                        signal=char.in_dll(cls.real, 'last_signal'), calls=C.c_uint.in_dll(cls.real, 'calls'))

    def test_marker(self):
        off = lambda value: self.native.ml_lrv_switch_off(value)
        self.assertEqual((off(b'0'), off(b'1'), off(b''), off(None)), (1, 0, 0, 0))

    def test_the_decision_holds_for_a_clip_and_is_read_again_for_the_next(self):
        n = self.native
        clip = self.State().clip
        second = 1000000000
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'0', 10 * second), 1)          # first sample of a clip
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'1', 10 * second + 33000000), 1, '33 ms later: same clip')
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'0', 11 * second + 33000000), 1, 'one second of samples is one clip')
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'1', 12 * second + 40000000), 0, 'a gap longer than a second starts the next clip')
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'0', 12 * second + 73000000), 0)
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'0', 5 * second), 1, 'a clock that went backwards starts a new clip')
        clip = self.State().clip
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'1', 1), 0)
        self.assertEqual(n.ml_lrv_clip_off(C.byref(clip), b'0', 2), 0)

    def test_off_feeds_the_encoder_two_frames_then_one_per_second(self):
        n, second = self.native, 1000000000
        state = self.State()
        held = lambda value, at: n.ml_lrv_decide(C.byref(state), value, at)
        start = 10 * second
        self.assertEqual(held(b'0', start), 0, 'the first sample is kept: the encoder starts with an I frame')
        self.assertEqual(held(b'0', start + 33000000), 0, 'the second one too, so a P frame exists however short the clip is')
        self.assertEqual(held(b'0', start + 66000000), 1)
        self.assertEqual(held(b'0', start + 999000000), 1, 'not yet a second since the last kept sample')
        self.assertEqual(held(b'0', start + 1033000000), 0, 'one second after the last kept sample')
        self.assertEqual(held(b'0', start + 1066000000), 1)
        self.assertEqual((state.clips, state.kept, state.held), (1, 3, 3))
        self.assertEqual(held(b'1', start + 1100000000), 1, 'switched on within the clip: the decision holds until the next clip')
        self.assertEqual(held(b'0', 30 * second), 0, 'a gap starts the next clip, read as off again')
        self.assertEqual(held(b'0', 30 * second + 33000000), 0)
        self.assertEqual(held(b'0', 30 * second + 66000000), 1)
        self.assertEqual((state.clips, state.kept, state.held), (2, 5, 5))
        self.assertEqual(held(b'0', 4 * second), 0, 'a clock that went backwards starts a new clip')

    def test_on_pushes_every_sample(self):
        n, second = self.native, 1000000000
        state = self.State()
        for i in range(40):
            self.assertEqual(n.ml_lrv_decide(C.byref(state), b'1', (10 * second) + i * 33000000), 0)
        self.assertEqual((state.clips, state.kept, state.held), (0, 40, 0))
        thin = state.thin
        thin.kept = thin.last_ns = thin.last_keep_ns = 0
        for i in range(5):
            self.assertEqual(n.ml_lrv_keep_sample(C.byref(thin), 0, 1000 + i), 1)

    def test_settings_note_matches_the_thinned_proxy(self):
        page = (ROOT / 'gui/ui_encoding.c').read_text()
        self.assertIn('从下一段录像起生效', page)
        self.assertIn('每秒一帧', page, 'the switch keeps one proxy frame per second, it does not remove the proxy')
        self.assertNotIn('不生成低码率代理文件', page)
        self.assertNotIn('重启相机后生效', page, 'the switch is read again for every clip, no restart is needed')
        self.assertIn('"LRV 还原","LRV 录制"', page, 'independent row next to LRV restoration')

    def test_without_the_verified_library_every_emission_is_forwarded(self):
        # The host has no stock framework: the caller check cannot match, so the
        # arguments must reach glib's own function untouched.
        n, real = self.native, self.real
        answer = C.c_int(0)
        n.g_signal_emit_by_name(self.P(11), b'push-sample', self.P(22), C.byref(answer))
        seen = self.seen
        self.assertEqual((seen['instance'].value, seen['signal'].value, seen['sample'].value, answer.value), (11, b'push-sample', 22, 1))
        n.g_signal_emit_by_name(self.P(33), b'pull-sample', C.byref(answer), None)
        self.assertEqual((seen['instance'].value, seen['signal'].value, seen['calls'].value), (33, b'pull-sample', 2))

    def test_without_a_marker_file_nothing_is_held(self):
        self.assertEqual(self.native.ml_lrv_hold_sample(), 0)

    def test_call_site_constants_match_the_framework_disassembly(self):
        source = (ROOT / 'daemon/video/color/lrv_switch.h').read_text()
        self.assertIn('#define ML_LRV_PUSH_RETURN 0x12540', source)
        self.assertIn('#define ML_LRV_INTERVAL_NS 1000000000', source)


if __name__ == '__main__':
    unittest.main()
