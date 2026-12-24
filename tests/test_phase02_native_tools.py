"""Standalone Linux x86_64 FAKE regressions; ordinary user only.
Run directly from a checkout with /usr/bin/python3 -I -B. The runner copies
only the reviewed helpers and probe into a private temporary directory and
runs tests in a separate process (subreaper and signal handlers are local).
"""
import ctypes
import errno
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import signal
import stat
import subprocess
from types import SimpleNamespace
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

BASE = Path(__file__).resolve().parent
TOOLS = BASE if BASE.name.startswith('FAKE-native-tools-') else BASE.parent / 'tools'


def load(name):
    spec = importlib.util.spec_from_file_location(name, TOOLS/(name+'.py'))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


class Configuration(unittest.TestCase):
    def test_asset_path_is_explicit_and_keeps_release_name(self):
        m = load('phase02-assets')
        release = Path('FAKE 中文 空格').absolute() / m.RELEASE_NAME
        for value, error in (('', 'ASSET_PATH_REQUIRED'), (m.RELEASE_NAME, 'ASSET_PATH_REQUIRED'),
                             ((release.parent / '..' / release.name).as_posix(), 'ASSET_PATH_REQUIRED'),
                             (release.with_name('FAKE.zip').as_posix(), 'ASSET_NOT_APPROVED')):
            with self.subTest(value=value), patch.dict(os.environ, GPU_DRIVER_ASSET=value):
                with self.assertRaisesRegex(ValueError, error):
                    m.configured_source()
        with patch.dict(os.environ, GPU_DRIVER_ASSET=release.as_posix()):
            self.assertEqual(m.configured_source(), release)
            with patch.object(m, 'source_record', side_effect=FileNotFoundError) as probe, \
                    patch.object(m.signal, 'signal'), patch.object(m.signal, 'SIGHUP', 1, create=True), \
                    patch.object(sys, 'argv', ['', 'source', m.APPROVED]):
                with self.assertRaises(FileNotFoundError):
                    m.main()
                probe.assert_called_once_with(release, m.APPROVED)

    def test_desktop_config_and_same_uid_gate(self):
        uid = 2345
        m = load('phase02-baseline')
        with patch.object(m.os, 'getuid', return_value=uid, create=True), \
                patch.object(m.os, 'geteuid', return_value=uid, create=True), \
                patch.dict(os.environ, {}, clear=True):
            self.assertEqual(m.desktop_env(), {'DISPLAY': ':0', 'XAUTHORITY': m.HOME + '/.Xauthority',
                                              'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/run/user/2345/bus'})
            with patch.dict(os.environ, GPU_TEST_DISPLAY=':7.1', GPU_TEST_XAUTHORITY='/FAKE 中文/auth',
                            GPU_TEST_DBUS_ADDRESS='unix:path=/FAKE 中文/bus'):
                self.assertEqual(m.desktop_env(), {'DISPLAY': ':7.1', 'XAUTHORITY': '/FAKE 中文/auth',
                                                  'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/FAKE 中文/bus'})
            session = {'Display': ':7', 'User': str(uid), 'Remote': 'no', 'LockedHint': 'no'}
            self.assertTrue(m.desktop_session_matches([session], ':7.1'))
            self.assertFalse(m.desktop_session_matches([session], ':8'))
            self.assertFalse(m.desktop_session_matches([session, session], ':7'))
            self.assertFalse(m.desktop_session_matches([dict(session, LockedHint='yes')], ':7'))
            self.assertFalse(m.desktop_session_matches([dict(session, Remote='yes')], ':7'))
            with patch.object(m.os, 'geteuid', return_value=0, create=True):
                self.assertFalse(m.desktop_session_matches([session], ':7'))
            with patch.object(m.os, 'getuid', return_value=0, create=True), \
                    patch.object(m.os, 'geteuid', return_value=0, create=True):
                self.assertFalse(m.desktop_session_matches([dict(session, User='0')], ':7'))

    def test_desktop_requires_local_socket_owned_by_caller(self):
        m = load('phase02-baseline')
        xauth = Path('FAKE Xauthority').absolute().as_posix()
        env = {'DISPLAY': ':7', 'XAUTHORITY': xauth, 'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/FAKE 中文/bus'}
        with patch.object(m.os, 'access', return_value=True), \
                patch.object(m.os, 'getuid', return_value=2345, create=True), \
                patch.object(m.os, 'stat', return_value=SimpleNamespace(st_mode=stat.S_IFSOCK, st_uid=2345)) as probe:
            self.assertFalse(m.desktop_connection(dict(env, DISPLAY='remote:7')))
            self.assertFalse(m.desktop_connection(dict(env, DBUS_SESSION_BUS_ADDRESS=env['DBUS_SESSION_BUS_ADDRESS']+';autolaunch:')))
            probe.assert_not_called()
            self.assertTrue(m.desktop_connection(env))
            probe.assert_called_once_with('/FAKE 中文/bus')
            probe.return_value.st_uid = 2346
            self.assertFalse(m.desktop_connection(env))
            probe.return_value.st_uid = 2345
            probe.return_value.st_mode = stat.S_IFREG
            self.assertFalse(m.desktop_connection(env))

    def test_sdk_file_and_stdin_use_pinned_activation(self):
        with patch.dict(os.environ, GPU_QT_SDK_ROOT=str(Path('FAKE SDK').absolute())):
            m = load('phase02-baseline')
        activation = m.activation_path()
        data = activation.read_bytes()
        staged = Path('source/tools/activate-qt-sdk.sh')
        with patch.object(m, '__file__', '<stdin>'), patch.object(Path, 'exists', autospec=True, side_effect=lambda p: p == staged):
            self.assertEqual(m.activation_path(), staged)
        self.assertEqual(m.ENV['GPU_QT_SDK_ROOT'], m.SDK_ROOT)
        expected_lib = os.path.realpath(m.SDK_ROOT) + '/usr/lib/x86_64-linux-gnu'
        versions = '\n'.join(('QMake version 3.1', 'Using Qt version 5.12.12-kylin in ' + expected_lib,
                              '5.12.12', '5.12.12', '5.12.12', 'moc 5.12.12', 'rcc 5.12.12', 'uic 5.12.12',
                              '9.3.0', '9.3.0', 'cmake version 3.16.3', 'ctest version 3.16.3', 'GNU Make 4.2.1'))
        with patch.object(m, 'run', return_value=(0, versions, b'')):
            self.assertEqual(m.sdk()['versions'], versions.splitlines())
        with patch.object(m, 'run', return_value=(0, versions.replace(expected_lib, '/FAKE/other/lib'), b'')):
            self.assertEqual(m.sdk()['versions'], [])
        with patch.object(Path, 'read_bytes', return_value=data + b'\n'), patch.object(m, 'run') as run:
            self.assertNotIn('versions', m.sdk())
            run.assert_not_called()


