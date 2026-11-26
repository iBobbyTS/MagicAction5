#!/usr/bin/env python3
"""Focused tests use disposable synthetic JPEG/DNG/index files, no camera writes."""
from contextlib import closing
import ctypes.util
import os
from pathlib import Path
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
        with closing(sqlite3.connect(self.db,timeout=0)) as writer, writer:
            writer.execute('BEGIN EXCLUSIVE')
            with self.assertRaises(pc.Pending):
                self.index.rows(self.j,self.d)
            writer.rollback()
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


class MediaRetryTest(unittest.TestCase):
    def test_absent_mount_retries_and_next_attempt_arms(self):
        with tempfile.TemporaryDirectory() as tmp:
            media = Path(tmp)
            dcim = media/'DCIM'
            dcf = dcim/'DJI_001'
            dcf.mkdir(parents=True)
            (media/'MISC').mkdir()
            opt_in = media/'opt-in'
            opt_in.touch()
            mounted = f'203 48 8:13 / {media} rw - exfat /dev/sda13 rw'
            with (patch.object(pc, 'MEDIA', media), patch.object(pc, 'OPT_IN', opt_in),
                  patch.object(sys, 'argv', ['preview_compactor.py', '--apply', '--seconds', '1']),
                  patch.object(pc, 'device_check'), patch.object(pc, 'emit') as emit,
                  patch.object(Path, 'read_text', side_effect=['', mounted]),
                  patch.object(pc, 'Index'), patch.object(pc, 'Watch') as watch):
                self.assertEqual(pc.main(), 75)
                emit.assert_called_once_with('retry', reason='internal exFAT volume not mounted')
                watch.assert_not_called()
                emit.reset_mock()
                watch.return_value.paths = {1: dcim, 2: dcf}
                with patch.object(pc.time, 'monotonic', side_effect=[0, 2]):
                    self.assertEqual(pc.main(), 0)
                emit.assert_called_once_with('armed', apply=True, volume=str(media), directories=1)
                self.assertEqual([call.args[0] for call in watch.return_value.add.call_args_list], [dcim, dcf])
                watch.return_value.close.assert_called_once()

    def test_wrong_filesystem_and_readonly_media_are_not_retryable(self):
        for opts, fs in (('rw', 'ext4'), ('ro', 'exfat')):
            with self.subTest(opts=opts, fs=fs):
                line = f'203 48 8:13 / {pc.MEDIA} {opts} - {fs} /dev/sda13 {opts}'
                with (patch.object(pc, 'device_check'), patch.object(pc, 'emit') as emit,
                      patch.object(sys, 'argv', ['preview_compactor.py', '--audit']),
                      patch.object(Path, 'read_text', return_value=line)):
                    self.assertEqual(pc.main(), 78)
                    self.assertEqual(emit.call_args.args[0], 'refused')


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
