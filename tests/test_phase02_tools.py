"""Isolated developer-tool tests. Every fixture is FAKE; no VM/transport."""
from contextlib import contextmanager
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
import uuid
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
BASELINE = ROOT / 'tools/phase02-baseline.py'
PROBE = ROOT / 'tools/test-probe.sh'
CASES = ('baselineRejectsChangedState', 'baselineRejectsUnreadableRequiredInput',
         'baselineRedactsSecrets', 'baselineBuildTestContinuity',
         'assetPreparationRejectsMismatch', 'assetPreparationRejectsSpaceOrShortWrite',
         'fastSuiteRejectsUnknownAndEmpty', 'fastSuiteCannotSealFull',
         'reviewConfigCoverage', 'reviewInlineConfig', 'reviewEffectivePaths', 'reviewLockSnapshot', 'reviewDesktopDependencies', 'reviewNestedCancellation', 'reviewSdkActivation', 'reviewAssetApproval', 'reviewManifestTruncation', 'reviewCTestIntegrity', 'reviewExactCases',
         'reviewRemoteConfiguration', 'reviewOrdinaryUidEvidence')
sys.dont_write_bytecode = True


def put(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def state_tree(root):
    for name in ('var/lib/dpkg/status', 'var/lib/dpkg/info/fake.list',
                 'var/lib/dpkg/updates/0001', 'var/lib/apt/extended_states',
                 'var/lib/apt/lists/fake_Packages', 'var/cache/apt/archives/fake.deb',
                 'etc/apt/apt.conf.d/01fake', 'etc/apt/sources.list',
                 'etc/apt/sources.list.d/fake.list', 'etc/apt/preferences.d/fake.pref',
                 'etc/dpkg/dpkg.cfg', 'var/lib/dpkg/lock', 'var/lib/dpkg/lock-frontend',
                 'var/lib/apt/lists/lock', 'var/cache/apt/archives/lock'):
        put(root / name, b'FAKE fixture state\n')
    for name in ('var/lib/apt/lists/partial', 'var/cache/apt/archives/partial'):
        (root / name).mkdir()
    return root


@contextmanager
def unreadable_file(path):
    """Real denial of access to our own file, restored even on assertion failure."""
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        create = kernel.CreateFileW
        create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                           wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        create.restype = wintypes.HANDLE
        close = kernel.CloseHandle
        close.argtypes = [wintypes.HANDLE]
        close.restype = wintypes.BOOL
        # Native exclusive share mode (no ACL/global permission edits).
        handle = create(str(path), 0x80000000, 0, None, 3, 0x80, None)
        if handle == ctypes.c_void_p(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            yield
        finally:
            if not close(handle):
                raise ctypes.WinError(ctypes.get_last_error())
    else:
        # Ordinary-user test; if launched as root, the positive denial assertion
        # will fail rather than report a false permission-negative PASS.
        mode = path.stat().st_mode & 0o777
        path.chmod(0)
        try:
            yield
        finally:
            path.chmod(mode)


def import_baseline():
    spec = importlib.util.spec_from_file_location('phase02_baseline', BASELINE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def shell(script, cwd, *args, env=None):
    return subprocess.run([shutil.which('bash'), '--noprofile', '--norc', '-c', script,
                           'fixture', *map(str, args)], cwd=cwd, env=env,
                          capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=30)


def rewrite_same_size(path):
    st = path.stat()
    old = path.read_bytes()
    path.write_bytes(bytes([old[0] ^ 1]) + old[1:])
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


def asset_tree(root):
    # No actual driver bytes; tool identity test, not ZIP parsing.
    source = put(root / "FAKE upstream/原始 包.zip", b"FAKE asset bytes only\n" * 4096)
    run = root / "FAKE run"
    run.mkdir()
    fake = put(run / "fake/原始 包.zip", b"FAKE different fixture\n")
    sentinel = put(root / "outside-sentinel", b"never change")
    return source, run, fake, sentinel


def build_record(repo, run_id):
    """Create a Phase01-shape local build record for local parameter-guard tests.
    No fake marker or files are written into the real repo's run directories.
    Extend with actual new required fields once 02-01-01 defines the format.
    """
    local = repo / "artifacts" / run_id
    probe = put(local / "source/tools/test-probe.sh", b"FAKE staged probe\n")
    put(repo / "tools/test-probe.sh", probe.read_bytes())
    manifest = put(local / "source/source.sha256", f"{sha(probe)}  tools/test-probe.sh\n".encode())
    binary = put(local / "build/gpu-maintenance-tool", b"FAKE staged binary\n")
    inputs = put(local / "build-inputs.sha256", (f"{sha(manifest)}  source/source.sha256\n"
                                                    f"{sha(binary)}  build/gpu-maintenance-tool\n").encode())
    put(local / "management.sha256", "".join(f"{sha(repo / 'tools' / name)}  tools/{name}\n"
                                            for name in ("sync.ps1", "build.ps1", "test.ps1", "phase02-common.ps1")).encode())
    put(local / "build.ok", f"offline-invalid-host\n{sha(inputs)}\n".encode())
    return local


DF = r'''#!/usr/bin/env bash
set -eu
printf 'df %s\n' "$1" >> "$FIX_TRACE"
printf 'df-target:%s:%s\n' "$1" "${@: -1}" >> "$FIX_TRACE"
[[ ${FIX_SPACE:-ok} != unknown ]] || exit 1
case "$1" in
    -Pk) n=1048576; [[ ${FIX_SPACE:-ok} != bytes ]] || n=0;;
    -Pi) n=1048576; [[ ${FIX_SPACE:-ok} != inodes ]] || n=0;;
    *) exit 91;;
esac
if [[ $1 == -Pk ]]; then
    printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\nfixture 1048576 0 %s 1%% /fixture\n' "$n"
else
    printf 'Filesystem Inodes IUsed IFree IUse%% Mounted on\nfixture 1048576 0 %s 1%% /fixture\n' "$n"
fi
'''
CP = r'''#!/usr/bin/env bash
set -eu
printf 'copy\n' >> "$FIX_TRACE"
if [[ ${FIX_COPY:-ok} == short ]]; then
    head -c 3 "${@: -2:1}" > "${@: -1}"
    exit 0
fi
exec "$FIX_REAL_CP" "$@"
'''
CTEST = r'''#!/usr/bin/env bash
set -eu
printf 'ctest:%s:%s\n' "${GPU_PHASE2_FAST-unset}" "$*" >> "$FIX_TRACE"
if [[ " $* " == *' -N '* ]]; then
    names=(phase1-gui phase1-system phase1-backend phase1-log phase2-archive phase2-backend phase2-plan)
    if [[ " $* " == *' -R '* ]]; then
        case ${@: -1} in
            '^phase2-archive$') names=(phase2-archive);;
            '^phase2-backend$') names=(phase2-backend);;
            '^phase2-plan$') names=(phase2-plan);;
            *) names=();;
        esac
        [[ ${FIX_CTEST:-ok} != empty-list ]] || names=()
        [[ ${FIX_CTEST:-ok} != duplicate-list ]] || names=(phase2-archive phase2-archive)
    fi
    for i in "${!names[@]}"; do printf '  Test #%s: %s\n' "$((i+1))" "${names[i]}"; done
    printf 'Total Tests: %s\n' "${#names[@]}"
    exit 0
fi
mkdir -p Testing/Temporary
if [[ ${FIX_CTEST:-ok} == empty-run ]]; then
    printf 'No tests were found!!!\n' | tee Testing/Temporary/LastTest.log
    exit 0
fi
allrows=$(sed -n 's/^ArchiveTest::\(.*\)$/\1 (__main__.ArchiveTest) ... ok/p' "$FIX_CASES")
case ${FIX_CTEST:-ok} in
    missing-case) row='anotherTest (Fixture.UNRELATED) ... ok';;
    skipped-case) row="archiveFixtureIsolation (__main__.ArchiveTest) ... skipped 'FAKE skip'";;
    duplicate-case) row=$'archiveFixtureIsolation (__main__.ArchiveTest) ... ok\narchiveFixtureIsolation (__main__.ArchiveTest) ... ok';;
    *) row="$allrows";;
esac
# Synthetic native-style records, never used as real CTest evidence.
{
    printf '5/7 Testing: phase2-archive\n5/7 Test: phase2-archive\n'
    printf 'Command: "/usr/bin/python3" "-I" "-B" "%s/source/tests/test_preflight_archive.py" "-v"\nDirectory: %s/build/phase2-archive-fixtures\nOutput:\n----------------------------------------------------------\n%s\n' "$FIX_ROOT" "$FIX_ROOT" "$row"
    n=$(printf '%s\n' "$allrows" | wc -l); [[ ${FIX_CTEST:-ok} != wrong-total ]] || n=$((n+1))
    printf '\n----------------------------------------------------------------------\nRan %s tests in 0.001s\n\nOK\n<end of output>\nTest Passed.\n' "$n"
} > Testing/Temporary/LastTest.log
printf '    Start 5: phase2-archive\n5: %s\n1/1 Test #5: phase2-archive ... Passed\n100%% tests passed, 0 tests failed out of 1\n' "$row"
'''


def bash_executable():
    value = shutil.which("bash")
    if not value:
        raise RuntimeError("Git Bash or Bash required for local tool fixtures")
    return value


def sh_fixture(root):
    bin_dir = root / "fixture-bin"
    for name, source in (("df", DF), ("cp", CP), ("ctest", CTEST)):
        put(bin_dir / name, source.encode()).chmod(0o755)
    # The trace is outside the run/asset subtrees. No stale evidence reused.
    # Convert native Windows paths inside Bash using positional arguments, not interpolation.
    return bin_dir, root / "fixture-trace"


# Test harness only: source only the explicitly source-safe actual tool script.
# Never source the current Phase01 script: it runs SDK/probes at top level.
BASH_PRELUDE = r'''
set -eo pipefail
fixture_bin=$1; trace=$2; probe=$3; shift 3
# Windows drive letters contain a colon, so convert before composing Bash PATH.
if command -v cygpath >/dev/null; then fixture_bin=$(cygpath -u "$fixture_bin"); fi
export FIX_REAL_CP=$(command -v cp)
export PATH="$fixture_bin:$PATH" FIX_TRACE="$trace"
ssh() { printf 'unexpected ssh\n' >> "$FIX_TRACE"; return 99; }
scp() { printf 'unexpected scp\n' >> "$FIX_TRACE"; return 99; }
tar() { printf 'unexpected tar\n' >> "$FIX_TRACE"; return 99; }
source "$probe"
if declare -F validate_ctest_log >/dev/null; then
    validate_ctest_log() { "$FIX_PY" -B "$FIX_VALIDATOR" log "$1" test/ctest.log "$FIX_CASES"; }
fi
if ! declare -F prepare_test_assets >/dev/null; then
    prepare_test_assets() { return 0; } # Phase01 did not prepare any asset.
fi
if ! declare -F run_ctest_checked >/dev/null; then
    run_ctest_checked() { (cd build && ctest --output-on-failure -V) | tee test/ctest-console.log; }
fi
'''


def bash_call(root, cwd, body, *args, **settings):
    fake_bin, trace = sh_fixture(root)
    env = dict(os.environ, **settings, FIX_ROOT=cwd.as_posix(), FIX_PY=Path(sys.executable).as_posix(), FIX_VALIDATOR=(ROOT/"tools/phase02-ctest.py").as_posix(), FIX_CASES=(ROOT/"tools/phase02-cases.txt").as_posix())
    # Don't inherit fast mode except where deliberately tested. Prevent BASH_ENV injection.
    env.pop("BASH_ENV", None)
    if "GPU_PHASE2_FAST" not in settings:
        env.pop("GPU_PHASE2_FAST", None)
    probe = ROOT / "tools/test-probe.sh"
    # Fail before sourcing any unreviewed top-level script. Proposed exact footer;
    # after implementation verify its source safety (AST/static review + sentinel).
    if not probe.read_text(encoding="utf-8").rstrip().endswith('if [[ ${BASH_SOURCE[0]} == "$0" ]]; then main "$@"; fi'):
        raise AssertionError("source-safe test-probe main guard not implemented; do not source")
    result = subprocess.run([bash_executable(), "--noprofile", "--norc", "-c", BASH_PRELUDE + "\n" + body,
                             "fixture", fake_bin.as_posix(), trace.as_posix(),
                             probe.as_posix(), *map(str, args)],
                            cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=30)
    if trace.exists() and any(line in ("unexpected ssh", "unexpected scp", "unexpected tar")
                              for line in trace.read_text().splitlines()):
        raise AssertionError("tool fixture reached transport sentinel")
    return result


# PowerShell harness (for later actual execution, not executed in offline prep).
# Runs a copy of the real test.ps1 with local fixture files and transport sentinels.
# No -WhatIf and no product test option. AST check before calling: no explicit
# ssh/scp executable paths or dynamic invocation of transport allowed in copied script.
PS_GUARD = r'''
param([string]$Entry, [string]$Trace, [string]$RunId, [string]$Hash,
      [string]$Suite, [string]$Mode, [switch]$UseHostEnvironment)
$ErrorActionPreference = 'Stop'
function ssh { Add-Content -LiteralPath $Trace 'ssh'; throw 'FIXTURE_TRANSPORT_CALLED' }
function scp { Add-Content -LiteralPath $Trace 'scp'; throw 'FIXTURE_TRANSPORT_CALLED' }
function tar { Add-Content -LiteralPath $Trace 'tar'; throw 'FIXTURE_TRANSPORT_CALLED' }
$hostArgs = @{}
if ($UseHostEnvironment) { $env:GPU_SSH_HOST = 'offline-invalid-host' }
else { $env:GPU_SSH_HOST = 'different-fixture-host'; $hostArgs['SshHost'] = 'offline-invalid-host' }
& $Entry -RunId $RunId @hostArgs -DesktopMode $Mode -AssetSha256 $Hash -FastSuite $Suite
'''


class ToolsTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='FAKE-phase02-')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.state = state_tree(self.root / 'state')

    def capture(self):
        if BASELINE.is_file():
            return import_baseline().capture_state(self.state)
        # RED: invoke the actual Phase01 baseline function with isolated dpkg
        # commands, not the VM. Its observable snapshot omits the state tree.
        old = re.search(r'^baseline\(\) \{\n.*?^\}', PROBE.read_text(encoding='utf-8'), re.M | re.S).group()
        result = shell('function /usr/bin/dpkg() { return 0; }; '
                       'function /usr/bin/dpkg-query() { echo FAKE-qt-version; };\n' + old + '\nbaseline', self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        return {'sha256': hashlib.sha256(result.stdout.encode()).hexdigest(), 'required_unreadable': 0}

    def baselineRejectsChangedState(self):
        before = self.capture()
        self.assertEqual(before, self.capture())
        for relative in ('var/lib/dpkg/status', 'var/lib/dpkg/info/fake.list',
                         'var/lib/dpkg/updates/0001', 'var/lib/apt/extended_states',
                         'var/lib/apt/lists/fake_Packages', 'var/cache/apt/archives/fake.deb',
                         'etc/apt/apt.conf.d/01fake', 'etc/apt/sources.list',
                         'etc/apt/sources.list.d/fake.list', 'etc/apt/preferences.d/fake.pref',
                         'etc/dpkg/dpkg.cfg'):
            path = self.state / relative
            before = self.capture()
            st = path.stat()
            old = path.read_bytes()
            path.write_bytes(b'X' + old[1:])
            os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))
            self.assertNotEqual(before['sha256'], self.capture()['sha256'], relative)
        path = self.state / 'var/lib/dpkg/status'
        before = self.capture()
        st = path.stat()
        replacement = put(self.root / 'replacement', path.read_bytes())
        os.utime(replacement, ns=(st.st_atime_ns, st.st_mtime_ns))
        os.replace(replacement, path)
        self.assertNotEqual(before['sha256'], self.capture()['sha256'], 'replaced inode')

    def baselineRejectsUnreadableRequiredInput(self):
        self.assertEqual(self.capture()['required_unreadable'], 0)
        with unreadable_file(self.state / 'var/lib/dpkg/status'):
            with self.assertRaises(PermissionError):
                (self.state / 'var/lib/dpkg/status').read_bytes()
            self.assertGreater(self.capture()['required_unreadable'], 0)
        self.assertEqual(self.capture()['required_unreadable'], 0)
        # Inject EACCES into a real directory walk (Windows chmod is not a read deny).
        target = self.state / 'var/lib/apt/lists'
        actual = os.listdir
        def deny(path):
            if Path(path) == target:
                raise PermissionError(13, 'FAKE permission denied')
            return actual(path)
        with patch('os.listdir', deny):
            self.assertGreater(self.capture()['required_unreadable'], 0, 'unreadable directory accepted')
        self.assertEqual(self.capture()['required_unreadable'], 0)
        (self.state / 'var/lib/dpkg/status').unlink()
        self.assertGreater(self.capture()['required_unreadable'], 0, 'missing dpkg status accepted')

    def baselineRedactsSecrets(self):
        auth = put(self.state / 'etc/apt/auth.conf', b'FAKE-SECRET-auth-bytes')
        put(self.state / 'etc/apt/auth.conf.d/private', b'FAKE-SECRET-other')
        secret = 'FAKE-TOKEN-not-a-secret'
        put(self.state / 'etc/apt/sources.list', ('deb https://fixture:' + secret + '@invalid.example/ fake main').encode())
        real_open = os.open
        def watch(path, *args, **kwargs):
            if 'auth.conf' in str(path):
                raise AssertionError('auth path opened')
            return real_open(path, *args, **kwargs)
        with patch('os.open', watch):
            result = self.capture()
        self.assertGreater(result['required_unreadable'], 0, 'inline authentication must fail closed')
        evidence = json.dumps(result)
        for value in (secret, 'invalid.example', sha(auth), 'FAKE-SECRET'):
            self.assertNotIn(value, evidence)
        put(self.state / 'etc/apt/sources.list', b'deb file:/fixture fake main')
        self.assertEqual(self.capture()['required_unreadable'], 0)

    def baselineBuildTestContinuity(self):
        if not BASELINE.is_file():
            before = self.capture()
            put(self.state / 'var/lib/dpkg/status', b'FAKE changed during build/test')
            self.assertNotEqual(before, self.capture(), 'Phase01 build/test gate accepts changed dpkg contents')
            return
        capture = put(self.root / 'capture.py', b'''import importlib.util,json,sys
from pathlib import Path
s=importlib.util.spec_from_file_location('baseline',sys.argv[1]); m=importlib.util.module_from_spec(s); s.loader.exec_module(m)
state=m.capture_state(Path(sys.argv[2])); print(json.dumps(state,sort_keys=True)); sys.exit(bool(state['required_unreadable']))
''')
        script = '''set -eo pipefail
source "$1"
python_exe=$2; capture=$3; baseline_py=$4; state_dir=$5; action=$6
capture_baseline() { "$python_exe" -B "$capture" "$baseline_py" "$state_dir"; }
work() {
    printf '%s' "$action" > work-sentinel
    case "$action" in *change*) printf x >> "$state_dir/var/lib/dpkg/status";; esac
    case "$action" in *fail*) return 7;; esac
    return 0
}
with_baseline "${action%%-*}" work
'''
        def invoke(run, action):
            return shell(script, run, PROBE.as_posix(), Path(sys.executable).as_posix(),
                         capture.as_posix(), BASELINE.as_posix(), self.state.as_posix(), action)
        for action in ('test', 'between', 'test-change', 'test-fail', 'test-fail-change', 'build-change', 'missing'):
            with self.subTest(action=action):
                run = self.root / action
                run.mkdir()
                if action != 'missing':
                    built = invoke(run, 'build-change' if action == 'build-change' else 'build')
                    self.assertEqual(built.returncode, 1 if action == 'build-change' else 0, built.stdout + built.stderr)
                    self.assertTrue((run / 'baseline-build-after.json').is_file())
                    if action == 'build-change':
                        continue
                    (run / 'work-sentinel').unlink()
                if action == 'between':
                    put(self.state / 'var/lib/dpkg/status', b'FAKE changed between')
                result = invoke(run, 'test' if action in ('between', 'missing') else action)
                expected = 0 if action == 'test' else 7 if action == 'test-fail' else 1
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                if action in ('between', 'missing'):
                    self.assertFalse((run / 'work-sentinel').exists())
                else:
                    self.assertTrue((run / 'baseline-test-after.json').is_file())
                    if action == 'test':
                        self.assertEqual(len({sha(run / f'baseline-{step}.json') for step in
                                             ('build-before', 'build-after', 'test-before', 'test-after')}), 1)


        # Real timeout sends TERM to the fixture process group; after-capture must
        # survive the signal path too (the underlying system is never touched).
        run = self.root / 'cancelled'
        run.mkdir()
        cancelled = shell('''set -eo pipefail
source "$1"
capture_baseline() { printf '%s\n' FAKE-readonly-baseline; }
export -f capture_baseline with_baseline
(with_baseline build true)
fake_work() { trap 'exit 124' TERM INT; printf started >started; sleep 10; }
export -f fake_work
rc=0
timeout -k 5s 1s bash -c 'with_baseline test fake_work' || rc=$?
[[ $rc == 124 && -f started ]]
cmp baseline-build-after.json baseline-test-after.json
''', run, PROBE.as_posix())
        self.assertEqual(cancelled.returncode, 0, cancelled.stdout + cancelled.stderr)

    def reviewConfigCoverage(self):
        for name in ('etc/apt/sources.list.d/token.list', 'etc/apt/apt.conf.d/99credentials',
                     'var/lib/apt/lists/partial/visible-state'):
            path = put(self.state / name, b'FAKE A')
            before = self.capture()
            self.assertEqual(before['required_unreadable'], 0)
            rewrite_same_size(path)
            self.assertNotEqual(before['sha256'], self.capture()['sha256'], name)
        path = self.state / 'var/cache/apt/archives/partial'
        path.rmdir(); path.write_bytes(b'FAKE wrong type')
        self.assertGreater(self.capture()['required_unreadable'], 0)
        path.unlink(); path.mkdir()
        path = self.state / 'var/lib/dpkg/status'; path.unlink(); path.mkdir()
        self.assertGreater(self.capture()['required_unreadable'], 0)

    def reviewInlineConfig(self):
        for content in (b'Acquire::http::Password /* FAKE-comment */ "FAKE";',
                        b'deb https://invalid.example/?apikey=FAKE stable main',
                        b'#include "/FAKE-external.conf"',
                        b'deb [signed-by=/FAKE-external.gpg] file:/fixture stable main'):
            with self.subTest(content=content):
                put(self.state / 'etc/apt/apt.conf.d/01fake', content)
                result = self.capture()
                self.assertGreater(result['required_unreadable'], 0)
                self.assertNotIn('FAKE', json.dumps(result))

    def reviewEffectivePaths(self):
        m = import_baseline()
        # Exercise actual path guard, not native apt on Windows. Before repair, main
        # has only the old parent checks; equivalent child override is accepted.
        guard = getattr(m, 'validate_apt_paths', lambda *_: True)
        pairs = getattr(m, 'APT_PATHS', [('STATE','Dir::State/d','/var/lib/apt/')])
        expected = "\n".join(k+"='"+p+"'" for k,q,p in pairs)
        self.assertTrue(guard(expected))
        for key in ('EXT','PC','SC','TRUST','TRUSTP','AUTH','AUTHP'):
            changed = re.sub(r'^'+key+r"=.*$", key+"='/FAKE-external'", expected, flags=re.M)
            self.assertNotEqual(changed, expected, key)
            self.assertFalse(guard(changed), key)
        os_guard = getattr(m, 'supported_os', lambda s: 'ID=kylin' in s)
        self.assertTrue(os_guard('ID=kylin\nVERSION_ID="v10"'))
        self.assertFalse(os_guard('ID=kylin-other\nVERSION_ID="v10"'))
        self.assertFalse(os_guard('ID=kylin\nVERSION_ID="v11"'))

    def reviewLockSnapshot(self):
        m = import_baseline()
        from types import SimpleNamespace
        # A genuine production parser must never accept a dev/inode substring in a malformed row.
        parser = getattr(m, 'parse_locks', lambda text: re.findall(r'(\w+):(\w+):(\d+)',text))
        with self.assertRaises(ValueError):
            parser('malformed 08:05:123 row')
        self.assertEqual(parser(''), [])
        self.assertEqual(parser('1: POSIX ADVISORY WRITE 123 08:05:321 0 EOF\n1: -> POSIX ADVISORY WRITE 124 08:05:321 0 EOF\n2: FLOCK ADVISORY READ 12 09:05:321 0 EOF'), [(8,5,321),(8,5,321),(9,5,321)])
        snap = getattr(m, 'lock_snapshot', None)
        self.assertIsNotNone(snap)
        def st(inode):
            return SimpleNamespace(st_dev=2053,st_ino=inode,st_mode=0o100640,st_uid=0,st_gid=0,st_size=0,st_mtime_ns=1,st_ctime_ns=1)
        with patch.object(m.os,'major',return_value=8,create=True), patch.object(m.os,'minor',return_value=5,create=True), patch.object(m.os,'lstat',side_effect=[st(321)]*4+[st(322)]*4):
            with self.assertRaises(ValueError): snap(lambda: '')

    def reviewDesktopDependencies(self):
        m = import_baseline()
        with patch.object(m.shutil,'which',side_effect=lambda n,**kw: None if n=='xdotool' else '/FAKE/'+n):
            m.BLOCK.clear(); m.tool_paths(); self.assertFalse(m.BLOCK)
            m.BLOCK.clear(); m.tool_paths(desktop_required=True); self.assertTrue(m.BLOCK)

    def reviewNestedCancellation(self):
        result = shell(r'''set -eo pipefail
source "$1"
capture_baseline() { echo FAKE-baseline; }; export -f capture_baseline with_baseline
(with_baseline build true)
work() { trap 'exit 124' TERM; timeout -k 1s 9s bash -c 'trap "" TERM; echo started >started; sleep 4; echo late >late'; }
export -f work
rc=0; timeout -k 6s 1s bash -c 'with_baseline test work' || rc=$?
[[ $rc == 124 && -f started && ! -f late ]]
cmp baseline-test-before.json baseline-test-after.json
''', self.root, PROBE.as_posix())
        self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
        self.assertFalse((self.root/'late').exists())

    def reviewSdkActivation(self):
        put(self.root/'source/tools/activate-qt-sdk.sh', b'echo spawned >sdk-sentinel\n')
        result = shell('set -eo pipefail; source "$1"; if declare -F sdk_activate >/dev/null; then sdk_activate; else source source/tools/activate-qt-sdk.sh; fi', self.root, PROBE.as_posix())
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.root/'sdk-sentinel').exists())

    def reviewAssetApproval(self):
        for use_host_environment in (False, True):
            result = self.local_test_guard('phase2-archive', asset_hash='b'*64, use_host_environment=use_host_environment)
            self.rejected(result, 'ASSET_NOT_APPROVED')

    def powershell_common(self, command, **settings):
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('GPU_')}
        env.update(settings)
        return subprocess.run([shutil.which('pwsh'), '-NoProfile', '-NonInteractive', '-Command',
                               "$ErrorActionPreference='Stop'; [Console]::OutputEncoding=[Text.UTF8Encoding]::new(); . ./tools/phase02-common.ps1; " + command],
                              cwd=ROOT, env=env, capture_output=True, text=True, encoding='utf8',
                              errors='replace', timeout=15)

    def reviewRemoteConfiguration(self):
        # All values here are synthetic; do not invoke any transport.
        settings = {
            'GPU_DRIVER_ASSET': "/FAKE/'$(touch unexpected); 中文/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip",
            'GPU_QT_SDK_ROOT': '/FAKE/Qt SDK',
            'GPU_TEST_DISPLAY': ':7.0',
            'GPU_TEST_XAUTHORITY': '/FAKE/X authority',
            'GPU_TEST_DBUS_ADDRESS': 'unix:path=/run/user/12345/bus',
        }
        result = self.powershell_common('Assert-SshHost offline-invalid-host; Get-RemoteEnvironment', **settings)
        self.success(result)
        args = shlex.split(result.stdout)
        self.assertEqual(args[:6], ['/usr/bin/env', '-i', 'HOME=$login_home', 'PATH=/usr/bin:/bin', 'LC_ALL=C', 'LANG=C.UTF-8'])
        self.assertEqual(dict(a.split('=', 1) for a in args[6:]), settings)
        # Exercise POSIX shell quoting without transport or executing the derived login prefix.
        assignments = result.stdout.strip().split(' GPU_DRIVER_ASSET=', 1)[1]
        result = shell('set -- GPU_DRIVER_ASSET=' + assignments + '; printf "%s\\n" "$@"', self.root)
        self.success(result)
        self.assertEqual(dict(a.split('=', 1) for a in result.stdout.splitlines()), settings)
        self.assertFalse((self.root/'unexpected').exists())
        result = self.powershell_common('Get-RemoteEnvironment', GPU_DRIVER_ASSET=settings['GPU_DRIVER_ASSET'])
        self.success(result)
        self.assertEqual(shlex.split(result.stdout)[6:], ['GPU_DRIVER_ASSET=' + settings['GPU_DRIVER_ASSET']])
        for value in ('', '-oProxyCommand=evil', 'user@host', 'host;false', 'host name'):
            self.rejected(self.powershell_common('Assert-SshHost $env:GPU_SSH_HOST', GPU_SSH_HOST=value), 'SSH_HOST_INVALID')
        self.rejected(self.powershell_common('Get-RemoteLogin', GPU_SSH_USER=''), 'SSH_USER_INVALID')
        self.rejected(self.powershell_common('Get-RemoteLogin', GPU_SSH_USER='wrong;user'), 'SSH_USER_INVALID')
        login = self.powershell_common('Get-RemoteLogin', GPU_SSH_USER='fixture-user')
        self.success(login)
        self.assertIn("'fixture-user'", login.stdout)
        self.assertIn('account.pw_name != sys.argv[1]', login.stdout)
        for name, value, reason in (
            ('GPU_DRIVER_ASSET', '', 'REMOTE_PATH_INVALID'),
            ('GPU_DRIVER_ASSET', 'relative.zip', 'REMOTE_PATH_INVALID'),
            ('GPU_DRIVER_ASSET', '/FAKE/other.zip', 'ASSET_PATH_INVALID'),
            ('GPU_QT_SDK_ROOT', '/FAKE/../other', 'REMOTE_PATH_INVALID'),
            ('GPU_TEST_XAUTHORITY', '/FAKE/new\nline', 'REMOTE_PATH_INVALID'),
            ('GPU_TEST_DISPLAY', 'external:7', 'DISPLAY_INVALID'),
            ('GPU_TEST_DBUS_ADDRESS', 'tcp:host=remote', 'DBUS_ADDRESS_INVALID'),
        ):
            self.rejected(self.powershell_common('Get-RemoteEnvironment', **dict(settings, **{name: value})), reason)
        for value in ('', 'relative.zip', 'C:relative.zip'):
            self.rejected(self.powershell_common('Get-AssetRecord', GPU_LOCAL_DRIVER_ASSET=value), 'LOCAL_ASSET_PATH_INVALID')
        fake = put(self.root/'FAKE driver.zip', b'not approved')
        self.rejected(self.powershell_common('Get-AssetRecord', GPU_LOCAL_DRIVER_ASSET=str(fake)), 'ASSET_NOT_APPROVED')

    def reviewOrdinaryUidEvidence(self):
        # A synthetic record can exercise the real local guard without SSH or a real asset.
        for uid, euid, accepted in ((12345, 12345, True), (0, 0, False), (12345, 0, False),
                                     ('12345', '12345', False), (None, None, False), (12345, None, False)):
            record = self.root / 'build-record'
            baseline = json.dumps({'blockers': [], 'state': {'host': {'uid': uid, 'euid': euid, 'cpu': 'x86_64', 'deb': 'amd64'}, 'apt': {'effective_default_paths': True}}}).encode()
            asset = b'69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13\n1:2:7188231:3:4\n'
            names = ('source/source.sha256','build/gpu-maintenance-tool','build/test_gui','build/test_system','build/test_backend','build/test_log','build/phase1-query-stub','build/test_preflight_backend','build/CTestTestfile.cmake','build/CMakeCache.txt','baseline-build-before.json','baseline-build-after.json','asset-build-before.txt','asset-build-after.txt')
            lines = []
            for name in names:
                content = baseline if name.startswith('baseline') else asset if name.startswith('asset') else b'FAKE fixture'
                lines.append(f'{sha(put(record/name, content))}  {name}\n')
            manifest = put(record/'build-inputs.sha256', ''.join(lines).encode())
            result = self.powershell_common('$local=$env:FIX_LOCAL; $sourceHash=$env:FIX_SOURCE; $buildHash=$env:FIX_BUILD; Assert-BuildRecord',
                                          FIX_LOCAL=str(record), FIX_SOURCE=sha(record/'source/source.sha256'), FIX_BUILD=sha(manifest))
            if accepted:
                self.success(result)
            else:
                self.rejected(result, 'BASELINE_BLOCKED')

    def reviewManifestTruncation(self):
        # Run the actual post guard extracted from the PowerShell entry with an
        # anchored manifest, then truncate it and change the staged source.
        script = (ROOT/'tools/phase02-common.ps1').read_text(encoding='utf8')
        m = re.search(r'function Assert-CurrentSource \{.*?^\}',script,re.M|re.S)
        self.assertIsNotNone(m)
        local = self.root/'artifacts/run'; path=put(local/'source/a',b'FAKE')
        manifest=put(local/'source/source.sha256',f'{sha(path)}  a\n'.encode())
        put(self.root/'a',b'FAKE')
        wrapper=put(self.root/'guard.ps1',('''$ErrorActionPreference='Stop'
$root=$PSScriptRoot
$local=Join-Path $root 'artifacts/run'
$sourceHash=(Get-FileHash -LiteralPath "$local/source/source.sha256").Hash.ToLowerInvariant()
function Get-SourceHash($p) { (Get-FileHash -LiteralPath $p).Hash.ToLowerInvariant() }
'''+m.group()+'''
Clear-Content -LiteralPath "$local/source/source.sha256"
Set-Content -LiteralPath "$local/source/a" 'FAKE Changed'
Assert-CurrentSource
''').encode())
        p=subprocess.run([shutil.which('pwsh'),'-NoProfile','-File',str(wrapper)],capture_output=True,text=True,encoding='utf8',errors='replace')
        self.assertNotEqual(p.returncode,0,p.stdout+p.stderr)
        self.assertIn('SOURCE_MANIFEST_CHANGED',p.stdout+p.stderr)

    def reviewCTestIntegrity(self):
        spec = importlib.util.spec_from_file_location('registration', ROOT/'tools/phase02-ctest.py')
        m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
        root=self.root/'FAKE'; build=root/'build'; source=root/'source'
        reg=[]
        for name, command in m.contracts(root).items():
            reg.append('add_test('+name+' '+' '.join(json.dumps(c) for c in command)+')')
            props={'LABELS':'phase1-log' if name=='phase1-log' else name.split('-')[0]+'-fast','TIMEOUT':'45' if name=='phase1-log' else '180' if name=='phase2-backend' else '30'}
            if name not in ('phase2-archive', 'phase2-plan'): props['ENVIRONMENT']='QT_QPA_PLATFORM=offscreen'
            if name.startswith('phase2-'): props['WORKING_DIRECTORY']=(build/(name+'-fixtures')).as_posix()
            props['_BACKTRACE_TRIPLES']=(source/'CMakeLists.txt').as_posix()+';33;add_test;'+(source/'CMakeLists.txt').as_posix()+';0;'
            reg.append('set_tests_properties('+name+' PROPERTIES '+' '.join(k+' '+json.dumps(v) for k,v in props.items())+')')
        path=put(build/'CTestTestfile.cmake', ('\n'.join(reg)+'\n').encode())
        cache={'CMAKE_CXX_COMPILER':'/usr/bin/c++','CMAKE_MAKE_PROGRAM':'/usr/bin/make','CMAKE_CTEST_COMMAND':'/usr/bin/ctest','CMAKE_HOME_DIRECTORY':source.as_posix()}
        cache.update({n+'_DIR':m.SDK+'/'+n for n in ('Qt5','Qt5Core','Qt5Gui','Qt5Widgets','Qt5Test')})
        put(build/'CMakeCache.txt', ''.join(k+':STRING='+v+'\n' for k,v in cache.items()).encode())
        original=path.read_text()
        m.registration(root)
        path.write_text(original.replace((build/'test_gui').as_posix(),'/FAKE-other-run/test_gui'))
        with self.assertRaisesRegex(ValueError,'CTEST_COMMAND'): m.registration(root)
        path.write_text(original)
        put(build/'CTestCustom.cmake',b'# FAKE unexpected configuration')
        with self.assertRaisesRegex(ValueError,'CTEST_LAYOUT'): m.registration(root)

    def reviewExactCases(self):
        for fixture in ('wrong-total','duplicate-case','skipped-case'):
            result, _, _ = self.fast(self.root/fixture, FIX_CTEST=fixture)
            self.rejected(result,'FAST_CASE_MISSING')
        spec=importlib.util.spec_from_file_location('cases',ROOT/'tools/phase02-ctest.py')
        m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
        root=self.root/'FAKE'; cases=(ROOT/'tools/phase02-cases.txt').read_text().splitlines()
        rows=[]
        for i,(name,cmd) in enumerate(m.contracts(root).items()):
            cwd=root/'build'
            if name.startswith('phase2-'): cwd/=name+'-fixtures'
            header=f'{i+1}/{len(m.SUITES)} Testing: {name}\nCommand: '+ ' '.join(json.dumps(c) for c in cmd)+f'\nDirectory: {cwd.as_posix()}\n'
            if name in ('phase2-archive', 'phase2-plan'):
                cls=m.CLASSES[i]
                selected=[c.split('::')[1] for c in cases if c.startswith(cls+'::')]
                output=''.join(c+' (__main__.'+cls+') ... ok\n' for c in selected)+f'Ran {len(selected)} tests in 0.001s\nOK\n'
            else:
                selected=[c for c in cases if c.startswith(m.CLASSES[i]+'::')]
                output=''.join('PASS   : '+c+'\n' for c in selected)+f'Totals: {len(selected)} passed, 0 failed, 0 skipped, 0 blacklisted, 1ms\n'
            rows.append(header+output+'Test Passed.\n')
        text=''.join(rows); m.validate_log(text,'',root,cases)
        for wrong in (text.replace('PASS   : '+cases[0],'SKIP   : '+cases[0],1),text.replace('PASS   : '+cases[0]+'\n','',1),text.replace('PASS   : '+cases[1], 'PASS   : '+cases[0],1)):
            with self.assertRaisesRegex(ValueError,'FAST_CASE_MISSING'): m.validate_log(wrong,'',root,cases)

    def success(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def rejected(self, result, code):
        self.assertNotEqual(result.returncode, 0, "fixture unexpectedly accepted")
        self.assertIn(code, result.stdout + result.stderr, "wrong failure direction/reason")

    def prepare(self, root, mode="ok", copy="ok", mismatch=False):
        source, run, fake, sentinel = asset_tree(root)
        expected = sha(source)
        if mismatch:
            rewrite_same_size(source)
        originals = {p: sha(p) for p in (source, fake, sentinel)}
        result = bash_call(root, run, 'prepare_test_assets "$1" "$2" "$3"',
                           source.as_posix(), expected, (run / "real").as_posix(),
                           FIX_SPACE=mode, FIX_COPY=copy)
        for path, digest in originals.items():
            self.assertEqual(sha(path), digest, f"changed input {path.name}")
        trace = root / "fixture-trace"
        events = trace.read_text().splitlines() if trace.exists() else []
        self.assertFalse(any(x in ("unexpected ssh", "unexpected scp") for x in events))
        return result, run, expected, events

    def assetPreparationRejectsMismatch(self):
        result, run, expected, events = self.prepare(self.root / "mismatch", mismatch=True)
        self.rejected(result, "ASSET_MISMATCH")
        self.assertNotIn("copy", events)
        self.assertFalse((run / "real").exists())
        result, run, expected, events = self.prepare(self.root / "valid")
        self.success(result)
        self.assertIn("copy", events)
        for bundle in ("default", "中文 空格"):
            copies = list((run / "real" / bundle).rglob("*.zip"))
            self.assertEqual(len(copies), 1)
            self.assertEqual(sha(copies[0]), expected)
        self.assertTrue((run / "real/no-package").is_dir())
        self.assertFalse(list((run / "real/no-package").rglob("*.zip")))
        self.assertNotEqual(sha(run / "fake/原始 包.zip"), expected)
        # Hash whitelist before transport even with valid local guard inputs.
        outcome = self.local_test_guard("phase2-archive", asset_hash="a" * 63)
        self.assertNotEqual(outcome.returncode, 0)
        self.assertRegex(outcome.stdout + outcome.stderr, r"ASSET_HASH_INVALID|AssetSha256.*ValidatePattern|AssetSha256.*does not match")

    def assetPreparationRejectsSpaceOrShortWrite(self):
        first, _, _, _ = self.prepare(self.root / "space-first", mode="bytes")
        self.rejected(first, "ASSET_SPACE")
        for mode, copy, code in (("unknown", "ok", "ASSET_SPACE_UNKNOWN"),
                                 ("bytes", "ok", "ASSET_SPACE"),
                                 ("inodes", "ok", "ASSET_INODES"),
                                 ("ok", "short", "ASSET_SHORT_WRITE")):
            with self.subTest(mode=mode, copy=copy):
                result, run, _, events = self.prepare(self.root / (mode + copy), mode, copy)
                self.rejected(result, code)
                self.assertEqual("copy" in events, copy == "short")
                self.assertTrue(any(x.startswith("df ") for x in events), "space probe not reached")
                self.assertFalse((run / "real").exists(), "partial assets remained")
        result, run, _, events = self.prepare(self.root / "enough")
        self.success(result)
        self.assertIn("df -Pk", events)
        self.assertIn("df -Pi", events)
        self.assertLess(events.index("df -Pk"), events.index("copy"))
        self.assertLess(events.index("df -Pi"), events.index("copy"))
        targets = [line.split(":", 2)[-1] for line in events if line.startswith("df-target:")]
        self.assertEqual(len(targets), 2, "probe both bytes and inodes")
        for target in targets:
            # Destination parent already exists before the first write. Never
            # use an unrelated source FS or /tmp to prove destination capacity.
            self.assertEqual((run / target).resolve(), run.resolve())

    def local_test_guard(self, suite, mode="QtOnly", asset_hash="a" * 64, use_host_environment=False):
        repo = self.root / uuid.uuid4().hex
        for name in ("sync.ps1", "build.ps1", "test.ps1", "phase02-common.ps1"):
            put(repo / "tools" / name, (ROOT / "tools" / name).read_bytes())
        run_id = "p2-fixture-" + uuid.uuid4().hex
        run = build_record(repo, run_id)
        trace = repo / "transport-sentinel"
        wrapper = put(repo / "offline-guard.ps1", PS_GUARD.encode())
        pwsh = shutil.which("pwsh")
        self.assertTrue(pwsh, "PowerShell 7 required")
        result = subprocess.run([pwsh, "-NoProfile", "-NonInteractive", "-File", str(wrapper),
                                 "-Entry", str(repo / "tools/test.ps1"), "-Trace", str(trace),
                                 "-RunId", run_id, "-Hash", asset_hash, "-Suite", suite, "-Mode", mode]
                                + (["-UseHostEnvironment"] if use_host_environment else []),
                                cwd=repo, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=15)
        self.assertFalse(trace.exists(), "local negative reached transport sentinel")
        self.assertFalse((run / "test").exists())
        return result

    def fast(self, root, suite="phase2-archive", **env):
        run = root / "FAKE run"
        (run / "build").mkdir(parents=True)
        (run / "test").mkdir()
        pointer = put(root / "phase2-final-run.txt", b"FAKE prior pointer - do not change\n")
        previous = sha(pointer)
        result = bash_call(root, run, 'run_ctest_checked "$1"', suite, **env)
        self.assertEqual(sha(pointer), previous)
        self.assertEqual(list(root.rglob("phase2-final-run.txt")), [pointer])
        trace = root / "fixture-trace"
        return result, run, trace.read_text() if trace.exists() else ""

    def fastSuiteRejectsUnknownAndEmpty(self):
        # Legacy tool runs CTest even if selection is empty; this is the first RED assertion.
        result, _, _ = self.fast(self.root / "empty-first", FIX_CTEST="empty-run")
        self.rejected(result, "FAST_SUITE_EMPTY")
        for suite in ("phase2-unknown", "phase2-.*", "Phase2-archive"):
            with self.subTest(suite=suite):
                # PowerShell must reject before transport; either explicit stable reason
                # or a parameter-binding ValidateSet error naming FastSuite (choose one).
                outcome = self.local_test_guard(suite)
                self.assertNotEqual(outcome.returncode, 0)
                self.assertRegex(outcome.stdout + outcome.stderr, r"FAST_SUITE_UNKNOWN|FastSuite.*ValidateSet|FastSuite.*does not belong")
        for phase in ("empty-list", "duplicate-list", "empty-run", "missing-case", "skipped-case"):
            with self.subTest(phase=phase):
                result, run, trace = self.fast(self.root / phase, FIX_CTEST=phase)
                self.rejected(result, {"empty-list": "FAST_SUITE_EMPTY", "duplicate-list": "FAST_SUITE_NOT_UNIQUE",
                                       "empty-run": "FAST_SUITE_EMPTY", "missing-case": "FAST_CASE_MISSING",
                                       "skipped-case": "FAST_CASE_MISSING"}[phase])
                if phase.endswith("-list"):
                    self.assertNotIn("--output-on-failure", trace)
                else:
                    self.assertIn("--output-on-failure", trace)
                self.assertNotIn("unexpected ssh", trace)
                self.assertFalse((run / "test.ok").exists())
        result, run, trace = self.fast(self.root / "valid")
        self.success(result)
        self.assertIn("ctest:1:--output-on-failure -V -R ^phase2-archive$", trace)
        self.assertEqual(len(re.findall(r"^archiveFixtureIsolation \([^\n]+\) \.\.\. ok$",
                                        (run / "test/ctest.log").read_text(), re.MULTILINE)), 1)

    def fastSuiteCannotSealFull(self):
        result, run, trace = self.fast(self.root / "fast-first", GPU_PHASE2_FAST="stale-inherited")
        self.success(result)
        self.assertIn("FAST_ONLY", result.stdout + (run / "test/ctest-console.log").read_text())
        for mode in ("Full", "Real"):
            self.rejected(self.local_test_guard("phase2-archive", mode), "FAST_MODE_QTONLY")
        result, run, trace = self.fast(self.root / "fast", GPU_PHASE2_FAST="stale-inherited")
        self.success(result)
        self.assertIn("ctest:1:", trace)
        self.assertIn("FAST_ONLY", (run / "test/ctest-console.log").read_text() + result.stdout)
        self.assertFalse((run / "test.ok").exists())
        self.assertFalse((run / "test/test.ok").exists())
        # Full-mode environment reset needs a real full log and old suite guards;
        # deliberately empty fixture must NOT pass as full, even with inherited FAST.
        result, run, trace = self.fast(self.root / "full", suite="", GPU_PHASE2_FAST="1", FIX_CTEST="empty-run")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ctest:unset:--output-on-failure -V", trace)
        self.assertNotIn(" -R ", trace)
        self.assertFalse((run / "test.ok").exists())


def load_tests(loader, tests, pattern):
    return unittest.TestSuite(ToolsTest(name) for name in CASES)


if __name__ == '__main__':
    unittest.main(verbosity=2)