@unittest.skipUnless(__name__ == '__main__' and sys.argv[1:] == ['--worker'],
                     'run the standalone native fixture directly')
class NativeTools(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory(prefix='FAKE-native-',dir=str(BASE))
        self.root=Path(self.tmp.name)
    def tearDown(self):
        self.tmp.cleanup()

    def exercise_fault(self, fault):
        m=load('phase02-process'); original_popen=subprocess.Popen; original_cdll=ctypes.CDLL; original_read=Path.read_text
        started=[]; late=self.root/'late'; errors=[]
        class Syscalls:
            def __init__(self):
                self.lib=original_cdll(None,use_errno=True);self.prctl=self.lib.prctl
                class Call:
                    def __call__(_,number,*args):
                        if fault=='pidfd' and number==434 and args[0]!=os.getpid() and not errors:
                            errors.append('EMFILE'); ctypes.set_errno(errno.EMFILE); return -1
                        return self.lib.syscall(number,*args)
                self.syscall=Call()
        def popen(*args,**kw):
            p=original_popen(*args,**kw);started.append(p);return p
        def read(path,*args,**kw):
            if fault=='enumeration' and path.name=='children' and not errors:
                errors.append('EIO');raise OSError(errno.EIO,'FAKE injected enumeration')
            return original_read(path,*args,**kw)
        result=None; exception=None; pending=False
        try:
            with patch.object(m.subprocess,'Popen',side_effect=popen), patch.object(m.ctypes,'CDLL',side_effect=lambda *a,**k:Syscalls()), patch.object(Path,'read_text',read):
                try: result=m.supervise(0,[sys.executable,'-c','import time; from pathlib import Path; time.sleep(1); Path('+repr(str(late))+').write_text("FAKE")'])
                except OSError as e: exception=e
            self.assertEqual(len(started),1)
            pending=started[0].poll() is None
            time.sleep(1.15)
            print(f'{fault}: injection={errors}, result={result}, exception={exception}, pending={pending}, late={late.exists()}',flush=True)
            self.assertTrue(errors,'fault injection not reached')
            self.assertIsNone(exception,'post-launch fault escaped supervisor')
            self.assertEqual(result,1,'recovered supervision failure must fail, not pass or timeout')
            self.assertFalse(pending or late.exists(),'child not recovered before returning')
        finally:
            # Single known owned direct child only. Ensure old RED cannot leave it running.
            for p in started:
                if p.poll() is None:p.kill()
                p.wait(timeout=5)

    def test_pidfd_fault(self):self.exercise_fault('pidfd')
    def test_enumeration_fault(self):self.exercise_fault('enumeration')

    def test_multiple_children(self):
        m=load('phase02-process'); original=Path.read_text
        # Two genuine orphaned children, each writes a PID before sleeping. Inject
        # incomplete proc enumeration only; waitpid still observes the actual children.
        code='''import os,time,sys
from pathlib import Path
for n in range(2):
    if os.fork()==0:
        Path(sys.argv[1],str(n)).write_text(str(os.getpid()))
        time.sleep(0.9)
        os._exit(0)
os._exit(7)
'''
        def read(path,*a,**kw):
            if path.name=='children':return ''
            return original(path,*a,**kw)
        live_at_return=False
        try:
            with patch.object(Path,'read_text',read):
                rc=m.supervise(3,[sys.executable,'-c',code,str(self.root)])
            try:
                pid,status=os.waitpid(-1,os.WNOHANG);live_at_return=True
                print('waitpid after supervisor:',pid,status,flush=True)
            except ChildProcessError:pass
            print('multiple:',rc,'no ECHILD=',live_at_return,flush=True)
            self.assertFalse(live_at_return,'procfs empty is not an ECHILD proof')
            # With intentionally invisible children, recovery can wait for natural
            # exit; primary status must survive when no cancellation is necessary.
            self.assertEqual(rc,7)
        finally:
            deadline=time.monotonic()+5
            while True:
                try:pid,_=os.waitpid(-1,os.WNOHANG)
                except ChildProcessError:break
                if time.monotonic()>deadline:raise RuntimeError('FAKE CHILD UNKNOWN: STOP VM')
                if pid==0:time.sleep(.05)

    def test_unconfirmed_reap(self):
        # Inject a persistent wait failure *inside* a supervised FAKE process.
        # The actual child is short-lived and is reaped by the fixture after the
        # protocol check; do not leave any unknown descendant on the VM.
        m=load('phase02-process'); real_wait=os.waitpid
        child_pids=[]; real_popen=subprocess.Popen
        def start(*args,**kw):
            proc=real_popen(*args,**kw);child_pids.append(proc);return proc
        def bad_wait(*args):raise OSError(errno.EIO,'FAKE wait fault')
        try:
            with patch.object(m.os,'waitpid',side_effect=bad_wait), patch.object(m.subprocess,'Popen',side_effect=start):
                self.assertIsNone(m.supervise(0,[sys.executable,'-c','import time; time.sleep(0.2)']))
            # Check the real wait API now to confirm before returning VM control.
            for proc in child_pids:
                pid,status=real_wait(proc.pid,0);self.assertEqual(pid,proc.pid)
                proc.returncode=os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status)
            with self.assertRaises(ChildProcessError):real_wait(-1,os.WNOHANG)
            print('persistent fake wait EIO -> unknown; fixture real ECHILD confirmed',flush=True)
        finally:
            for proc in child_pids:
                if proc.returncode is None:
                    if proc.poll() is None:proc.kill()
                    proc.wait(timeout=5)

    def test_mkdir_cancel(self):
        m=load('phase02-assets');source=self.root/'FAKE.zip';source.write_bytes(b'FAKE')
        dest=self.root/'real';sentinel=self.root/'outside';sentinel.write_bytes(b'FAKE sentinel')
        digest=hashlib.sha256(source.read_bytes()).hexdigest();original=os.mkdir;hits=[]
        def mkdir(path,*a,**kw):
            result=original(path,*a,**kw)
            if path=='real':hits.append(True);os.kill(os.getpid(),signal.SIGTERM)
            return result
        def cancel(*_):raise InterruptedError('FAKE mkdir cancellation')
        old=signal.signal(signal.SIGTERM,cancel)
        try:
            with patch.object(m.os,'mkdir',side_effect=mkdir):
                with self.assertRaises(InterruptedError):m.prepare(source,digest,dest)
        finally:signal.signal(signal.SIGTERM,old)
        print('mkdir: signal hit',hits,'real remains',dest.exists(),flush=True)
        self.assertTrue(hits);self.assertEqual(sentinel.read_bytes(),b'FAKE sentinel');self.assertEqual(source.read_bytes(),b'FAKE')
        self.assertFalse(dest.exists(),'cancel between mkdir and registration left private root')

    def test_wrapper_protocol(self):
        # Actual Linux wrapper with stand-in supervisor that exits without protocol.
        # No real worker launched. Spoofed stdout must not count as confirmation.
        records = {
            'bad-record': b'REAPED 0\nextra\n',
            'missing-lf': b'REAPED 0',
            'extra-lf': b'REAPED 0\n\n',
            'out-of-range': b'REAPED 256\n',
            'embedded-nul': b'REAPED \x000\n',
            'record-and-crash': b'REAPED 0\n',
        }
        for code in (0, 1, 125, 137, 'signal', *records):
            with self.subTest(code=code):
                run=self.root/str(code)/'run'; (run/'source/tools').mkdir(parents=True)
                stub='print("OWNED_CHILDREN_REAPED",flush=True); '
                if code in records:
                    stub += 'import os; os.write(3,' + repr(records[code]) + ')'
                    if code == 'record-and-crash': stub += '; raise SystemExit(1)'
                elif code=='signal':stub+='import os,signal; os.kill(os.getpid(),signal.SIGKILL)'
                else:stub+='raise SystemExit('+str(code)+')'
                (run/'source/tools/phase02-process.py').write_text(stub+'\n')
                work='''set -eo pipefail
source "$1"
capture_baseline() { echo FAKE; }
post_work() { echo unsafe >post-sentinel; }
asset_hash=FAKE
with_baseline build true
'''
                p=subprocess.run(['/bin/bash','--noprofile','--norc','-c',work,'fixture',str(BASE/'test-probe.sh')],cwd=run,capture_output=True,text=True,timeout=10)
                print('wrapper',code,'rc',p.returncode,'post',(run/'post-sentinel').exists(),'after',(run/'baseline-build-after.json').exists(),p.stdout,flush=True)
                self.assertEqual(p.returncode,125);self.assertFalse((run/'post-sentinel').exists());self.assertFalse((run/'baseline-build-after.json').exists())
                self.assertEqual((run/'worker-build.status').read_bytes(), records.get(code, b''))
                self.assertIn('OWNED_CHILDREN_UNKNOWN_POST_UNAVAILABLE',p.stdout)
                self.assertTrue((run.parent/'.phase02-worker-pending').is_dir())
                # A subsequent sibling run cannot reach worker launch or baseline.
                second=run.parent/'second'; (second/'source/tools').mkdir(parents=True)
                p=subprocess.run(['/bin/bash','--noprofile','--norc','-c',work,'fixture',str(BASE/'test-probe.sh')],cwd=second,capture_output=True,text=True,timeout=10)
                self.assertEqual(p.returncode,125);self.assertIn('OWNED_CHILDREN_PREVIOUS_RUN_UNCONFIRMED',p.stdout)
                self.assertFalse((second/'baseline-build-before.json').exists())

    def test_confirmed_protocol_and_nested_cancel(self):
        run=self.root/'run'; (run/'source/tools').mkdir(parents=True)
        (run/'source/tools/phase02-process.py').write_bytes((BASE/'phase02-process.py').read_bytes())
        common=r'''set -eo pipefail
source "$1"
capture_baseline() { echo FAKE; }
post_work() { echo safe >post-sentinel; }
asset_hash=FAKE; export asset_hash
'''
        for code in (0,7,125,137,255):
            target=run/str(code);(target/'source/tools').mkdir(parents=True)
            (target/'source/tools/phase02-process.py').write_bytes((BASE/'phase02-process.py').read_bytes())
            script=common+r'''work() { if [[ -e /proc/$$/fd/3 ]]; then return 99; fi; return "$1"; }
with_baseline build work "$2"
'''
            p=subprocess.run(['/bin/bash','--noprofile','--norc','-c',script,'fixture',str(BASE/'test-probe.sh'),str(code)],cwd=target,capture_output=True,text=True,timeout=15)
            print('confirmed',code,p.returncode,p.stdout,flush=True)
            self.assertEqual(p.returncode,code);self.assertTrue((target/'post-sentinel').exists());self.assertTrue((target/'baseline-build-after.json').exists());self.assertEqual((target/'worker-build.status').read_text(),f'REAPED {code}\n');self.assertFalse((target.parent/'.phase02-worker-pending').exists())
        script=common+r'''export -f capture_baseline post_work with_baseline
(with_baseline build true)
work() { timeout -k 1s 9s bash -c 'trap "" TERM; echo $$ >started; sleep 4; echo late >late'; }
export -f work
rc=0; timeout -k 12s 1s bash -c 'with_baseline test work' || rc=$?
printf 'outer_rc=%s\n' "$rc"
sleep 2
[[ $rc == 124 && -s started && ! -e late && ! -e /proc/$(cat started) ]]
cmp baseline-test-before.json baseline-test-after.json
cmp baseline-build-after.json baseline-test-after.json
sha256sum baseline-*.json
echo FAKE_NESTED_CONTINUITY_PASS
'''
        p=subprocess.run(['/bin/bash','--noprofile','--norc','-c',script,'fixture',str(BASE/'test-probe.sh')],cwd=run,capture_output=True,text=True,timeout=20)
        print(p.stdout,p.stderr,flush=True);self.assertEqual(p.returncode,0)
        self.assertFalse((run.parent/'.phase02-worker-pending').exists())

    def test_incomplete_root_isolated(self):
        # Exercise actual post_work after a simulated confirmed KILL interrupted
        # copying. Never follow or delete a replacement link or complete copy.
        for complete in (False, True):
            for worker_rc in (0, 124):
                with self.subTest(complete=complete, worker_rc=worker_rc):
                    run=self.root/f'{complete}-{worker_rc}';(run/'test').mkdir(parents=True)
                    (run/'assets/fake').mkdir(parents=True);(run/'assets/real').mkdir()
                    outside=run/'outside';outside.write_bytes(b'FAKE sentinel')
                    (run/'assets/real/link').symlink_to(outside)
                    partial=run/'assets/real/partial';partial.write_bytes(b'FAKE copy')
                    evidence=run/'test'/('asset-before.txt' if complete else 'asset-before.pending')
                    evidence.write_text('FAKE evidence\n')
                    (run/'asset-build-after.txt').write_text('FAKE\nFAKE\n')
                    (run/'test/system-before.txt').write_text('FAKE\n')
                    script=r'''set -eo pipefail
source "$1"
phase=test; asset_hash=FAKE
baseline() { echo FAKE; }
asset_source_path() { echo FAKE; }
asset_matches() { echo FAKE; }
asset_evidence() { if [[ -s test/asset-before.txt ]]; then echo 'FAKE evidence'; else return 1; fi; }
post_work "$2"
'''
                    p=subprocess.run(['/bin/bash','--noprofile','--norc','-c',script,'fixture',str(BASE/'test-probe.sh'),str(worker_rc)],cwd=run,capture_output=True,text=True,timeout=10)
                    self.assertEqual(p.returncode, 0 if complete else 1, p.stdout+p.stderr)
                    self.assertEqual('ASSET_CHANGED' in p.stdout, not complete)
                    self.assertIn(f'test exit={worker_rc if complete else 1}', p.stdout)
                    self.assertEqual(outside.read_bytes(),b'FAKE sentinel')
                    self.assertTrue((run/'assets/real/link').is_symlink())
                    self.assertEqual(partial.read_bytes(), b'FAKE copy')
                    self.assertEqual(evidence.read_text(), 'FAKE evidence\n')
                    self.assertEqual((run/'test/ASSET_INCOMPLETE_ISOLATED').exists(),not complete)
                    print(f'incomplete-root={not complete} worker_rc={worker_rc} post_rc={p.returncode} sentinel unchanged',flush=True)


