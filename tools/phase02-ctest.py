"""Validate the supported single-directory CTest registration and actual case results."""
from collections import Counter
from pathlib import Path
import os
import re
import shlex
import sys

SUITES = ('phase1-gui', 'phase1-system', 'phase1-backend', 'phase1-log', 'phase2-archive', 'phase2-backend', 'phase2-plan')
CLASSES = ('GuiTest', 'SystemTest', 'BackendTest', 'LogTest', 'ArchiveTest', 'PreflightBackendTest', 'PlanTest')
SDK_ROOT = os.environ.get('GPU_QT_SDK_ROOT') or str(Path.home() / 'work/gpu-maintenance-tool/sdk/qt5-5.12.12-update6/root')
SDK = (Path(SDK_ROOT).resolve() / 'usr/lib/x86_64-linux-gnu/cmake').as_posix()


def contracts(root):
    build = (root / 'build').as_posix()
    source = (root / 'source').as_posix()
    commands = [[build + '/' + binary] for binary in ('test_gui', 'test_system', 'test_backend', 'test_log')]
    commands += [['/usr/bin/python3', '-I', '-B', source + '/tests/test_preflight_archive.py', '-v'],
                 [build + '/test_preflight_backend'],
                 ['/usr/bin/python3', '-I', '-B', source + '/tests/test_preflight_plan.py', '-v']]
    return dict(zip(SUITES, commands))


def registration(root):
    if (not Path(SDK_ROOT).is_absolute() or ';' in SDK_ROOT or (os.name != 'nt' and ':' in SDK_ROOT)
            or any(ord(c) < 32 for c in SDK_ROOT)):
        raise ValueError('CMAKE_CACHE_SELECTION')
    build = root / 'build'
    # This CMake project has no subdirectory/include registrations or dashboard config.
    # Refuse unsupported layouts rather than executing a CMake script to discover them.
    for name in ('CTestTestfile.cmake', 'CTestCustom.cmake', 'CTestConfiguration.ini', 'DartConfiguration.tcl'):
        matches = list(build.rglob(name))
        if matches != ([build/name] if name == 'CTestTestfile.cmake' else []):
            raise ValueError('CTEST_LAYOUT')
    expected = contracts(root)
    commands, props = {}, {}
    for line in (build/'CTestTestfile.cmake').read_text(encoding='utf-8').splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        m = re.fullmatch(r'(add_test|set_tests_properties)\((.*)\)', line)
        if not m:
            raise ValueError('CTEST_REGISTRATION')
        name, *args = shlex.split(m[2])
        if name not in expected:
            raise ValueError('CTEST_REGISTRATION')
        if m[1] == 'add_test':
            if name in commands or args != expected[name]:
                raise ValueError('CTEST_COMMAND')
            commands[name] = args
        else:
            if name in props or not args or args.pop(0) != 'PROPERTIES' or len(args)%2:
                raise ValueError('CTEST_PROPERTIES')
            values = dict(zip(args[::2], args[1::2]))
            if len(values)*2 != len(args):
                raise ValueError('CTEST_PROPERTIES')
            trace = values.pop('_BACKTRACE_TRIPLES', '')
            if not re.fullmatch(re.escape((root/'source/CMakeLists.txt').as_posix()) + r';\d+;add_test;' + re.escape((root/'source/CMakeLists.txt').as_posix()) + r';0;', trace):
                raise ValueError('CTEST_PROPERTIES')
            want = {'LABELS': 'phase1-log' if name == 'phase1-log' else name.split('-')[0]+'-fast', 'TIMEOUT': '45' if name == 'phase1-log' else '180' if name == 'phase2-backend' else '30'}
            if name not in ('phase2-archive', 'phase2-plan'):
                want['ENVIRONMENT'] = 'QT_QPA_PLATFORM=offscreen'
            if name.startswith('phase2-'):
                want['WORKING_DIRECTORY'] = (build/(name+'-fixtures')).as_posix()
            if values != want:
                raise ValueError('CTEST_PROPERTIES')
            props[name] = values
    if list(commands) != list(SUITES) or set(props) != set(SUITES):
        raise ValueError('CTEST_REGISTRATION')
    cache = {}
    for line in (build/'CMakeCache.txt').read_text(encoding='utf-8').splitlines():
        m = re.fullmatch(r'([A-Za-z_][A-Za-z0-9_]*):[^=]+=(.*)', line)
        if m:
            if m[1] in cache:
                raise ValueError('CMAKE_CACHE_DUPLICATE')
            cache[m[1]] = m[2]
    wanted = {'CMAKE_CXX_COMPILER':'/usr/bin/c++', 'CMAKE_MAKE_PROGRAM':'/usr/bin/make', 'CMAKE_CTEST_COMMAND':'/usr/bin/ctest', 'CMAKE_HOME_DIRECTORY':(root/'source').as_posix()}
    wanted.update({name+'_DIR': SDK+'/'+name for name in ('Qt5','Qt5Core','Qt5Gui','Qt5Widgets','Qt5Test')})
    if any(cache.get(k) != v for k,v in wanted.items()):
        raise ValueError('CMAKE_CACHE_SELECTION')


