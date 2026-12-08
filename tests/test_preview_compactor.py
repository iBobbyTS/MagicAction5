#!/usr/bin/env python3
"""Focused tests use disposable synthetic JPEG/DNG/index files, no camera writes."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import ctypes.util
import fcntl
import os
from queue import Queue
from pathlib import Path
import select
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'daemon'))
import preview_compactor as pc


STEM = 'DJI_20261125160000_0421_D_A00'


def marker(tag, data):
    return bytes((255,tag)) + struct.pack('>H', len(data)+2) + data


def frame(w, h, data):
    sof = marker(0xc0,struct.pack('>BHHB',8,h,w,3)+b'\x01\x22\x00\x02\x11\x01\x03\x11\x01')
    scan = marker(0xda,b'\x03\x01\x00\x02\x11\x03\x11\x00\x3f\x00')
    return sof+scan+data+pc.EOI


def sample_jpg(frame_size, preview_size):
    thumb = pc.SOI + frame(160,120,b'\x12\x34')
    preview = pc.SOI + frame(*preview_size,b'\x21\x43')
    preview += b'\x8a' * (4096-len(preview))  # stock observations included nonzero post-EOI padding
    header = pc.SOI + marker(0xe1,b'Exif\0\0'+thumb) + marker(0xe1,b'http://ns.adobe.com/xap/1.0/\0value')
    rest = marker(0xe7,b'DJI-DBG\0tag') + marker(0xe8,b'PADDING\0') + frame(*frame_size,b'\x31'*15000)
    mpf = b'MPF\0II' + struct.pack('<HIH',42,8,2)
    mpf += struct.pack('<HHIIHHIII',0xb001,4,1,2,0xb002,7,32,38,0)
    primary = len(header)+len(mpf)+32+4+len(rest)
    mpf += struct.pack('<IIIHHIIIHH',0xa0030000,primary,0,0,2,0x40010001,len(preview),
                       primary-(len(header)+8),0,0)
    return header+marker(0xe2,mpf)+rest+preview, thumb, preview, primary


def sample_dng(path, preview, frame_size, preview_size):
    header = bytearray(4096)
    header[:8] = b'II' + struct.pack('<HI',42,8)
    count = 2*frame_size[0]*frame_size[1]
    offset = len(header)+len(preview)
    def put(at, rows):
        struct.pack_into('<H',header,at,len(rows))
        for idx,row in enumerate(rows):
            struct.pack_into('<HHII',header,at+2+12*idx,*row)
    put(8,[(330,4,2,80),(50706,1,4,0x401)])
    struct.pack_into('<II',header,80,128,384)
    put(128,[(256,4,1,frame_size[0]),(257,4,1,frame_size[1]),(258,3,1,16),
             (259,3,1,1),(262,3,1,32803),(273,4,1,offset),(277,3,1,1),
             (278,4,1,frame_size[1]),(279,4,1,count)])
    put(384,[(256,4,1,preview_size[0]),(257,4,1,preview_size[1]),(259,3,1,7),
             (273,4,1,len(header)),(279,4,1,len(preview))])
    with path.open('xb') as f:
        f.write(header+preview)
        f.truncate(offset+count)
    return len(header)


class PairTest(unittest.TestCase):
    def setUp(self):
        self.setup_pair((7296, 5472), (960, 720))

    def setup_pair(self, frame_size, preview_size, stem=STEM, file_type=1):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        folder = self.root/'DCIM/DJI_001'
        folder.mkdir(parents=True)
        self.j, self.d = (folder/(stem+e) for e in ('.JPG','.DNG'))
        self.orig,self.thumb,self.preview,off=sample_jpg(frame_size,preview_size)
        self.j.write_bytes(self.orig)
        doff=sample_dng(self.d,self.preview,frame_size,preview_size)
        side=self.root/'MISC/THM/DJI_001'
        side.mkdir(parents=True)
        self.scr, self.thm = (side/(stem+e) for e in ('.SCR','.THM'))
        self.scr.write_bytes(self.preview)
        self.thm.write_bytes(self.thumb)
        self.db = self.root/'MISC/AC004.db'
        with closing(sqlite3.connect(self.db)) as conn, conn:
            conn.executescript('''CREATE TABLE version_table(version INT);
                INSERT INTO version_table VALUES (19);
                CREATE TABLE gis_info_table (file_name TEXT,uuid INT,dcf_index INT,result INT,image_index INT,file_type INT);
                CREATE TABLE image_info_table (ID INTEGER PRIMARY KEY,thm_offset INT,thm_size INT,scr_offset INT,scr_size INT);''')
            conn.executemany('INSERT INTO gis_info_table VALUES (?,123,456,0,?,?)',
                             [(str(self.j),1,file_type),(str(self.d),2,file_type)])
            conn.executemany('INSERT INTO image_info_table VALUES (?,?,?,?,?)',
                             [(1,self.orig.index(self.thumb),len(self.thumb),off,len(self.preview)),
                              (2,0,0,doff,len(self.preview))])
        lib = ctypes.util.find_library('sqlite3') or 'libsqlite3.so.0'
        self.index = pc.Index(self.db,self.root.stat().st_dev,library=lib)
        self.stamps = tuple(map(pc.current_version,(self.j,self.d)))

    def prepared(self):
        return pc.Prepared(self.root,self.j,self.stamps,self.index.rows(self.j,self.d))

    def test_success_removes_main_preserves_pair_index_sidecars(self):
        db = self.db.read_bytes()
        exp = self.prepared()
        self.assertEqual(self.j.read_bytes(),self.orig)
        src_mtime = self.j.stat().st_mtime_ns
        exp.apply(lambda: None)
        self.assertLess(len(exp.result),len(self.orig))
        self.assertEqual(self.j.read_bytes(),exp.result)
        scan,eoi,_,_,preview,*_ = pc.jpg_layout(exp.result)
        self.assertEqual(eoi,scan+2)
        self.assertEqual(self.preview, preview)
        self.assertEqual(self.j.stat().st_mtime_ns,src_mtime)
        self.assertEqual(pc.current_version(self.d),self.stamps[1])
        self.assertEqual(self.db.read_bytes(),db)
        self.assertEqual((self.scr.read_bytes(),self.thm.read_bytes()),(self.preview,self.thumb))
        self.assertFalse(list(self.j.parent.glob('.magiclapse-preview-*')))

    def test_accepts_matching_geometry_without_fixed_resolution(self):
        for size, preview_size in (((4000, 2256), (1280, 720)),
                                   ((8000, 4512), (1280, 720)),
                                   ((3072, 3072), (720, 720))):
            with self.subTest(size=size, preview_size=preview_size):
                self.setup_pair(size, preview_size)
                exp = self.prepared()
                exp.apply(lambda: None)
                scan, eoi, _, _, preview, *_ = pc.jpg_layout(self.j.read_bytes())
                self.assertEqual(eoi, scan + 2)
                self.assertEqual(pc.jpeg_header(exp.result)[1], size)
                self.assertEqual(pc.jpeg_header(preview)[1], preview_size)
                self.assertEqual(preview, self.preview)
                self.assertEqual(pc.current_version(self.d), self.stamps[1])

    def test_burst_requires_two_successful_rows_for_its_own_files(self):
        self.setup_pair((4000, 2256), (1280, 720), stem=STEM+'_005', file_type=3)
        pair = self.prepared()
        with closing(sqlite3.connect(self.db)) as db, db:
            db.execute('UPDATE gis_info_table SET result=1 WHERE file_name=?', (str(self.d),))
        with self.assertRaisesRegex(ValueError, 'no shared successful exposure'):
            self.prepared()
        with closing(sqlite3.connect(self.db)) as db, db:
            db.execute('UPDATE gis_info_table SET result=0, file_type=1 WHERE file_name=?', (str(self.d),))
        with self.assertRaisesRegex(ValueError, 'no shared successful exposure'):
            self.prepared()
        self.assertEqual(self.j.read_bytes(), self.orig)
        self.assertLess(len(pair.result), len(self.orig))

    def test_rejects_dng_dimensions_inconsistent_with_own_data(self):
        for ifd_at, width, error in ((128, 7295, 'DNG raw strip size'),
                                     (384, 959, 'DNG preview dimensions')):
            with self.subTest(ifd_at=ifd_at):
                self.setup_pair((7296, 5472), (960, 720))
                with self.d.open('r+b') as f:
                    f.seek(ifd_at + 2 + 8)  # first entry is ImageWidth, stored inline
                    f.write(struct.pack('<I', width))
                self.stamps = tuple(map(pc.current_version,(self.j,self.d)))
                with self.assertRaisesRegex(ValueError, error):
                    self.prepared()
                self.assertEqual(self.j.read_bytes(), self.orig)

    def test_absent_then_locked_index_waits(self):
        # The camera's SQLite writer is a different process from the compactor.
        hold_lock = '''
import sqlite3
import sys

with sqlite3.connect(sys.argv[1], timeout=0) as db:
    db.execute('BEGIN EXCLUSIVE')
    print('locked', flush=True)
    sys.stdin.read()
'''
        with subprocess.Popen([sys.executable, '-c', hold_lock, str(self.db)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as writer:
            try:
                self.assertTrue(select.select([writer.stdout], [], [], 5)[0], 'SQLite writer did not start')
                self.assertEqual(writer.stdout.readline(), 'locked\n')
                with self.assertRaises(pc.Pending):
                    self.index.rows(self.j, self.d)
            finally:
                writer.stdin.close()
                try:
                    writer.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    writer.kill()
                    writer.wait()
                    raise
            self.assertEqual(writer.returncode, 0)
        with closing(sqlite3.connect(self.db,timeout=0)) as writer, writer:
            writer.execute('DELETE FROM gis_info_table WHERE image_index=2')
        with self.assertRaises(pc.Pending):
            self.index.rows(self.j,self.d)
        self.assertEqual(self.j.read_bytes(),self.orig)

    def test_rejects_stale_index_and_mismatched_actual_preview(self):
        with closing(sqlite3.connect(self.db)) as c, c:
            c.execute('UPDATE image_info_table SET scr_offset=scr_offset+1 WHERE ID=1')
        with self.assertRaisesRegex(ValueError,'stock JPG index is stale'):
            self.prepared()
        with closing(sqlite3.connect(self.db)) as c, c:
            c.execute('UPDATE image_info_table SET scr_offset=scr_offset-1 WHERE ID=1')
        self.scr.write_bytes(self.preview[:-1]+b'!')
        with self.assertRaisesRegex(ValueError,'stock .SCR differs'):
            self.prepared()

    def test_guard_rejection_cleans_staging_without_replacement(self):
        exp = self.prepared()
        def refuse():
            raise pc.Pending('test event queue changed')
        with self.assertRaises(pc.Pending):
            exp.apply(refuse)
        self.assertEqual(self.j.read_bytes(),self.orig)
        self.assertFalse(list(self.j.parent.glob('.magiclapse-preview-*')))

    def test_dng_change_after_prepare_prevents_rename(self):
        exp = self.prepared()
        with self.d.open('ab') as f:
            f.write(b'\0')
        with self.assertRaisesRegex(ValueError,'pair changed'):
            exp.apply(lambda: None)
        self.assertEqual(self.j.read_bytes(),self.orig)


    def test_deselection_at_final_gate_keeps_original_and_removes_staging(self):
        exp = self.prepared()
        path = self.root/'selected'
        with raw_owner(path) as owner, closing(pc.open_raw_gate(path)) as reader:
            def guard():
                pc.require_raw_gate(reader)
                fcntl.flock(owner, fcntl.LOCK_UN)
            with (patch.object(pc, 'RAW_GATE', path), self.assertRaises(pc.MediaUnavailable)):
                exp.apply(guard, lambda: pc.require_raw_gate(reader))
        self.assertEqual(self.j.read_bytes(), self.orig)
        self.assertFalse(list(self.j.parent.glob('.magiclapse-preview-*')))

    @unittest.skipUnless(sys.platform == 'linux', 'requires real Linux inotify')
    def test_raw_only_rearms_after_off_and_never_backfills(self):
        gate = self.root/'run/raw-format/selected'
        marker = self.root/'install-opt-in'
        mountinfo = self.root/'mountinfo'
        marker.touch()
        mountinfo.touch()
        events = Queue()

        def snapshot(number):
            j = self.j.with_name(f'DJI_20261125160000_{number}_D_A00.JPG')
            d = j.with_suffix('.DNG')
            self.scr.with_name(j.with_suffix('.SCR').name).write_bytes(self.preview)
            self.thm.with_name(j.with_suffix('.THM').name).write_bytes(self.thumb)
            with closing(sqlite3.connect(self.db)) as conn, conn:
                base = number * 2
                conn.executemany('INSERT INTO gis_info_table VALUES (?,?,?,0,?,1)',
                                 [(str(j), number, number, base), (str(d), number, number, base+1)])
                conn.executemany('INSERT INTO image_info_table SELECT ?,thm_offset,thm_size,scr_offset,scr_size '
                                 'FROM image_info_table WHERE ID=?', [(base, 1), (base+1, 2)])
            return j, d

        def ready(event):
            # Any unexpected compaction makes the sequence fail; do not filter events.
            self.assertEqual(events.get(timeout=5)[0], event)

        stock, pending, authorized = map(snapshot, (422, 423, 424))
        with (patch.object(pc, 'RAW_GATE', gate), patch.object(pc, 'OPT_IN', marker),
              patch.object(pc, 'MOUNTINFO', mountinfo),
              patch.object(pc, 'mount_id', return_value=('test', 'device', self.root.stat().st_dev)),
              patch.object(pc, 'emit', side_effect=lambda event, **kw: events.put((event,kw))),
              ThreadPoolExecutor(max_workers=1) as workers):
            job = workers.submit(pc.watch_media, self.root, apply=True, seconds=12, once=True)
            ready('waiting_raw')
            stock[0].write_bytes(self.orig)
            sample_dng(stock[1], self.preview, (7296,5472), (960,720))
            with raw_owner(gate) as first:
                ready('armed')
                pending[0].write_bytes(self.orig)
                gate.unlink()
                fcntl.flock(first, fcntl.LOCK_UN)
                ready('disarmed')
            ready('waiting_raw')
            sample_dng(pending[1], self.preview, (7296,5472), (960,720))
            with raw_owner(gate):
                ready('armed')
                dng_stamp = sample_dng(authorized[1], self.preview, (7296,5472), (960,720))
                self.assertEqual(dng_stamp, 4096)
                original_dng = pc.current_version(authorized[1])
                authorized[0].write_bytes(self.orig)
                event, details = events.get(timeout=5)
                self.assertEqual((event, details['path']), ('compacted', str(authorized[0])))
                self.assertTrue(job.result(timeout=5))
        self.assertEqual(pc.current_version(authorized[1]), original_dng)
        self.assertLess(authorized[0].stat().st_size, len(self.orig))
        for j in (self.j, stock[0], pending[0]):
            self.assertEqual(j.read_bytes(), self.orig)


def raw_owner(path):
    stage = path.with_name('.selection-fixture')
    fd = os.open(stage, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
    f = os.fdopen(fd, 'wb')
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        os.replace(stage, path)
        return f
    except BaseException:
        f.close()
        raise


class RawGateTest(unittest.TestCase):
    def test_requires_live_lock_and_same_generation(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'selected'
            self.assertIsNone(pc.open_raw_gate(path))
            with raw_owner(path), closing(pc.open_raw_gate(path)) as first:
                self.assertTrue(pc.raw_gate_held(first, path))
                with raw_owner(path), closing(pc.open_raw_gate(path)) as replacement:
                    self.assertFalse(pc.raw_gate_held(first, path))
                    self.assertTrue(pc.raw_gate_held(replacement, path))
                self.assertIsNone(pc.open_raw_gate(path))  # GUI exited; stale marker remains.


class PairQueueTest(unittest.TestCase):
    def test_new_pair_each_closed_only_and_reopen_invalidates(self):
        jpg = Path('/volume/DCIM/DJI_001')/(STEM+'.JPG')
        dng = jpg.with_suffix('.DNG')
        q = pc.PairQueue()
        q.event(jpg,pc.CLOSE,1,0)
        q.event(dng,pc.CLOSE,2,0)
        self.assertIsNone(q.closed(jpg))
        for p in (jpg,dng):
            q.event(p,pc.CREATE,None,1)
            q.event(p,pc.CLOSE,1,1.5)
        self.assertEqual([p for p,_ in q.due(2)],[jpg])
        q.event(dng,pc.MODIFY,None,2)
        self.assertIsNone(q.closed(jpg))
        q.event(dng,pc.CLOSE,2,3)
        self.assertIsNotNone(q.closed(jpg))
        q.event(jpg,pc.DELETE,None,3)
        self.assertIsNone(q.closed(jpg))
        q.event(jpg,pc.CREATE,None,3)
        self.assertNotIn(jpg,q.waiting)

    def test_pairs_by_full_stem_not_camera_filename_pattern(self):
        folder = Path('/volume/DCIM/DJI_001')
        for stem in (STEM, 'other photo'):
            with self.subTest(stem=stem):
                first, second = (folder/(stem+s+'.JPG') for s in ('_001', '_002'))
                q = pc.PairQueue()
                q.event(first, pc.CREATE|pc.CLOSE, 1, 0)
                q.event(second.with_suffix('.DNG'), pc.CREATE|pc.CLOSE, 2, 0)
                self.assertFalse(list(q.due(1)))
                q.event(first.with_suffix('.DNG'), pc.CREATE|pc.CLOSE, 3, 1)
                self.assertEqual([p for p,_ in q.due(2)], [first])
                q.event(second, pc.CREATE|pc.CLOSE, 4, 2)
                self.assertEqual([p for p,_ in q.due(3)], [first, second])

    def test_historical_pair_never_retried(self):
        jpg = Path('/volume/DCIM/DJI_001')/(STEM+'.JPG')
        q = pc.PairQueue()
        q.protected.add(jpg)
        q.event(jpg,pc.CREATE|pc.CLOSE,1,0)
        self.assertNotIn(jpg,q.waiting)


class MediaEventTest(unittest.TestCase):
    def test_mountinfo_is_only_registered_for_priority_events(self):
        watch = type('WatchStub', (), {'fd': 11})()
        with patch.object(pc.select, 'select', return_value=([], [], [10])) as select_:
            self.assertFalse(pc.wait_events(10, watch, None))
            select_.assert_called_once_with([11], [], [10], None)

    def test_waits_for_volume_and_layout_then_rearms_without_carrying_pairs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            media = root/'volume'
            media.mkdir()
            mountinfo = root/'mountinfo'
            mountinfo.touch()
            dcim, misc = media/'DCIM', media/'MISC'
            dcf = dcim/'DJI_001'
            jpg = dcf/(STEM+'.JPG')
            dng = jpg.with_suffix('.DNG')
            traces, watches, queues = [], [], []
            clock = 0

            class FakeWatch:
                def __init__(self):
                    self.paths, self.events = {}, []
                    watches.append(self)

                def add(self, path):
                    self.paths[len(self.paths)] = path

                def read(self):
                    events, self.events = self.events, []
                    return iter(events)

                def close(self):
                    traces.append('closed')

            def mounted(ident):
                mountinfo.write_text(f'{ident} 48 8:13 / {media} rw - exfat /dev/sda13 rw')

            def make_queue():
                queue = queue_type()
                queues.append(queue)
                return queue

            def wait(changes, watch, delay):
                nonlocal clock
                fds.add(changes.fileno())
                step = len(waits)
                waits.append((watch, delay))
                if step == 0:  # first mount, but the empty volume has no stock layout
                    self.assertIsNone(watch)
                    mounted(203)
                elif step == 1:
                    self.assertEqual(list(watch.paths.values()), [media])
                    dcf.mkdir(parents=True)
                    misc.mkdir()
                    watch.events = [(media, 'DCIM', pc.CREATE | pc.ISDIR)]
                    return True
                elif step == 2:
                    self.assertEqual(list(watch.paths.values()), [media, dcim, dcf])
                    jpg.touch()
                    watch.events = [(dcf, jpg.name, pc.CREATE | pc.CLOSE)]
                    return True
                elif step == 3:
                    self.assertEqual(delay, 0.25)  # a pair is pending, not an idle mount poll
                    self.assertIn(jpg, queues[0].waiting)
                    mountinfo.write_text('')
                    watch.events = [(dcf, dng.name, pc.CREATE | pc.CLOSE)]
                    return True  # mount loss takes priority over concurrent file events
                elif step == 4:
                    self.assertIsNone(watch)
                    self.assertEqual(traces[-2:], ['disarmed', 'waiting_mount'])
                    self.assertFalse(any(label == 'eligible' for label in traces))
                    mounted(204)
                elif step == 5:
                    self.assertIsNot(watch, watches[0])
                    self.assertNotIn(jpg, queues[1].waiting)
                    self.assertIn(jpg, queues[1].protected)  # old file is never backfilled
                    self.assertEqual(delay, 10)  # the audit deadline, not a periodic timer
                    clock = 10
                else:
                    self.fail('unexpected additional wait')
                return False

            queue_type, waits, fds = pc.PairQueue, [], set()
            with (patch.object(pc, 'MOUNTINFO', mountinfo), patch.object(pc, 'Watch', FakeWatch),
                  patch.object(pc, 'Index') as index, patch.object(pc, 'PairQueue', make_queue),
                  patch.object(pc, 'emit', side_effect=lambda event, **_: traces.append(event)),
                  patch.object(pc, 'wait_events', wait), patch.object(pc.time, 'monotonic', lambda: clock)):
                self.assertFalse(pc.watch_media(media, seconds=10))
                index.return_value.rows.assert_not_called()
            self.assertEqual(len(fds), 1)
            self.assertEqual(traces, ['waiting_mount', 'waiting_layout', 'armed', 'closed',
                                      'disarmed', 'waiting_mount', 'armed', 'closed'])

    def test_wrong_filesystem_and_readonly_media_are_not_retryable(self):
        with tempfile.TemporaryDirectory() as tmp:
            mountinfo = Path(tmp)/'mountinfo'
            for opts, fs in (('rw', 'ext4'), ('ro', 'exfat')):
                with self.subTest(opts=opts, fs=fs):
                    mountinfo.write_text(f'203 48 8:13 / {pc.MEDIA} {opts} - {fs} /dev/sda13 {opts}')
                    with (patch.object(pc, 'device_check'), patch.object(pc, 'emit') as emit,
                          patch.object(sys, 'argv', ['preview_compactor.py', '--audit']),
                          patch.object(pc, 'MOUNTINFO', mountinfo), patch.object(pc, 'wait_events') as wait):
                        self.assertEqual(pc.main(), 78)
                        self.assertEqual(emit.call_args.args[0], 'refused')
                        wait.assert_not_called()


class InstallerGateTest(unittest.TestCase):
    def test_enable_confirmation_and_default_check_never_contact_device(self):
        install = Path(__file__).resolve().parents[1]/'deploy/preview-compaction.sh'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            adb = root/'adb'
            adb.write_text('#!/bin/sh\nprintf called > "$ADB_SPY"\nexit 69\n')
            adb.chmod(0o755)
            env = {**os.environ,'PATH': str(root)+os.pathsep+os.environ.get('PATH',''),
                   'ADB_SPY':str(root/'called')}
            for args in (['enable'],['enable','--wrong'],['enable','--accept-main-jpg-removal','extra']):
                r = subprocess.run(['bash',install,*args],env=env,capture_output=True)
                self.assertEqual(r.returncode,2)
                self.assertFalse((root/'called').exists())
            r = subprocess.run(['bash',install],env=env,capture_output=True)
            self.assertEqual(r.returncode,0,r.stderr)
            self.assertFalse((root/'called').exists())


if __name__ == '__main__':
    unittest.main()