def main():
    if (sys.platform != 'linux' or os.uname().machine != 'x86_64'
            or os.getuid() == 0 or os.getuid() != os.geteuid()):
        print('Requires ordinary-user Linux x86_64; no fixture executed.', file=sys.stderr)
        return 2
    if sys.argv[1:] == ['--worker']:
        # Only the private copied script is a worker; no shared unittest runner
        # is changed into a subreaper and no caller's signal handlers change.
        if (BASE != Path.cwd() or not BASE.name.startswith('FAKE-native-tools-')
                or os.environ.get('TMPDIR') != str(BASE)
                or BASE.stat().st_uid != os.getuid() or BASE.stat().st_mode & 0o777 != 0o700):
            print('Refusing worker outside its private fixture.', file=sys.stderr)
            return 2
        result = unittest.main(argv=[sys.argv[0]], verbosity=2, exit=False).result
        try:
            os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            print('FAKE_WORKER_ECHILD', flush=True)
        else:
            print('FAKE CHILD UNKNOWN: STOP VM', file=sys.stderr)
            return 1
        return 0 if result.wasSuccessful() else 1
    if sys.argv[1:]:
        print('Run without arguments from the checkout.', file=sys.stderr)
        return 2
    tools = BASE.parent / 'tools'
    with tempfile.TemporaryDirectory(prefix='FAKE-native-tools-') as directory:
        root = Path(directory)
        print(f'FAKE_FIXTURE_ROOT={root}', flush=True)
        for name in ('phase02-process.py', 'phase02-assets.py', 'test-probe.sh',
                     'phase02-baseline.py', 'activate-qt-sdk.sh'):
            shutil.copyfile(tools / name, root / name)
        worker = root / Path(__file__).name
        shutil.copyfile(__file__, worker)
        env = {'PATH': '/usr/bin:/bin', 'LANG': 'C.UTF-8', 'HOME': directory, 'TMPDIR': directory}
        rc = subprocess.run([sys.executable, '-I', '-B', str(worker), '--worker'],
                            cwd=root, env=env).returncode
    if root.exists():
        raise RuntimeError('FAKE fixture cleanup failed')
    print('FAKE_FIXTURE_CLEANED', flush=True)
    return rc


if __name__=='__main__':sys.exit(main())