def validate_log(text, suite, root, cases):
    wanted = (suite,) if suite else SUITES
    sections = re.split(r'^\d+/\d+ Testing: ([^\r\n]+)\r?$', text, flags=re.M)
    if tuple(sections[1::2]) != wanted:
        raise ValueError('CTEST_LOG_SUITE')
    commands = contracts(root)
    for name, section in zip(sections[1::2], sections[2::2]):
        cmd = re.findall(r'^Command: (.*)$', section, re.M)
        dirs = re.findall(r'^Directory: (.*)$', section, re.M)
        cwd = root/'build'
        if name.startswith('phase2-'):
            cwd /= name+'-fixtures'
        if len(cmd) != 1 or shlex.split(cmd[0]) != commands[name] or dirs != [cwd.as_posix()] or section.count('Test Passed.') != 1:
            raise ValueError('CTEST_LOG_COMMAND')
        if name in ('phase2-archive', 'phase2-plan'):
            cls = CLASSES[SUITES.index(name)]
            expected = Counter(c.split('::')[1] for c in cases if c.startswith(cls+'::'))
            rows = Counter(re.findall(r'^(\w+) \(__main__\.' + cls + r'\) \.\.\. ok$', section, re.M))
            if not expected or rows != expected or len(re.findall(r'^Ran %d tests? in [0-9.]+s$' % sum(expected.values()), section, re.M)) != 1 or len(re.findall(r'^OK$', section, re.M)) != 1 or re.search(r'^(FAIL|ERROR|SKIP)', section, re.M):
                raise ValueError('FAST_CASE_MISSING')
        else:
            cls = CLASSES[SUITES.index(name)]
            expected = Counter(c for c in cases if c.startswith(cls+'::'))
            rows = Counter(re.findall(r'^PASS\s+: (\S+)$', section, re.M))
            if not expected or rows != expected or re.search(r'^(FAIL|SKIP|XFAIL|XPASS|QSKIP|BLACKLIST)', section, re.M) or len(re.findall(r'^Totals: %d passed, 0 failed, 0 skipped, 0 blacklisted, \d+ms$' % sum(expected.values()), section, re.M)) != 1:
                raise ValueError('FAST_CASE_MISSING')


if __name__ == '__main__':
    try:
        root = Path.cwd()
        if sys.argv[1:] == ['registration']:
            registration(root)
        elif len(sys.argv) in (4,5) and sys.argv[1] == 'log':
            cases = (Path(sys.argv[4]) if len(sys.argv)==5 else root/'source/tools/phase02-cases.txt').read_text(encoding='utf-8').splitlines()
            validate_log(Path(sys.argv[3]).read_text(encoding='utf-8'), sys.argv[2], root, cases)
        else:
            raise ValueError('CTEST_ARGUMENTS')
    except (OSError, ValueError) as exc:
        print(str(exc) if isinstance(exc, ValueError) else 'CTEST_IO_ERROR', file=sys.stderr)
        sys.exit(1)
