"""Archive test suite; fixture bytes are synthetic, never original payloads."""
import hashlib
import importlib.util
import os
import sys
from unittest import mock
from types import SimpleNamespace
from pathlib import Path
import tempfile
import subprocess
import unittest
import zipfile


def digest(path):
    with path.open('rb') as stream:
        h = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


EVIDENCE = []


class ArchiveTest(unittest.TestCase):
    def archiveFixtureIsolation(self):
        # Test with actual independent directories and real small synthetic ZIPs.
        with tempfile.TemporaryDirectory(prefix='FAKE-archive-', dir=Path.cwd()) as tmp:
            root = Path(tmp)
            original = root / 'source' / 'FAKE.zip'
            original.parent.mkdir()
            with zipfile.ZipFile(original, 'w') as archive:
                archive.writestr('FAKE.txt', 'non-measured fixture')
            sentinel = root / 'outside-sentinel'
            sentinel.write_bytes(b'FAKE sentinel')
            before = digest(original), digest(sentinel)
            fixture = root / 'fake' / original.name
            fixture.parent.mkdir()
            fixture.write_bytes(original.read_bytes())
            self.assertEqual(digest(fixture), before[0])
            with zipfile.ZipFile(fixture, 'a') as archive:
                archive.writestr('another.txt', 'FAKE isolated edit')
            self.assertNotEqual(digest(fixture), before[0])
            self.assertEqual((digest(original), digest(sentinel)), before)
        # CTest must allocate a distinct working root, not share the build cwd.
        self.assertEqual(Path.cwd().name, 'phase2-archive-fixtures')
        real_root = Path(os.environ['GPU_PHASE2_REAL_ASSETS'])
        fake_root = Path(os.environ['GPU_PHASE2_FAKE_ASSETS'])
        expected = os.environ['GPU_PHASE2_ASSET_SHA256']
        self.assertRegex(expected, r'^[0-9a-f]{64}$')
        self.assertNotEqual(real_root.resolve(), fake_root.resolve())
        self.assertEqual(real_root.parent, fake_root.parent)
        source = Path(os.environ['GPU_DRIVER_ASSET'])
        self.assertTrue(source.is_absolute())
        self.assertEqual(source.name, self.target)
        before = digest(source)
        self.assertEqual(before, expected)
        copies = [real_root / bundle / 'kylin' / source.name for bundle in ('default', '中文 空格')]
        for copy in copies:
            self.assertFalse(copy.is_symlink())
            self.assertEqual(digest(copy), expected)
            self.assertFalse(os.path.samefile(source, copy))
        self.assertFalse(os.path.samefile(*copies))
        self.assertEqual(list((real_root / 'no-package').iterdir()), [])
        with tempfile.TemporaryDirectory(prefix='FAKE-isolation-', dir=fake_root) as tmp:
            marker = Path(tmp) / source.name
            marker.write_bytes(b'FAKE-not-a-real-package')
            self.assertNotEqual(digest(marker), expected)
            self.assertEqual([digest(copy) for copy in copies], [expected, expected])
            self.assertEqual(digest(source), before)


    def helper(self):
        path = Path(__file__).resolve().parents[1] / 'src/backend/driver/preflight.py'
        # Absence is a behavioral RED: no snapshot API can return the required facts.
        if not path.is_file():
            return None
        spec = importlib.util.spec_from_file_location('preflight', path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def setUp(self):
        self.target = 'JM9_1.7.4-driver-kos-desktop-release-x86_64.zip'
        self.system = ('kylin', 'V10', 'x86_64', 'amd64')
        self.helper_module = self.helper()

    def capture(self, root, parent, system=None):
        if self.helper_module is None:
            return {'code': 'noSnapshotAPI'}
        return self.helper_module.inspect_resource(str(root), str(parent), system or self.system)

    def real_bundle(self, name):
        root = Path(os.environ['GPU_PHASE2_REAL_ASSETS']) / name
        path = root / 'kylin' / self.target
        before = path.stat()
        parent = Path('/run/user') / str(os.getuid())
        result = self.capture(root, parent)
        self.assertEqual(result.get('code'), 'notChecked')
        self.assertEqual(result['resource'], {'path': str(path), 'size': before.st_size,
                         'sha256': digest(path), 'fileIdentity': [str(x) for x in
                         (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns, before.st_ctime_ns)]})
        self.assertEqual(result['resource']['sha256'], os.environ['GPU_PHASE2_ASSET_SHA256'])
        self.assertEqual(result['match'], 'matched')
        self.assertEqual(result['zip'], 'notChecked')
        EVIDENCE.append(('REAL_SNAPSHOT_ORACLE', result['resource']))

    def uniqueBundleRealLayout(self):
        self.real_bundle('default')

    def bundleRootUnicodeOutsideCwd(self):
        self.assertNotIn('中文 空格', str(Path.cwd()))
        self.real_bundle('中文 空格')

    def fixture(self):
        tmp = tempfile.TemporaryDirectory(prefix='FAKE-snapshot-', dir='/run/user/%d' % os.getuid())
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        bundle, parent = root/'bundle', root/'writes'
        (bundle/'kylin').mkdir(parents=True)
        parent.mkdir(mode=0o700)
        sentinel = root/'outside'
        sentinel.write_bytes(b'FAKE sentinel')
        path = bundle/'kylin'/self.target
        path.write_bytes(b'FAKE' * 35000)
        self.addCleanup(lambda: self.assertEqual(sentinel.read_bytes(), b'FAKE sentinel'))
        self.addCleanup(lambda: self.assertEqual(list(parent.iterdir()), []))
        EVIDENCE.append(('FAKE_SNAPSHOT_INPUT', path.stat().st_size, digest(path)))
        return bundle, parent, path

    def missingDuplicateWrongPlatform(self):
        bundle, parent, path = self.fixture()
        for name in ('JM9_1.7.4-driver-kos-desktop-release-aarch64.zip', 'JM9_1.7.4-driver-kos-desktop-release-loongarch64.zip'):
            (path.parent/name).write_bytes(b'FAKE other')
        (bundle/'uos').mkdir()
        for arch in ('x86_64', 'aarch64', 'loongarch64'):
            (bundle/'uos'/self.target.replace('x86_64', arch)).write_bytes(b'FAKE other')
        self.assertEqual(self.capture(bundle, parent)['code'], 'notChecked')
        for name in (path.stem+'-copy.zip', path.stem+' (1).ZIP', path.name.upper()):
            variant = path.parent/name
            variant.write_bytes(b'FAKE duplicate')
            self.assertEqual(self.capture(bundle, parent)['code'], 'resource')
            variant.unlink()
        path.rename(path.with_name(path.stem+'-copy.zip'))
        self.assertEqual(self.capture(bundle, parent)['code'], 'resource')
        self.assertEqual(self.capture(bundle/'nonexistent', parent, ('uos','20','x86_64','amd64'))['code'], 'platform')

    def bundleNonRegularAndSwap(self):
        bundle, parent, path = self.fixture()
        path.unlink()
        os.mkfifo(path)
        self.assertEqual(self.capture(bundle, parent)['code'], 'resource')
        path.unlink()
        path.symlink_to(bundle.parent/'outside')
        self.assertEqual(self.capture(bundle, parent)['code'], 'resource')
        path.unlink()
        path.write_bytes(b'FAKE' * 35000)
        link = bundle.parent/'link'
        link.symlink_to(bundle, target_is_directory=True)
        self.assertEqual(self.capture(link, parent)['code'], 'resource')
        h = self.helper_module
        real_write = os.write
        def swap(fd, data):
            changed = path.with_suffix('.old')
            if not changed.exists():
                path.rename(changed)
                path.write_bytes(b'FAKE' * 35000)
            return real_write(fd, data)
        with mock.patch.object(h.os, 'write', side_effect=swap):
            self.assertEqual(self.capture(bundle, parent)['code'], 'changed')

    def finalCandidateMutation(self):
        h = self.helper_module
        for mode in ('duplicate', 'source', 'directory'):
            with self.subTest(mode=mode):
                bundle, parent, path = self.fixture()
                candidate = h.candidate
                calls = []
                def mutate(fd):
                    name = candidate(fd)
                    calls.append(name)
                    if len(calls) == 2:
                        # Change the real tree after enumeration has selected its result.
                        if mode == 'duplicate':
                            (path.parent/(path.stem+'-copy.zip')).write_bytes(b'FAKE duplicate')
                        elif mode == 'source':
                            with path.open('r+b') as stream: stream.write(b'EDIT')
                        else:
                            (bundle/'unrelated').mkdir()
                    return name
                with mock.patch.object(h, 'candidate', side_effect=mutate):
                    result = self.capture(bundle, parent)
                self.assertEqual(len(calls), 2)
                self.assertEqual(result['code'], 'changed')
                self.assertIsNone(result['resource'])

    def snapshotHasNoDeletableName(self):
        _, parent, _ = self.fixture()
        h = self.helper_module
        with h.directory(str(parent)) as dest, h.snapshot_directory(dest, 16) as (fd, check):
            check(16, 1)
            self.assertEqual(os.write(fd, b'FAKE'), 4)
            links = os.fstat(fd).st_nlink
            entries = list(parent.iterdir())
        self.assertEqual(links, 0, 'snapshot must not have a replaceable cleanup name')
        self.assertEqual(entries, [])

    def space_fixture(self, mode):
        bundle, parent, path = self.fixture()
        if not self.helper_module:
            self.fail('No snapshot API rejects '+mode+' before publishing a result')
        h = self.helper_module
        original = os.fstatvfs
        size = path.stat().st_size
        writes = []
        mkdirs = []
        real_mkdir, real_write = os.mkdir, os.write
        def mkdir(*args, **kwargs):
            mkdirs.append(args[0]); return real_mkdir(*args, **kwargs)
        def write(fd, data):
            writes.append(len(data))
            if mode == 'short': return real_write(fd, data[:-1])
            if mode == 'cancel': raise InterruptedError('cancel')
            return real_write(fd, data)
        def space(fd):
            if mode == 'unknown': raise OSError('FAKE statvfs failure')
            limit = size + h.MARGIN + h.TEMP_PEAK
            if mode == 'low': limit -= 1
            if mode == 'plus': limit += 1
            if mode == 'overflow': limit = 1 << 63
            if mode == 'drop' and writes: limit = 0
            return SimpleNamespace(f_frsize=1, f_bavail=limit, f_favail=0 if mode=='inode' else 16,
                                   f_flag=original(fd).f_flag)
        with mock.patch.object(h.os,'fstatvfs',side_effect=space), mock.patch.object(h.os,'mkdir',side_effect=mkdir), mock.patch.object(h.os,'write',side_effect=write):
            result = self.capture(bundle, parent)
        EVIDENCE.append(('FAKE_SPACE', mode, result['code'], 'mkdir', len(mkdirs), 'writes', writes))
        if mode in ('low','inode','unknown','overflow'):
            self.assertEqual(mkdirs, [])
            self.assertEqual(writes, [])
        if mode in ('short','drop','cancel'):
            self.assertEqual(len(writes), 1)
        if mode in ('exact','plus'):
            self.assertEqual(result['code'], 'notChecked')
        else:
            self.assertEqual(result['code'], 'cancelled' if mode=='cancel' else 'space')
            self.assertIsNone(result.get('resource'))

    def snapshotSpaceInsufficient(self):
        for mode in ('low','inode','exact','plus','overflow'):
            with self.subTest(mode=mode): self.space_fixture(mode)

    def snapshotSpaceQueryFailed(self):
        self.space_fixture('unknown')

    def snapshotShortWrite(self):
        self.space_fixture('short')

    def snapshotSpaceDropCleanup(self):
        self.space_fixture('drop')
        self.space_fixture('cancel')


    def preview(self, root, parent):
        script = (Path(__file__).resolve().parents[1] / 'install.sh').read_text(encoding='utf-8')
        return self.helper_module.inspect_resource(str(root), str(parent), self.system, script=script)

    def allRealEntriesLegacyNames(self):
        path = Path(os.environ['GPU_PHASE2_REAL_ASSETS']) / 'default' / 'kylin' / self.target
        before = digest(path)
        with zipfile.ZipFile(path) as archive:
            self.assertEqual(len(archive.infolist()), 5)
            self.assertIsNone(archive.testzip())
        self.assertEqual(before, os.environ['GPU_PHASE2_ASSET_SHA256'])
        with tempfile.TemporaryDirectory(dir='/run/user/%d' % os.getuid()) as tmp:
            result = self.preview(path.parent.parent, tmp)
            self.assertEqual(list(Path(tmp).iterdir()), [])
        self.assertEqual(result['code'], 'notChecked', result)
        self.assertEqual(result['zip'], 'checked')
        self.assertEqual(result['resource']['sha256'], before)
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual(digest(path), before)

    def zipReadOnlyContract(self):
        bundle, parent, path = self.fixture()
        h = self.helper_module
        # 固定发布内容之外，即使是可正常解压的普通 ZIP，也必须在原生解析前拒绝。
        def reject():
            before = digest(path)
            with mock.patch.object(h, 'native_read') as native:
                result = self.preview(bundle, parent)
                native.assert_not_called()
            self.assertEqual((result['code'], result['zip'], result['status']), ('zip', 'rejected', 'blocked'))
            self.assertIsNone(result['resource'])
            self.assertEqual(result['rows'], [])
            self.assertEqual(digest(path), before)
        reject()
        for entries in ((('FAKE.pdf', b'FAKE PDF'), ('FAKE.deb', b'FAKE DEB')),
                        (('first/FAKE.pdf', b'first'), ('second/FAKE.pdf', b'second'))):
            with zipfile.ZipFile(path, 'w', zipfile.ZIP_STORED) as archive:
                for name, content in entries:
                    archive.writestr(name, content)
            reject()
        # 同尺寸的发布包替代内容同样不能进入解压或 DEB 解析。
        with path.open('wb') as stream:
            stream.truncate(7188231)
        reject()

    def nativeDebMetadataAndExactSet(self):
        root = Path(os.environ['GPU_PHASE2_REAL_ASSETS']) / 'default'
        path = root / 'kylin' / self.target
        before = digest(path)
        with tempfile.TemporaryDirectory(dir='/run/user/%d' % os.getuid()) as tmp:
            result = self.preview(root, tmp)
            self.assertEqual(list(Path(tmp).iterdir()), [])
        self.assertEqual(result['code'], 'notChecked', result)
        self.assertEqual(result['deb'], 'checked')
        self.assertEqual(result['zip'], 'checked')
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual({r['name'] for r in result['rows']}, {'mwv207-dev', 'mwv207-dkms', 'mwv207-vaapi'})
        self.assertEqual(len(result['rows']), 3)
        with zipfile.ZipFile(path) as archive, tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
            expected = {}
            for index, item in enumerate(i for i in archive.infolist() if i.filename.endswith('.deb')):
                data = archive.read(item)
                package = Path(tmp) / ('oracle-%d.deb' % index)
                package.write_bytes(data)
                fields = [subprocess.check_output(['/usr/bin/dpkg-deb', '-f', str(package), field], timeout=10,
                                                  text=True).strip()
                          for field in ('Package', 'Version', 'Architecture', 'Installed-Size')]
                expected[fields[0]] = (fields[1], fields[2], int(fields[3]), len(data), hashlib.sha256(data).hexdigest())
        self.assertEqual({r['name']: (r['target'], r['architecture'], r['installedSize'], r['size'], r['sha256'])
                          for r in result['rows']}, expected)
        self.assertEqual(digest(path), before)
        rows = result['rows']
        self.assertEqual(len(rows), 3)
        for row in rows:
            self.assertIn(row['action'], ('install', 'upgrade', 'unchanged', 'repair', 'reinstall', 'downgrade', 'conflict'))
            self.assertNotEqual(row['state'], 'unknown')
            self.assertLessEqual(row['dataSize'], 128*1024*1024)
        self.assertLessEqual(sum(row['dataSize'] for row in rows), 256*1024*1024)
        EVIDENCE.append(('REAL_COMPONENT_PLAN', rows))

    def partialRowsBlocked(self):
        root = Path(os.environ['GPU_PHASE2_REAL_ASSETS']) / 'default'
        path = root / 'kylin' / self.target
        before = digest(path)
        h = self.helper_module
        # 以真实一次预览的完整行作为传输样本，仅模拟后续原生读取失败。
        native = h.native_read
        def read(argv, limit, timeout=10, descriptors=()):
            rc, output, errors = native(argv, limit, timeout, descriptors)
            self.assertIn(rc, (0, 1, 21))
            checked = output.splitlines(keepends=True)
            self.assertEqual(checked[0], b'GPU_GUI_ZIP_CHECKED_V1\n')
            self.assertTrue(checked[1].startswith(b'GPU_GUI_ROW_V1\t'))
            return 1, b''.join(checked[:2]), errors
        with tempfile.TemporaryDirectory(dir='/run/user/%d' % os.getuid()) as tmp:
            with mock.patch.object(h, 'native_read', side_effect=read):
                result = self.preview(root, tmp)
            self.assertEqual(list(Path(tmp).iterdir()), [])
        self.assertEqual((result['match'], result['zip'], result['deb'], result['status']),
                         ('matched', 'checked', 'rejected', 'blocked'))
        self.assertEqual(result['code'], 'deb')
        self.assertEqual(len(result['rows']), 1)
        self.assertEqual(result['rows'][0]['name'], 'mwv207-dev')
        self.assertEqual(result['preview'], '')
        self.assertEqual(result['resource']['sha256'], before)
        self.assertEqual(digest(path), before)

    def stagedPackagesOwnership(self):
        _, parent, _ = self.fixture()
        h = self.helper_module
        with h.directory(str(parent)) as fd:
            with h.staged_packages(fd) as staged:
                self.assertEqual(len(staged), 3)
                for name, item in zip(h.RELEASE_FILES, staged):
                    os.write(item, b'FAKE partial DEB')
                    self.assertTrue(os.path.samefile(parent/name, '/proc/self/fd/%d' % item))
            self.assertEqual(list(parent.iterdir()), [])
            # 已存在文件不属于本轮，不能覆盖或按固定名称清理。
            existing = parent/h.RELEASE_FILES[1]
            existing.write_bytes(b'FAKE existing')
            with self.assertRaises(FileExistsError):
                with h.staged_packages(fd):
                    self.fail('unexpected staging')
            self.assertEqual(list(parent.iterdir()), [existing])
            self.assertEqual(existing.read_bytes(), b'FAKE existing')
            existing.unlink()


def load_tests(loader, tests, pattern):
    cases = ('archiveFixtureIsolation', 'uniqueBundleRealLayout', 'bundleRootUnicodeOutsideCwd',
             'missingDuplicateWrongPlatform', 'bundleNonRegularAndSwap', 'snapshotSpaceInsufficient',
             'snapshotSpaceQueryFailed', 'snapshotShortWrite', 'snapshotSpaceDropCleanup',
             'finalCandidateMutation', 'snapshotHasNoDeletableName', 'allRealEntriesLegacyNames', 'zipReadOnlyContract', 'nativeDebMetadataAndExactSet',
             'partialRowsBlocked', 'stagedPackagesOwnership')
    return unittest.TestSuite(ArchiveTest(name) for name in cases)


if __name__ == '__main__':
    run = unittest.main(testRunner=unittest.TextTestRunner(stream=sys.stdout, verbosity=2), exit=False)
    sys.stdout.flush()
    for record in EVIDENCE:
        print(*record, flush=True)
    raise SystemExit(not run.result.wasSuccessful())
