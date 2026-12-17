import ctypes as C
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
KEY = bytes.fromhex(
    '0000001740010c01ffff222000000300b0000003000003009cac09'
    '00000028420101222000000300b0000003000003009ca001e02002207c4b65aee4c92ea6a02020205da14250'
    '0000000c4401c0e73c2241e0f07bd842'
)


class LogMux(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        lib = Path(directory.name) / 'mux.so'
        subprocess.run(['cc', '-O2', '-fPIC', '-shared', '-I', str(ROOT), '-x', 'c', '-',
                        str(ROOT/'gui/sha256.c'), '-ldl', '-pthread', '-o', str(lib)],
                       text=True, check=True, input='''
#include "daemon/video/color/video_log_mux.c"
int codes(int profile, uint32_t out[2]) { return profile_codes(profile, out); }
const char *dbcm(int profile) { return profile_dbcm(profile); }
static int restore_intent;
static int test_intended(int profile) { return restore_intent && profile == 1; }
int ml_proxy_restore_intended(int profile) { return test_intended(profile); }
/* One simulated clip: main and proxy contexts, a stock dbcm=3 dictionary and
 * a recorder of every av_dict_set call with its exact first argument. */
static char arena[2][0x4b0];
static const char *entry[2] = {"dbcm", "3"};
static char sets[12][64];
static int nsets, bad_slot, armed, proof_ok;
static int test_armed(void) { return armed; }
static int test_confirmed(int profile) { return proof_ok == profile; }
static const void *test_get(void *dict, const char *key, const void *prev, int flags) {
    if (dict != (void *)entry || prev || flags || strcmp(key, "dbcm")) return NULL;
    return entry;
}
static int test_set(void *slot, const char *key, const char *value, int flags) {
    /* av_dict_set contract: the first argument addresses the dictionary pointer. */
    if (slot != arena[0] + 0x4a0 && slot != arena[1] + 0x4a0) { bad_slot = 1; return -1; }
    if (flags) bad_slot = 2;
    snprintf(sets[nsets++], sizeof sets[0], "%d:%s=%s", slot == arena[1] + 0x4a0, key, value ? value : "-");
    return 0;
}
const char *clip_log(int profile, int proven, int intent) {
    static char out[700];
    size_t used = 0;
    nsets = bad_slot = 0;
    armed = profile;
    proof_ok = proven ? profile : 0;
    for (int i = 0; i < 2; i++) {
        memset(arena[i], 0, sizeof arena[i]);
        memcpy(arena[i] + 0x4a0, (const void *[]){entry}, sizeof(void *));
    }
    mux.dict = test_set;
    mux.dict_get = test_get;
    read_armed = test_armed;
    isp_confirmed = test_confirmed;
    proxy_restored = test_intended;
    restore_intent = intent;
    open_file(arena[0], 1);
    open_file(arena[1], 0);
    uint8_t sample[8] = {0};
    if (profile) begin_clip(arena[0], sample, profile);
    close_file(arena[0]);
    close_file(arena[1]);
    for (int i = 0; i < nsets; i++)
        used += (size_t)snprintf(out + used, sizeof out - used, "%s%s", i ? "," : "", sets[i]);
    snprintf(out + used, sizeof out - used, "%s", bad_slot ? " BAD_SLOT" : "");
    return out;
}
int confirmed(uint64_t gamma, uint64_t matrix, unsigned profile, uint64_t now) {
    const uint64_t proof[] = {gamma, matrix};
    return ml_profile_confirmed(proof, profile, now);
}
int update(uint8_t *data, size_t n) {
    uint8_t *vui = log_vui(data, n);
    if (!vui) return 0;
    vui[0] = vui[1] = 0x40;
    return 1;
}
''')
        native = C.CDLL(str(lib))
        cls.confirmed = native.confirmed
        cls.confirmed.argtypes = [C.c_uint64, C.c_uint64, C.c_uint, C.c_uint64]
        cls.codes = native.codes
        cls.codes.argtypes = [C.c_int, C.POINTER(C.c_uint32 * 2)]
        cls.dbcm = native.dbcm
        native.clip_log.restype = C.c_char_p
        native.clip_log.argtypes = [C.c_int, C.c_int, C.c_int]
        cls.clip = staticmethod(lambda profile, proven, intent=0: native.clip_log(profile, proven, intent).decode())
        cls.dbcm.restype = C.c_char_p
        cls.update = native.update
        cls.update.argtypes = [C.c_void_p, C.c_size_t]

    def test_requires_recent_isp_confirmation_for_the_same_profile(self):
        gamma = (10000 << 8) | 2
        matrix = (10015 << 8) | 2
        self.assertTrue(self.confirmed(gamma, matrix, 2, 10020))
        self.assertFalse(self.confirmed(gamma, matrix, 1, 10020))
        self.assertFalse(self.confirmed(gamma, matrix - 1, 2, 10020))
        self.assertFalse(self.confirmed(gamma, matrix, 2, 11001))
        self.assertFalse(self.confirmed(gamma, matrix, 2, 10010))
        self.assertFalse(self.confirmed(0, 0, 0, 10010))

    def test_dlog_keeps_bt709_and_takes_djis_dlog_marker(self):
        out = (C.c_uint32 * 2)()
        self.assertEqual(self.codes(1, out), 0)          # no nclx/SPS rewrite
        self.assertEqual(self.dbcm(1), b'2')              # Pocket 4P D-Log marker
        self.assertEqual(self.codes(0, out), 0)
        self.assertIsNone(self.dbcm(0))

    def test_clog2_uses_canons_unspecified_codes_and_no_dji_marker(self):
        out = (C.c_uint32 * 2)()
        self.assertEqual(self.codes(2, out), 1)
        self.assertEqual(list(out), [2, 2])
        self.assertIsNone(self.dbcm(2))

    def test_dlog_clip_keeps_stock_bt709_and_publishes_the_dlog_marker(self):
        self.assertEqual(self.clip(1, 1), '0:dbcm=2,1:dbcm=2,0:comment=DJI D-Log / D-Gamut,0:description=DJI D-Log / D-Gamut')

    def test_clog2_clip_uses_canon_codes_and_omits_the_dji_marker(self):
        self.assertEqual(self.clip(2, 1), '0:dbcm=-,1:dbcm=-,0:comment=Canon Log 2 / Cinema Gamut,0:description=Canon Log 2 / Cinema Gamut')

    def test_unproven_clip_restores_both_stock_markers_before_the_trailer(self):
        marker = {1: '2', 2: '-'}
        for profile in (1, 2):
            opened = '0:dbcm=%s,1:dbcm=%s' % (marker[profile], marker[profile])
            self.assertEqual(self.clip(profile, 0), opened + ',0:dbcm=3,1:dbcm=3')

    def test_restored_dlog_proxy_is_sdr_and_carries_no_log_marker(self):
        self.assertEqual(self.clip(1, 1, 1), '0:dbcm=2,1:dbcm=-,0:comment=DJI D-Log / D-Gamut,0:description=DJI D-Log / D-Gamut')

    def test_stock_clip_is_never_touched(self):
        self.assertEqual(self.clip(0, 0), '')

    def test_only_two_vui_fields_change(self):
        data = C.create_string_buffer(KEY + bytes(range(256)))
        before = data.raw
        self.assertEqual(self.update(data, len(data)), 1)
        self.assertEqual(self.update(data, len(data)), 0)
        self.assertEqual([i for i, (x, y) in enumerate(zip(data.raw, before)) if x != y], [64, 65])
        bits = ''.join(f'{x:08b}' for x in data.raw[31:71].replace(bytes([0, 0, 3]), bytes(2)))
        self.assertEqual(bits[233:235], '01')  # limited range, color description present
        self.assertEqual([int(bits[i:i+8], 2) for i in (235, 243, 251)], [2, 2, 1])

    def test_truncated_shifted_or_unknown_sps_is_not_changed(self):
        for n in range(len(KEY)):
            data = C.create_string_buffer(KEY)
            self.assertEqual(self.update(data, n), 0)
            self.assertEqual(data.raw[:len(KEY)], KEY)
        for offset in (0, 4, 30, 32, 41, 65, 70, 75):
            key = bytearray(KEY)
            key[offset] ^= 1
            data = C.create_string_buffer(bytes(key))
            self.assertEqual(self.update(data, len(key)), 0)
            self.assertEqual(data.raw[:len(key)], key)