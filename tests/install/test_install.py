#!/usr/bin/env python3
"""The parts of tools/install.py that need no board: python3 tests/install/test_install.py"""
import argparse, binascii, hashlib, io, os, signal, struct, sys, tempfile, unittest, uuid, zipfile
import urllib.error
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools'))
import install

TAG = 'unoq-20270101-000000-abcdef0'


def release():
    f = io.BytesIO()
    with zipfile.ZipFile(f, 'w') as z:
        for n in ('efiboot.efi', 'base.tgz', 'buildid.txt'):
            z.writestr(n, 'base-abcdef0-1')
    return f.getvalue()


class Download(unittest.TestCase):
    def get(self, sumfile, api=None):
        data = release()

        def fetch(url, timeout=30):
            if url.endswith('.zip.sha256'):
                if sumfile is None:
                    raise urllib.error.HTTPError(url, 404, 'no', {}, None)
                return io.BytesIO(sumfile)
            r = io.BytesIO(data)
            r.headers = {'Content-Length': str(len(data))}
            return r
        with tempfile.TemporaryDirectory() as t, mock.patch.object(install, 'fetch', fetch), \
                mock.patch.object(install, 'api', lambda p: api):
            return install.download(TAG, t)['id']

    def test_right(self):
        h = hashlib.sha256(release()).hexdigest()
        self.assertEqual(self.get(('%s  %s.zip\n' % (h, TAG)).encode()), 'base-abcdef0-1')

    def test_wrong(self):
        with self.assertRaisesRegex(install.Stop, 'damaged'):
            self.get(b'0' * 64 + b'  x\n')

    def test_from_api(self):
        h = hashlib.sha256(release()).hexdigest()
        a = {'assets': [{'name': TAG + '.zip', 'digest': 'sha256:' + h}]}
        self.assertEqual(self.get(None, a), 'base-abcdef0-1')

    def test_none_stops(self):
        for a in (None, {'assets': [{'name': TAG + '.zip', 'digest': None}]}):
            with self.assertRaisesRegex(install.Stop, 'no checksum'):
                self.get(None, a)


class Table(unittest.TestCase):
    """The partition table, and its copy when the main one is half-written"""
    SECS = 4096

    def setUp(self):
        ents = bytearray(72 * 128)
        for i, name, a, z in ((67, 'efi', 100, 199), (68, 'rootfs', 200, 299),
                              (69, 'userdata', 300, 399)):
            ents[(i - 1) * 128:i * 128] = struct.pack(
                '<16s16sQQQ72s', install.LINUX_GUIDS[0], uuid.uuid4().bytes, a, z, 0,
                name.encode('utf-16le'))
        self.disk = bytearray(self.SECS * 512)
        for me, other, lba in ((1, self.SECS - 1, 2), (self.SECS - 1, 1, self.SECS - 19)):
            h = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, me,
                          other, 34, self.SECS - 34, b'x' * 16, lba, 72, 128,
                          binascii.crc32(ents)))
            struct.pack_into('<I', h, 16, binascii.crc32(h))
            self.disk[me * 512:me * 512 + 92] = h
            self.disk[lba * 512:lba * 512 + len(ents)] = ents

    def read(self):
        with mock.patch.object(install, 'sectors', lambda b, lba, n:
                               bytes(self.disk[lba * 512:(lba + n) * 512])), \
                mock.patch.object(install, 'disk_size', lambda b: self.SECS):
            return install.read_gpt(None)

    def test_cut_at_every_write(self):
        g = self.read()
        g.settype(68, install.OPENBSD_GUID)
        g.merge(68, 69)
        for i, (lba, data) in enumerate(g.images()):
            self.disk[lba * 512:lba * 512 + len(data)] = data
            now = self.read()
            # the main one counts until it is damaged; then the copy is the new one
            self.assertEqual(install.is_stock(now), i < 2)
            self.assertEqual(now.part(67)[1:3], (100, 100))
            self.assertEqual(now.part(68)[2], 100 if i < 2 else 200)
            self.assertEqual(now.images(), g.images() if i >= 2 else now.images())

    def test_both_damaged(self):
        self.disk[520] ^= 1
        self.disk[(self.SECS - 1) * 512 + 20] ^= 1
        with self.assertRaises(install.Stop):
            self.read()


class Backups(unittest.TestCase):
    def test_keep(self):
        with tempfile.TemporaryDirectory() as t:
            for d, done in (('20270101-000000-files', 1), ('20270102-000000-files', 1),
                            ('20270103-000000-files', 0), ('20270104-000000-files', 1),
                            ('20200101-000000-emmc', 1), ('mine-files', 1)):
                os.mkdir(os.path.join(t, d))
                if done:
                    open(os.path.join(t, d, 'RESTORE.txt'), 'w').close()
            install.tidy_backups(argparse.Namespace(backup=t, keep=None))
            self.assertEqual(len(os.listdir(t)), 6)
            install.tidy_backups(argparse.Namespace(backup=t, keep=2))
            self.assertEqual(sorted(os.listdir(t)), [
                '20200101-000000-emmc', '20270102-000000-files', '20270103-000000-files',
                '20270104-000000-files', 'mine-files'])


class CtrlC(unittest.TestCase):
    def test_waits(self):
        through = []
        with self.assertRaises(KeyboardInterrupt):
            with install.Critical():
                os.kill(os.getpid(), signal.SIGINT)
                through.append(1)
        self.assertEqual(through, [1])
        self.assertIs(signal.getsignal(signal.SIGINT), signal.default_int_handler)


if __name__ == '__main__':
    unittest.main()
