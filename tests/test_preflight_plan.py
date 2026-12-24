"""只读原生版本与安装动作验证；模拟查询结果与实测分开。"""
import base64
import importlib.util
import hashlib
import io
import json
import os
import shutil
import shlex
import stat
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


spec = importlib.util.spec_from_file_location(
    'preflight', Path(__file__).resolve().parents[1] / 'src/backend/driver/preflight.py')
helper = importlib.util.module_from_spec(spec)
spec.loader.exec_module(helper)
INSTALLER = Path(__file__).resolve().parents[1] / 'install.sh'


def shell(body, *args, input=None):
    # 只加载生产脚本的业务函数，测试入口不运行 main 或真实安装。
    return subprocess.run(['/bin/bash', '--noprofile', '--norc', '-c', 'source "$1"; shift\n' + body,
                           'FAKE-plan', str(INSTALLER), *args], input=input, capture_output=True, timeout=10,
                          env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C', 'HOME': str(Path.cwd())})


def action(name, arch='amd64', target='1.0', setup='', *args):
    result = shell(setup + '\nMODE=check; GUI_BLOCKED=0; name=$1; pkg_arch=$2; version=$3\n'
                   'gui_component_action\nprintf "%s\\t%s\\t%s\\t%s\\t%s\\t%s\\n" '
                   '"$current" "$row_state" "$held" "$requires_reinstall" "$action" "$GUI_BLOCKED"',
                   name, arch, target, *args)
    if result.returncode:
        raise AssertionError(result.stderr)
    current, state, held, repair, operation, blocked = result.stdout.decode('utf-8').rstrip('\n').split('\t')
    return current, state, int(held), int(repair), operation, int(blocked)


def fake_action(current='1.0', status='install ok installed', abbrev='ii ', target='1.0', arch='amd64', rc=0, output=None, setup=''):
    name = helper.COMPONENTS[0]
    if output is None:
        output = '\t'.join((name, arch, abbrev, status, current))
    return action(name, 'amd64', target, 'fixture_output=$4; fixture_rc=$5\n'
                  'dpkg-query() { printf "%s" "$fixture_output"; return "$fixture_rc"; }\n' + setup, output, str(rc))


def validate(rows, output, reinstall=False):
    def array(name, values):
        return name + '=(' + ' '.join(shlex.quote(value) for value in values) + ')\n'
    actions = {'install': '新装', 'upgrade': '升级', 'repair': '修复', 'reinstall': '重装', 'unchanged': '跳过'}
    body = (array('NAMES', (row['name'] for row in rows))
            + array('VERSIONS', (row['target'] for row in rows))
            + array('ARCHITECTURES', (row['architecture'] for row in rows))
            + array('ACTIONS', (actions[row['action']] for row in rows))
            + array('APT_CURRENT', (row['current'] if row['state'] in ('installed', 'partial') else '' for row in rows)))
    return shell(body + 'NEEDS_REINSTALL=$2\nvalidate_gui_simulation "$1"', output.decode('ascii'), str(int(reinstall)))


def apt_fixture(root):
    # 所有 APT 输入、缓存和状态都使用独立私有目录。
    for name in ('parts', 'sources.d', 'lists', 'archives', 'preferences.d'):
        (root / name).mkdir()
    for name in ('status', 'sources.list', 'preferences'):
        (root / name).write_text('')
    config = root / 'apt.conf'
    config.write_text('\n'.join('%s "%s";' % (key, value) for key, value in {
        'Dir::Etc::parts': root / 'parts', 'Dir::Etc::main': root / 'unused.conf',
        'Dir::Etc::sourcelist': root / 'sources.list', 'Dir::Etc::sourceparts': root / 'sources.d',
        'Dir::Etc::preferences': root / 'preferences', 'Dir::Etc::preferencesparts': root / 'preferences.d',
        'Dir::State::status': root / 'status', 'Dir::State::lists': root / 'lists',
        'Dir::Cache::archives': root / 'archives', 'Dir::Cache::pkgcache': '', 'Dir::Cache::srcpkgcache': '',
        'APT::Architecture': 'amd64', 'APT::Get::AllowUnauthenticated': 'false', 'APT::Get::Simulate': 'true',
    }.items()) + '\n')
    return config, {'PATH': '/usr/bin:/bin', 'LC_ALL': 'C', 'HOME': str(root), 'APT_CONFIG': str(config)}


class PlanTest(unittest.TestCase):
    def dpkgQueryExitMatrix(self):
        absent = 'dpkg-query: no packages found matching ' + helper.COMPONENTS[0]
        self.assertEqual(fake_action(rc=1, output=absent), ('', 'absent', 0, 0, '新装', 0))
        for rc, response in ((1, ''), (2, absent), (0, ''), (0, 'FAKE warning')):
            with self.subTest(rc=rc, response=response):
                self.assertEqual(fake_action(rc=rc, output=response), ('', 'unknown', 0, 0, '未知', 1))
        for abbrev, status, expected in (
                ('ii ', 'install ok installed', ('1.0', 'installed', 0, 0, '跳过', 0)),
                ('hi ', 'hold ok installed', ('1.0', 'installed', 1, 0, '跳过', 1)),
                ('rc ', 'deinstall ok config-files', ('1.0', 'residual', 0, 0, '新装', 0)),
                ('iU ', 'install ok unpacked', ('1.0', 'partial', 0, 0, '修复', 0)),
                ('iF ', 'install ok half-configured', ('1.0', 'partial', 0, 0, '修复', 0)),
                ('iW ', 'install ok triggers-awaited', ('1.0', 'partial', 0, 0, '修复', 0)),
                ('it ', 'install ok triggers-pending', ('1.0', 'partial', 0, 0, '修复', 0)),
                ('iH ', 'install ok half-installed', ('1.0', 'partial', 0, 1, '修复', 0)),
                ('iHR', 'install reinstreq half-installed', ('1.0', 'partial', 0, 1, '修复', 0))):
            with self.subTest(abbrev=abbrev):
                self.assertEqual(fake_action(status=status, abbrev=abbrev), expected)
        self.assertEqual(fake_action(arch='all'), ('', 'unknown', 0, 0, '未知', 1))
        self.assertEqual(fake_action(abbrev='rc '), ('', 'unknown', 0, 0, '未知', 1))
        self.assertEqual(fake_action(current='', status='unknown ok not-installed', abbrev='un '),
                         ('', 'absent', 0, 0, '新装', 0))

    def nativeStatusFixture(self):
        name = helper.COMPONENTS[0]
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
            status_file = Path(tmp) / 'status'
            (Path(tmp) / 'updates').mkdir()
            for status, expected in (
                    ('install ok installed', ('1.0', 'installed', 0, 0, '跳过', 0)),
                    ('hold ok installed', ('1.0', 'installed', 1, 0, '跳过', 1)),
                    ('deinstall ok config-files', ('1.0', 'residual', 0, 0, '新装', 0)),
                    ('install ok unpacked', ('1.0', 'partial', 0, 0, '修复', 0)),
                    ('install reinstreq half-installed', ('1.0', 'partial', 0, 1, '修复', 0))):
                with self.subTest(status=status):
                    status_file.write_text('Package: %s\nStatus: %s\nArchitecture: amd64\nVersion: 1.0\nMaintainer: FAKE\nDescription: FAKE status fixture\n\n' % (name, status))
                    self.assertEqual(action(name, 'amd64', '1.0',
                        'dpkg-query() { /usr/bin/dpkg-query --admindir="$db" "$@"; }\ndb=$4', tmp), expected)

    def nativeCurrentVersions(self):
        for name in helper.COMPONENTS:
            with self.subTest(name=name):
                observed = subprocess.run(['/usr/bin/dpkg-query', '-W', '-f=${Version}\n', name],
                                          capture_output=True, text=True, timeout=5)
                current, state, held, repair, _, _ = action(name, 'all' if name == 'mwv207-dkms' else 'amd64')
                if observed.returncode == 0:
                    self.assertEqual(current, observed.stdout.strip())
                    self.assertIn(state, ('installed', 'partial', 'residual', 'absent'))
                else:
                    self.assertEqual(observed.returncode, 1)
                    self.assertEqual(observed.stdout, '')
                    self.assertEqual((current, state, held, repair), ('', 'absent', 0, 0))

    def debianVersionCompare(self):
        for current, target, expected in (('1:1.0', '2.0', '降级'), ('1.0~rc1', '1.0', '升级'),
                                           ('1.01', '1.1', '跳过'), ('1.0-1', '1.0-2', '升级')):
            with self.subTest(current=current, target=target):
                self.assertEqual(fake_action(current=current, target=target)[4], expected)
        self.assertEqual(fake_action(current='')[1:], ('unknown', 0, 0, '未知', 1))

    def componentActionMatrix(self):
        for current, status, abbrev, expected in (
                ('', 'unknown ok not-installed', 'un ', '新装'),
                ('2.0', 'deinstall ok config-files', 'rc ', '新装'),
                ('1.0', 'install ok installed', 'ii ', '跳过'),
                ('0.9', 'install ok installed', 'ii ', '升级'),
                ('2.0', 'install ok installed', 'ii ', '降级'),
                ('1.0', 'install ok unpacked', 'iU ', '修复'),
                ('1.0', 'hold ok installed', 'hi ', '跳过'),
                ('0.9', 'hold ok installed', 'hi ', '冲突')):
            with self.subTest(current=current, status=status):
                row = fake_action(current, status, abbrev)
                self.assertEqual(row[0], current)
                self.assertEqual(row[4], expected)

    def heldAndDowngradeBlock(self):
        self.assertEqual(fake_action(current='2.0')[4:], ('降级', 1))
        self.assertEqual(fake_action(status='hold ok installed', abbrev='hi ')[4:], ('跳过', 1))
        self.assertEqual(fake_action(current='0.9', status='hold ok installed', abbrev='hi ')[4:], ('冲突', 1))
        self.assertEqual(fake_action(status='install reinstreq half-installed', abbrev='iHR')[3:], (1, '修复', 0))

    def reinstallAllExplicitTargets(self):
        failed = fake_action(status='install ok half-installed', abbrev='iH ',
                             setup='dpkg() { case "$1" in --compare-versions) return 2;; *) command /usr/bin/dpkg "$@";; esac; }')
        self.assertEqual(failed, ('1.0', 'partial', 0, 1, '未知', 1))
        setup = 'NEEDS_REINSTALL=1; FILES=(one two three); TO_INSTALL=(one); ACTIONS=(修复 跳过 跳过)\n'
        gui = shell(setup + 'MODE=check; apply_reinstall_policy')
        self.assertEqual(gui.returncode, 1)
        self.assertIn('全组重装'.encode(), gui.stderr)
        cli = shell(setup + 'MODE=cli; apply_reinstall_policy; printf "%s\\n" "${ACTIONS[*]}" "${APT_OPTIONS[*]}" "${TO_INSTALL[*]}"')
        self.assertEqual(cli.returncode, 0, cli.stderr)
        self.assertEqual(cli.stdout.decode().splitlines(), ['修复 重装 重装', '--no-remove --reinstall', 'one two three'])

    def nativeDependencyResolution(self):
        with tempfile.TemporaryDirectory(prefix='FAKE-dep-', dir=Path.cwd()) as tmp:
            root = Path(tmp)
            _, env = apt_fixture(root)
            package = root / 'pkg'
            (package / 'DEBIAN').mkdir(parents=True)
            status = 'Package: fake-library\nStatus: install ok installed\nArchitecture: all\nVersion: 1.1\nMaintainer: FAKE\nDescription: FAKE fixture\n\n'
            (root / 'status').write_text(status)
            target = str(root / 'driver.deb')
            row = dict(name='fake-driver', target='1.0', current='', state='absent', architecture='all', action='install')
            for relation, passes in (('Depends: fake-library (>= 1.0) | fake-alternative', True),
                                     ('Depends: fake-library (>= 2.0) | fake-alternative', False),
                                     ('Conflicts: fake-library', False)):
                with self.subTest(relation=relation):
                    (package / 'DEBIAN' / 'control').write_text('Package: fake-driver\nVersion: 1.0\nArchitecture: all\nMaintainer: FAKE\nDescription: FAKE driver\n' + relation + '\n')
                    subprocess.run(['/usr/bin/dpkg-deb', '--build', str(package), target], env=env, check=True, capture_output=True, timeout=5)
                    result = subprocess.run(['/usr/bin/apt-get', '--simulate', '--no-remove', '--no-download', 'install', '--', target], env=env, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode == 0, passes, result.stdout + result.stderr)
                    if passes:
                        self.assertEqual(validate([row], result.stdout).returncode, 0, result.stdout)
                    self.assertEqual((root / 'status').read_text(), status)
            # 私有合成索引中的可用依赖必须进入 APT 计划，而不是被笼统阻断。
            # 这只验证求解与预览，不将合成索引作为软件源认证证据。
            import apt_pkg
            repo = root / 'FAKE-repo'
            repo.mkdir()
            (root / 'sources.list').write_text('deb file:' + str(repo) + ' ./\n')
            index = root / 'lists' / (apt_pkg.uri_to_filename('file:' + str(repo) + '/./Packages'))
            index.write_text('Package: fake-library\nVersion: 2.0\nArchitecture: all\nMaintainer: FAKE\n'
                             'Description: FAKE available dependency\nFilename: ./fake-library.deb\nSize: 1024\n\n')
            (package / 'DEBIAN' / 'control').write_text(
                'Package: fake-driver\nVersion: 1.0\nArchitecture: all\nMaintainer: FAKE\n'
                'Description: FAKE driver\nDepends: fake-library (>= 2.0)\n')
            subprocess.run(['/usr/bin/dpkg-deb', '--build', str(package), target], env=env,
                           check=True, capture_output=True, timeout=5)
            for existing, expected in ((status, b'Inst fake-library [1.1] (2.0 '),
                                       ('', b'Inst fake-library (2.0 ')):
                with self.subTest(existing_dependency=bool(existing)):
                    (root / 'status').write_text(existing)
                    result = subprocess.run(['/usr/bin/apt-get', '--simulate', '--no-remove', '--no-download',
                                             'install', '--', target], env=env, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(expected, result.stdout)
                    self.assertIn(b'Conf fake-library (2.0 ', result.stdout)
                    self.assertEqual(validate([row], result.stdout).returncode, 0, result.stdout)
                    self.assertEqual((root / 'status').read_text(), existing)
            # 合成依赖包仅供只读身份核验，不执行下载或 DPKG。
            (package / 'DEBIAN' / 'control').write_text(
                'Package: fake-library\nVersion: 2.0\nArchitecture: all\nMaintainer: FAKE\nDescription: FAKE dependency\n')
            dependency = str(repo / 'fake-library.deb')
            subprocess.run(['/usr/bin/dpkg-deb', '--build', str(package), dependency], env=env,
                           check=True, capture_output=True, timeout=5)
            simulation = ('0 upgraded, 2 newly installed, 0 to remove and 0 not upgraded.\n'
                          'Inst fake-library (2.0 FAKE-source [all])\n'
                          'Inst fake-driver (1.0 local-deb [all])\n'
                          'Conf fake-library (2.0 FAKE-source [all])\n'
                          'Conf fake-driver (1.0 local-deb [all])\n')
            hook = ('VERSION 3\n\n'
                    'fake-library - - none < 2.0 all none ' + dependency + '\n'
                    'fake-driver - - none < 1.0 all none ' + target + '\n'
                    'fake-library - - none < 2.0 all none **CONFIGURE**\n'
                    'fake-driver - - none < 1.0 all none **CONFIGURE**\n')
            files = {'fake-driver': target}
            self.assertTrue(helper.local_transaction_matches(simulation, hook, files))
            dependency_hash = hashlib.sha256(Path(dependency).read_bytes()).hexdigest()
            self.assertTrue(helper.local_transaction_matches(simulation, hook, files, {'fake-library': dependency_hash}))
            self.assertFalse(helper.local_transaction_matches(simulation, hook, files, {'fake-library': '0'*64}))
            self.assertFalse(helper.local_transaction_matches(simulation, hook, files, {}))
            self.assertFalse(helper.local_transaction_matches(simulation, hook.replace('2.0 all', '2.1 all'), files))
            self.assertFalse(helper.local_transaction_matches(simulation, hook.replace(dependency, target), files))
            self.assertFalse(helper.local_transaction_matches(simulation.replace('FAKE-source', 'local-deb'), hook, files))
            self.assertFalse(helper.local_transaction_matches(simulation, hook.rsplit('\n', 2)[0] + '\n', files))
            self.assertFalse(helper.local_transaction_matches(simulation + 'W: FAKE warning\n', hook, files))
            self.assertFalse(helper.local_transaction_matches(simulation + 'E: FAKE error\n', hook, files))
            # 原生 APT 必须拒绝未认证的软件源依赖；仅 file: 合成索引，且禁止实际 DPKG。
            content = Path(dependency).read_bytes()
            index.write_text('Package: fake-library\nVersion: 2.0\nArchitecture: all\nMaintainer: FAKE\n'
                             'Description: FAKE available dependency\nFilename: ./fake-library.deb\n'
                             'Size: %d\nSHA256: %s\n\n' % (len(content), hashlib.sha256(content).hexdigest()))
            for directory_name in ('state', 'cache', 'log', 'archives/partial'):
                (root / directory_name).mkdir()
            (root / 'extended_states').write_text('')
            with (root / 'apt.conf').open('a') as stream:
                for key, value in {'Dir::State': root / 'state', 'Dir::State::extended_states': root / 'extended_states',
                                   'Dir::Cache': root / 'cache', 'Dir::Log': root / 'log',
                                   'DPkg::Run-Directory': root, 'Dir::Bin::dpkg': '/bin/false',
                                   'APT::Get::Simulate': 'false', 'Debug::NoLocking': 'true'}.items():
                    stream.write('%s "%s";\n' % (key, value))
            result = subprocess.run(['/usr/bin/apt-get', '--assume-yes', '--no-remove', 'install', '--', target],
                                    env=env, capture_output=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b'unauthenticated', result.stdout + result.stderr)
            self.assertEqual((root / 'status').read_bytes(), b'')

    def nativeSimulationObservation(self):
        rows = [
            {'name': 'mwv207-dev', 'current': '1.0', 'target': '1.2', 'state': 'installed', 'architecture': 'amd64', 'action': 'upgrade'},
            {'name': 'mwv207-dkms', 'current': '', 'target': '1.2', 'state': 'absent', 'architecture': 'all', 'action': 'install'},
            {'name': 'mwv207-vaapi', 'current': '1.0', 'target': '1.0', 'state': 'installed', 'architecture': 'amd64', 'action': 'unchanged'},
        ]
        # 明确为合成输出，不启动真实包管理操作。
        output = (b'1 upgraded, 1 newly installed, 0 to remove and 0 not upgraded.\n'
                  b'Inst mwv207-dev [1.0] (1.2 local-deb [amd64])\n'
                  b'Inst mwv207-dkms (1.2 local-deb [all])\n'
                  b'Conf mwv207-dev (1.2 local-deb [amd64])\n'
                  b'Conf mwv207-dkms (1.2 local-deb [all])\n')
        self.assertEqual(validate(rows, output).returncode, 0)
        for invalid in (output + b'Warning: FAKE warning\n',
                        output.replace(b'0 to remove', b'1 to remove'),
                        output.replace(b'0 to remove', b'1 downgraded, 0 to remove'),
                        output + b'Inst mwv207-vaapi [1.0] (1.0 local-deb [amd64])\n',
                        output + b'Remv fake-library [1.0]\n',
                        output.replace(b'1.2 local-deb', b'1.3 local-deb'),
                        output.replace(b'local-deb', b'FAKE-repo'),
                        output.replace(b'[amd64]', b'[all]'),
                        output + b'Inst fake-library (1.0 FAKE [all])\n',
                        output + b'Conf mwv207-dev (1.2 local-deb [amd64])\n',
                        output.replace(b'1 upgraded', b'2 upgraded')):
            with self.subTest(output=invalid):
                self.assertNotEqual(validate(rows, invalid).returncode, 0)
        # 原生额外依赖动作只有在完整 Inst/Conf 及摘要计数一致时可供预览；仍不代表可信授权。
        additional = output.replace(b'1 newly installed', b'2 newly installed') + b'Inst fake-library (1.0 FAKE [all])\nConf fake-library (1.0 FAKE [all])\n'
        self.assertEqual(validate(rows, additional).returncode, 0)
        self.assertNotEqual(validate(rows, additional.replace(b'FAKE [all]', b'local-deb [all]')).returncode, 0)
        repair = [dict(rows[0], action='repair', state='partial', target='1.0'), rows[1], rows[2]]
        configure_only = (b'0 upgraded, 1 newly installed, 0 to remove and 0 not upgraded.\n'
                          b'Inst mwv207-dkms (1.2 local-deb [all])\n'
                          b'Conf mwv207-dev (1.0 local-deb [amd64])\n'
                          b'Conf mwv207-dkms (1.2 local-deb [all])\n')
        self.assertEqual(validate(repair, configure_only).returncode, 0)
        self.assertNotEqual(validate([dict(repair[0], current='0.9'), *repair[1:]], configure_only).returncode, 0)
        self.assertNotEqual(validate(repair, configure_only, reinstall=True).returncode, 0)

    def nativeAptSimulationFixture(self):
        # 仅使用合成空包和私有空数据库，不读取系统软件源或执行安装。
        with tempfile.TemporaryDirectory(prefix='FAKE-apt-', dir=Path.cwd()) as tmp:
            root = Path(tmp)
            config, env = apt_fixture(root)
            rows, paths = [], []
            for name in helper.COMPONENTS:
                package = root / name
                (package / 'DEBIAN').mkdir(parents=True)
                (package / 'DEBIAN' / 'control').write_text(
                    'Package: %s\nVersion: 1.0\nArchitecture: all\nMaintainer: FAKE\nDescription: FAKE simulation fixture\n' % name)
                path = str(root / (name + '.deb'))
                subprocess.run(['/usr/bin/dpkg-deb', '--build', str(package), path], env=env,
                               check=True, capture_output=True, timeout=5)
                rows.append({'name': name, 'current': '', 'target': '1.0', 'state': 'absent',
                             'architecture': 'all', 'action': 'install'})
                paths.append(path)
            command = ['/usr/bin/apt-get', '--simulate', '--no-remove', '--no-download', 'install', '--']
            output = subprocess.run(command + paths, env=env, capture_output=True, timeout=10)
            self.assertEqual(output.returncode, 0, (output.stdout, output.stderr))
            self.assertEqual(validate(rows, output.stdout).returncode, 0, (output.stdout, output.stderr))
            self.assertEqual((root / 'status').read_bytes(), b'')
            # 原生 APT 在缺少显式目标时虽可返回成功，但判定不得接受。
            missing = subprocess.run(command + paths[:-1], env=env, capture_output=True, timeout=10)
            self.assertEqual(missing.returncode, 0, (missing.stdout, missing.stderr))
            self.assertNotEqual(validate(rows, missing.stdout).returncode, 0)
            self.assertEqual((root / 'status').read_bytes(), b'')
            # FAKE：混合升级、新装、正常同版；真实 APT 必须保持同版包不动。
            unchanged, upgrade, install = rows
            unchanged.update(current='1.0', state='installed', action='unchanged')
            upgrade.update(current='0.9', state='installed', action='upgrade')
            status = ''.join('Package: %s\nStatus: install ok installed\nArchitecture: all\nVersion: %s\nMaintainer: FAKE\nDescription: FAKE fixture\n\n' %
                             (row['name'], row['current']) for row in (unchanged, upgrade))
            (root / 'status').write_text(status)
            mixed = subprocess.run(command + [unchanged['name'] + '=1.0', paths[1], paths[2]],
                                   env=env, capture_output=True, timeout=10)
            self.assertEqual(mixed.returncode, 0, (mixed.stdout, mixed.stderr))
            self.assertEqual(validate(rows, mixed.stdout).returncode, 0, (mixed.stdout, mixed.stderr))
            self.assertEqual((root / 'status').read_text(), status)
            # 使用只返回拒绝的隔离 hook 观察实际 APT 事务，DPKG 固定为 /bin/false。
            hook = root / 'observe'
            capture = root / 'hook-info'
            hook.write_text('#!/bin/sh\ncat > "' + str(capture) + '"\nexit 1\n')
            hook.chmod(0o700)
            for name in ('state', 'cache', 'log'):
                (root / name).mkdir()
            (root / 'extended_states').write_text('')
            with config.open('a') as stream:
                for key, value in {'Dir::State': root / 'state', 'Dir::State::extended_states': root / 'extended_states',
                                   'Dir::Cache': root / 'cache', 'Dir::Log': root / 'log',
                                   'Dir::Bin::dpkg': '/bin/false', 'DPkg::Run-Directory': root,
                                   'APT::Get::Simulate': 'false', 'Debug::NoLocking': 'true'}.items():
                    stream.write('%s "%s";\n' % (key, value))
                stream.write('DPkg::Pre-Install-Pkgs {"%s";};\nDPkg::Tools::options::%s::Version "3";\n' % (hook, hook))
            result = subprocess.run(['/usr/bin/apt-get', '--assume-yes', '--no-remove', 'install', '--',
                                     unchanged['name'] + '=1.0', paths[1], paths[2]],
                                    env=env, capture_output=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertTrue(capture.is_file(), result.stderr)
            simulation = mixed.stdout.decode('ascii')
            actual = capture.read_text()
            self.assertIn('VERSION 3\n', actual)
            associations = dict(zip((row['name'] for row in rows), paths))
            self.assertTrue(helper.local_transaction_matches(simulation, actual, associations), actual.split('\n\n')[-1])
            self.assertFalse(helper.local_transaction_matches(simulation, actual, {**associations, rows[1]['name']: paths[0]}))
            self.assertFalse(helper.local_transaction_matches(simulation.replace('1.0 local-deb', '1.1 local-deb'), actual, associations))
            self.assertFalse(helper.local_transaction_matches(simulation, actual.replace('**CONFIGURE**', '**REMOVE**', 1), associations))
            self.assertFalse(helper.local_transaction_matches(simulation, actual.replace('VERSION 3', 'VERSION 2', 1), associations))
            self.assertFalse(helper.local_transaction_matches(simulation, actual.rsplit('\n', 2)[0] + '\n', associations))
            self.assertEqual((root / 'status').read_text(), status)
            # 复用真实 hook 输出，验证确认时文件及状态摘要，不执行任何 DPKG。
            digest = lambda path: hashlib.sha256(Path(path).read_bytes()).hexdigest()
            manifest = root / 'confirmed-plan.json'
            plan = {'simulation': simulation, 'files': associations, 'dependencies': {},
                    'statusPath': str(root / 'status'),
                    'digests': {path: digest(path) for path in paths + [str(root / 'status')]}}
            # 生成清单沿用确认时保存的摘要，不在确认后重新定义期望内容。
            generated = helper.transaction_manifest(simulation, associations, str(root / 'status'), plan['digests'])
            self.assertEqual(json.loads(generated), plan)
            with self.assertRaises(ValueError):
                helper.transaction_manifest(simulation, associations, str(root / 'status'),
                                            {**plan['digests'], str(root / 'status'): '0'*64})
            with self.assertRaises(ValueError):
                helper.transaction_manifest('中'*50000, associations, str(root / 'status'), plan['digests'])
            manifest.write_bytes(generated)
            check = lambda: helper.check_local_transaction(manifest, io.StringIO(actual))
            def check_entry():
                return subprocess.run(['/usr/bin/python3', '-I', '-B', spec.origin,
                                       '--check-local-transaction', str(manifest)],
                                      input=actual.encode(), env=env, capture_output=True, timeout=5)
            self.assertTrue(check())
            expected_queries = {}
            for line in simulation.splitlines():
                if line.startswith('Conf '):
                    name = line.split()[1]
                    expected_queries[name] = ('\t'.join((name, 'all', 'install ok installed', '1.0'))).encode()
            with mock.patch.object(helper, 'native_read', side_effect=lambda argv, limit: (0, expected_queries[argv[-1]], b'')):
                self.assertTrue(helper.verify_transaction_result(manifest))
            with mock.patch.object(helper, 'native_read', return_value=(0, b'wrong', b'')):
                self.assertFalse(helper.verify_transaction_result(manifest))
            verdict = check_entry()
            self.assertEqual(verdict.returncode, 0, verdict.stderr)
            self.assertEqual(verdict.stdout, b'')
            # 清单必须完整且一包一文件；不接受错误类型、无效摘要或相对路径。
            for invalid in (
                    {**plan, 'files': {rows[1]['name']: paths[1], rows[2]['name']: paths[2]}},
                    {**plan, 'files': {**associations, rows[0]['name']: paths[1]}},
                    {**plan, 'files': {**associations, rows[0]['name']: 'relative.deb'}},
                    {**plan, 'statusPath': paths[0]},
                    {**plan, 'simulation': ' ' * 131073},
                    {**plan, 'digests': {**plan['digests'], paths[0]: 'invalid'}},
                    {**plan, 'files': {**associations, rows[0]['name']: []}}):
                with self.subTest(manifest=invalid):
                    manifest.write_text(json.dumps(invalid))
                    self.assertFalse(check())
            manifest.write_text(json.dumps({**plan, 'unexpected': True}))
            self.assertFalse(check())
            manifest.write_text(json.dumps(plan)[:-1] + ', "simulation": "duplicate"}')
            self.assertFalse(check())
            manifest.write_text(json.dumps(plan))
            self.assertTrue(check())
            # 匹配事务时确认状态发生变化，判定仍必须拒绝。
            match_transaction = helper.local_transaction_matches
            def changed_state(*args):
                matched = match_transaction(*args)
                (root / 'status').write_text(status + '\n')
                return matched
            with mock.patch.object(helper, 'local_transaction_matches', side_effect=changed_state):
                self.assertFalse(check())
            (root / 'status').write_text(status)
            self.assertTrue(check())
            # 事务观察期间确认清单被替换或写入，也不得报告匹配。
            def changed_manifest(*args):
                matched = match_transaction(*args)
                manifest.write_text(json.dumps(plan) + '\n')
                return matched
            with mock.patch.object(helper, 'local_transaction_matches', side_effect=changed_manifest):
                self.assertFalse(check())
            manifest.write_text(json.dumps(plan))
            self.assertTrue(check())
            manifest.write_bytes(b' ' * (256 * 1024 + 1))
            self.assertFalse(check())
            manifest.write_bytes(b'\xff')
            self.assertFalse(check())
            manifest.write_text(json.dumps(plan))
            alias = root / 'manifest-link'
            alias.symlink_to(manifest)
            self.assertFalse(helper.check_local_transaction(alias, io.StringIO(actual)))
            fifo = root / 'manifest-fifo'
            os.mkfifo(fifo)
            self.assertFalse(helper.check_local_transaction(fifo, io.StringIO(actual)))
            original = Path(paths[0])
            moved = root / 'unchanged-copy.deb'
            original.rename(moved)
            original.symlink_to(moved)
            self.assertFalse(check())
            original.unlink()
            moved.rename(original)
            self.assertTrue(check())
            self.assertFalse(helper.check_local_transaction(manifest, io.StringIO(actual.replace('**CONFIGURE**', '**REMOVE**', 1))))
            (root / 'status').write_text(status + '\n')
            self.assertFalse(check())
            (root / 'status').write_text(status)
            self.assertTrue(check())
            # 使用生产脚本生成的本轮 hook 配置；DPKG 始终固定为 /bin/false。
            hook.write_text('#!/bin/sh\ncat >/dev/null\nexit 0\n')
            prepared = shell('TMP_DIR=$1; ROOT=$2; prepare_transaction_hook', str(root), str(Path(spec.origin).parent))
            self.assertEqual(prepared.returncode, 0, prepared.stderr)
            command = ['/usr/bin/apt-get', '-c', str(root / 'transaction.conf'), '--assume-yes', '--no-remove', 'install', '--',
                       unchanged['name'] + '=1.0', paths[1], paths[2]]
            verified = subprocess.run(command, env=env, capture_output=True, timeout=10)
            self.assertNotEqual(verified.returncode, 0)  # 禁止实际 DPKG，即使判定通过。
            self.assertIn(b'GPU_TRANSACTION_CHECK_RC=0\n', verified.stderr)
            proof = root / 'transaction-verified'
            self.assertEqual(proof.read_bytes(), b'verified\n')
            self.assertEqual(stat.S_IMODE(proof.stat().st_mode), 0o600)
            self.assertEqual((root / 'status').read_text(), status)
            proof.unlink()
            # 仅使用自产私有目录模拟正式清理分支；失败保留恢复记录，成功才删除。
            pending = root / 'install-pending'
            setup_pending = 'ROOT=$1; before_status="FAKE status"; '
            self.assertEqual(shell(setup_pending + 'mark_install_pending', str(root)).returncode, 0)
            self.assertEqual(pending.read_bytes(), b'FAKE\n')
            self.assertEqual(stat.S_IMODE(pending.stat().st_mode), 0o600)
            self.assertNotEqual(shell(setup_pending + 'before_status=OTHER; mark_install_pending', str(root)).returncode, 0)
            self.assertEqual(pending.read_bytes(), b'FAKE\n')
            pending.unlink()
            # 持久化失败时不能继续，并且保留待管理员核实的记录。
            self.assertNotEqual(shell(setup_pending + 'sync() { return 1; }; mark_install_pending', str(root)).returncode, 0)
            self.assertEqual(pending.read_bytes(), b'FAKE\n')
            pending.unlink()
            fail_directory_sync = 'sync() { [[ $2 != "$ROOT" ]]; }; '
            self.assertNotEqual(shell(setup_pending + fail_directory_sync + 'mark_install_pending', str(root)).returncode, 0)
            self.assertEqual(pending.read_bytes(), b'FAKE\n')
            setup_cleanup = ('ROOT=$1; MODE=gui; SNAPSHOT=""; INSTALL_VERIFIED=$2; before_status="FAKE status"; '
                             'TMP_DIR=$(mktemp -d "$ROOT/FAKE-cleanup.XXXXXXXXXX"); '
                             'exec {TMP_FD}<"$TMP_DIR"; TMP_ID=$(stat -Lc "%d:%i" "$TMP_DIR"); ')
            self.assertEqual(shell(setup_cleanup + 'cleanup', str(root), '0').returncode, 0)
            self.assertTrue(pending.exists())
            self.assertEqual(shell(setup_cleanup + 'if false; then :; else cleanup; fi', str(root), '1').returncode, 1)
            self.assertTrue(pending.exists())
            self.assertEqual(shell(setup_cleanup + fail_directory_sync + 'cleanup', str(root), '1').returncode, 19)
            self.assertEqual(pending.read_bytes(), b'FAKE\n')
            self.assertEqual(shell(setup_cleanup + 'rm() { [[ ${*: -1} != "$ROOT/install-pending" ]] && command rm "$@"; }; cleanup', str(root), '1').returncode, 19)
            self.assertTrue(pending.exists())
            self.assertEqual(shell(setup_cleanup + 'cleanup', str(root), '1').returncode, 0)
            self.assertFalse(pending.exists())
            invalid_plan = {**plan, 'digests': {**plan['digests'], str(root / 'status'): '0' * 64}}
            manifest.write_text(json.dumps(invalid_plan))
            rejected = subprocess.run(command, env=env, capture_output=True, timeout=10)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn(b'GPU_TRANSACTION_CHECK_RC=18\n', rejected.stderr)
            self.assertFalse(proof.exists())
            self.assertEqual((root / 'status').read_text(), status)
            manifest.write_text(json.dumps(plan))
            with Path(paths[1]).open('ab') as stream:
                stream.write(b'FAKE changed content')
            self.assertFalse(check())
            self.assertEqual(check_entry().returncode, 18)

    def originalInstallerReadOnlyPreview(self):
        # 单独实测原 CLI 用户确认拒绝分支，不运行 main 或模拟管理员身份。
        # 只提取确认提示及拒绝块；末尾为测试哨兵，永远不执行后续业务命令。
        source = INSTALLER.read_text(encoding='utf-8')
        start = source.index("printf '\\n[4/4] 用户确认\\n是否按以上 APT 计划")
        end = source.index('\nif [[ $MODE == gui ]]; then', start)
        confirmation = source[start:end]
        self.assertIn('IFS= read -r answer', confirmation)
        self.assertIn('exit 0', confirmation)
        for answer in (b'n\n', b'\n', b''):
            result = shell('MODE=cli\n' + confirmation + '\nexit 99', input=answer)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('用户确认'.encode(), result.stdout)
            self.assertIn('已取消，未执行安装'.encode(), result.stdout)
        # 只运行普通用户预览，真实资源的 APT 模拟可能因当前系统状态阻断。
        self.assertNotEqual(os.getuid(), 0)
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
            root = Path(tmp)
            script = root / 'install.sh'
            shutil.copyfile(Path(__file__).resolve().parents[1] / 'install.sh', script)
            (root / 'kylin').mkdir()
            asset = Path(os.environ['GPU_PHASE2_REAL_ASSETS']) / 'default' / 'kylin' / helper.TARGET
            shutil.copyfile(asset, root / 'kylin' / helper.TARGET)
            env = {'PATH': '/usr/bin:/bin', 'LC_ALL': 'C', 'HOME': tmp}
            argv = ['/bin/bash', str(script)]
            denied = subprocess.run(argv + ['--gui'], input=b'y\n', env=env, capture_output=True, timeout=10)
            self.assertNotEqual(denied.returncode, 0)
            self.assertEqual(denied.stdout, b'')
            status_path = Path('/var/lib/dpkg/status')
            before = status_path.read_bytes()
            cli = subprocess.run(argv, input=b'n\n', env=env, capture_output=True, timeout=20)
            self.assertNotIn(b'GPU_GUI_', cli.stdout + cli.stderr)
            self.assertNotIn('正在通过 APT 安装'.encode(), cli.stdout)
            if cli.returncode == 0:
                self.assertIn('无需安装'.encode(), cli.stdout)
            else:
                self.assertEqual(cli.returncode, 1)
                self.assertTrue(any(x.encode() in cli.stderr for x in ('非交互终端禁止执行安装', '禁止降级')), cli.stderr)
            self.assertEqual(status_path.read_bytes(), before)
            preview = subprocess.run(argv + ['--gui-check'], input=b'y\n', env=env, capture_output=True, timeout=20)
            self.assertEqual(status_path.read_bytes(), before)
            self.assertNotIn(b'GPU_GUI_INSTALLING_V1', preview.stdout)
            self.assertNotIn(b'GPU_GUI_SUCCESS_V1', preview.stdout)
            parsed = helper.parse_preview(preview.returncode, preview.stdout)
            self.assertEqual(parsed['deb'], 'checked', preview.stderr)
            self.assertEqual(len(parsed['rows']), 3)
            if preview.returncode == 0:
                plan = parsed['preview'].encode('utf-8')
                self.assertLessEqual(len(plan), 131072)
                self.assertIn('组件名称'.encode(), plan)
                self.assertIn('仅允许通过 APT 认证的依赖'.encode(), plan)
                for line in preview.stderr.splitlines():
                    if line.startswith((b'Inst ', b'Conf ', b'Remv ', b'Purg ')):
                        self.assertIn(line, plan.splitlines())
                # 直接用真实只读预览的行记录复核当前条件，不启动安装。
                rows_frame = preview.stdout.split(b'GPU_GUI_PLAN_V1 ', 1)[0]
                digest = hashlib.sha256(before).hexdigest()
                condition = subprocess.run(['/usr/bin/python3', '-I', '-B', spec.origin,
                                            '--check-execution-conditions', digest], input=rows_frame,
                                           env=env, capture_output=True, timeout=5)
                self.assertEqual(condition.returncode, 0, condition.stderr)
                self.assertEqual(condition.stdout, b'')
                self.__class__.execution_condition_rc = condition.returncode
                self.assertEqual(status_path.read_bytes(), before)
            elif preview.returncode == 21:
                self.assertEqual(parsed['preview'], '')
                self.assertTrue(all(row['action'] == 'unchanged' and not row['held'] for row in parsed['rows']))
                self.assertIn('无需安装'.encode(), preview.stderr)
            else:
                self.assertEqual(preview.returncode, 1, preview.stderr)
                self.assertTrue(any(x.encode() in preview.stderr for x in ('APT 计划含降级或删除', 'APT 模拟检查失败', '禁止降级', '存在保留状态', '状态读取异常', '全组重装')), preview.stderr)
            # 当前已核实的真实混合状态必须得到确切的两个本地包动作。
            # 其他状态（例如后续全部装齐）仍按上面的退出语义验证。
            current = {name: action(name, 'all' if name == 'mwv207-dkms' else 'amd64')[:4] for name in helper.COMPONENTS}
            if current == {'mwv207-dev': ('1.6.10-0kylin1', 'installed', 0, 0),
                           'mwv207-dkms': ('', 'absent', 0, 0),
                           'mwv207-vaapi': ('1.6.2-0kylin1', 'installed', 0, 0)}:
                self.assertEqual(preview.returncode, 0, preview.stderr)
                self.assertEqual({row['name']: row['action'] for row in parsed['rows']},
                                 {'mwv207-dev': 'upgrade', 'mwv207-dkms': 'install', 'mwv207-vaapi': 'unchanged'})
                lines = preview.stderr.splitlines()
                self.assertRegex(preview.stderr, rb'(?m)^1 upgraded, 1 newly installed, 0 to remove and \d+ not upgraded\.$')
                actions = sorted(line for line in lines if line.startswith((b'Inst ', b'Conf ', b'Remv ', b'Purg ')))
                self.assertEqual(actions, sorted([
                    b'Inst mwv207-dev [1.6.10-0kylin1] (1.7.4-0kylin1 local-deb [amd64])',
                    b'Inst mwv207-dkms (1.7.4-0kylin1 local-deb [all])',
                    b'Conf mwv207-dev (1.7.4-0kylin1 local-deb [amd64])',
                    b'Conf mwv207-dkms (1.7.4-0kylin1 local-deb [all])']))
                self.assertNotIn(b'DOWNGRADED', preview.stderr)
                self.assertNotIn(b'REMOVED', preview.stderr)
                self.__class__.script_preview_actions = actions
            self.__class__.script_preview_rc = preview.returncode
            self.__class__.script_preview_reason = next((line for line in preview.stderr.decode('utf-8', 'replace').splitlines() if line.startswith('错误：')), '无脚本错误')
            (root / 'kylin' / helper.TARGET).write_bytes(b'FAKE invalid archive')
            invalid = subprocess.run(argv + ['--gui-check'], env=env, capture_output=True, timeout=10)
            self.assertEqual(invalid.returncode, 1)
            self.assertEqual(invalid.stdout, b'')
            self.assertIn('发布资源尺寸不符'.encode(), invalid.stderr)

    def targetSpaceEstimate(self):
        rows = [{'action': 'upgrade', 'installedSize': 1024, 'dataSize': 2048} for _ in helper.COMPONENTS]
        low = mock.Mock(f_frsize=4096, f_bavail=1, f_favail=1000, f_flag=0)
        with mock.patch.object(helper.os, 'statvfs', return_value=low), \
                mock.patch.object(helper.os, 'stat', return_value=mock.Mock(st_dev=1, st_ino=2, st_mode=stat.S_IFDIR)):
            # 模拟低空间；不写磁盘制造不足。
            self.assertEqual(helper.target_space(rows), 'insufficient')
            low.f_bavail = 1024*1024
            low.f_favail = 0
            self.assertEqual(helper.target_space(rows), 'insufficient')
            low.f_favail = 1000
            self.assertEqual(helper.target_space(rows), 'targetEstimateOnly')
            low.f_frsize = 0
            self.assertEqual(helper.target_space(rows), 'unknown')
        self.assertEqual(helper.target_space(rows[:-1]), 'unknown')
        self.assertEqual(helper.target_space([dict(row, installedSize=-1) for row in rows]), 'unknown')
        self.assertEqual(helper.target_space([dict(row, dataSize=True) for row in rows]), 'unknown')
        for row in rows:
            row['action'] = 'unchanged'
        self.assertEqual(helper.target_space(rows), 'noTargetChanges')
        rows[0]['action'] = 'unknown'
        self.assertEqual(helper.target_space(rows), 'unknown')

    def executionConditions(self):
        rows = [{'name': name, 'action': 'upgrade', 'held': False, 'requiresReinstall': False,
                 'architecture': 'all' if name == 'mwv207-dkms' else 'amd64', 'state': 'installed',
                 'current': '0.9', 'target': '1.0', 'size': 100, 'sha256': '0'*64,
                 'installedSize': 1024, 'dataSize': 2048} for name in helper.COMPONENTS]
        digest = 'a' * 64
        with mock.patch.object(helper, 'file_sha256', return_value=digest) as status, \
                mock.patch.object(helper, 'target_space', return_value='targetEstimateOnly') as space, \
                mock.patch.object(helper, 'observed_locks', return_value='observedFree') as locks:
            self.assertEqual(helper.execution_conditions(rows, digest), 0)
            self.assertEqual(status.call_count, 2)
            for value, rc in (('insufficient', 12), ('unknown', 19), ('noTargetChanges', 19)):
                space.return_value = value
                self.assertEqual(helper.execution_conditions(rows, digest), rc)
            space.return_value = 'targetEstimateOnly'
            for value, rc in (('busy', 13), ('unknown', 19)):
                locks.return_value = value
                self.assertEqual(helper.execution_conditions(rows, digest), rc)
            locks.return_value = 'observedFree'
            status.return_value = 'b' * 64
            self.assertEqual(helper.execution_conditions(rows, digest), 18)
            status.side_effect = [digest, 'b' * 64]
            self.assertEqual(helper.execution_conditions(rows, digest), 18)
            status.side_effect = OSError('FAKE status unreadable')
            self.assertEqual(helper.execution_conditions(rows, digest), 19)
            status.side_effect = None
            status.return_value = digest
            self.assertEqual(helper.execution_conditions(rows[:-1], digest), 19)
            self.assertEqual(helper.execution_conditions([dict(rows[0], held=True), *rows[1:]], digest), 19)
            for invalid in (dict(architecture='arm64'), dict(target='wrong'), dict(current='2.0'),
                            dict(state='absent'), dict(requiresReinstall=True), dict(sha256='bad'),
                            dict(action='unchanged', current='1.0', installedSize=-1), dict(size=0)):
                with self.subTest(invalid=invalid):
                    self.assertEqual(helper.execution_conditions([dict(rows[0], **invalid), *rows[1:]], digest), 19)
        # 入口只判定，不执行包管理；错误摘要、缺失字段及超长输入均拒绝。
        row = 'GPU_GUI_ROW_V1\t%s\t1.0\t%s\t100\t%s\t1\t1024\t\tabsent\t0\t新装\t0\n'
        frame = ('GPU_GUI_ZIP_CHECKED_V1\n' + ''.join(row % (name, 'all' if name == 'mwv207-dkms' else 'amd64', '0'*64)
                                                   for name in helper.COMPONENTS)
                 + 'GPU_GUI_DEB_CHECKED_V1\n').encode('utf-8')
        cmd = ['/usr/bin/python3', '-I', '-B', spec.origin, '--check-execution-conditions']
        actual = helper.file_sha256('/var/lib/dpkg/status')
        other = '0'*64 if actual != '0'*64 else '1'*64
        for data, expected_digest, rc in ((frame, other, 18), (b'', actual, 19),
                                          (frame.replace(b'amd64', b'arm64'), actual, 19),
                                          (frame, 'invalid', 19), (b'x'*16385, actual, 19)):
            result = subprocess.run(cmd + [expected_digest], input=data, capture_output=True, timeout=5)
            self.assertEqual(result.returncode, rc, result.stderr)
            self.assertEqual(result.stdout, b'')

    def defaultLockObservation(self):
        result = helper.observed_locks()
        self.assertIn(result, ('observedFree', 'busy', 'unknown'))
        self.__class__.lock_observation = result
        with mock.patch.object(helper.os, 'readlink', side_effect=OSError('FAKE visibility unavailable')):
            self.assertEqual(helper.observed_locks(), 'unknown')

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, 'lock_observation'):
            print('REAL_DEFAULT_LOCK_OBSERVATION=' + cls.lock_observation)
        if hasattr(cls, 'execution_condition_rc'):
            print('REAL_EXECUTION_CONDITIONS_RC=' + str(cls.execution_condition_rc))
        if hasattr(cls, 'script_preview_rc'):
            print('REAL_SCRIPT_PREVIEW_RC=' + str(cls.script_preview_rc))
            print('REAL_SCRIPT_PREVIEW_REASON=' + cls.script_preview_reason)
        if hasattr(cls, 'script_preview_actions'):
            for action in cls.script_preview_actions:
                print('REAL_SCRIPT_PREVIEW_ACTION=' + action.decode('ascii'))

    def previewProtocol(self):
        row = 'GPU_GUI_ROW_V1\t%s\t1.0\t%s\t100\t%s\t1\t1024\t\tabsent\t0\t新装\t0\n'
        prefix = b'GPU_GUI_ZIP_CHECKED_V1\n' + ''.join(row % (name, 'all' if name == 'mwv207-dkms' else 'amd64', '0'*64)
            for name in helper.COMPONENTS).encode('utf-8') + b'GPU_GUI_DEB_CHECKED_V1\n'
        frame = b'GPU_GUI_PLAN_V1 ' + base64.b64encode('FAKE 完整计划'.encode()) + b'\n'
        end = b'GPU_GUI_PREVIEW_COMPLETE_V1\n'
        self.assertEqual(helper.parse_preview(0, prefix + frame + end)['preview'], 'FAKE 完整计划')
        for rc, output in ((0, prefix + frame), (0, prefix + end), (1, prefix + frame + end),
                           (21, prefix), (0, prefix + frame + end + end),
                           (0, prefix + frame + end[:-1]), (0, frame + prefix + end)):
            with self.subTest(rc=rc, output=output):
                with self.assertRaises(helper.Blocked):
                    helper.parse_preview(rc, output)

    def mixedSummaryAndPartialRows(self):
        rows = [fake_action(current='0.9'), fake_action(rc=2, output=''), fake_action()]
        self.assertEqual([row[4] for row in rows], ['升级', '未知', '跳过'])
        self.assertEqual(rows[1][:2], ('', 'unknown'))
        self.assertTrue(rows[1][-1])


def load_tests(loader, tests, pattern):
    cases = ('dpkgQueryExitMatrix', 'nativeCurrentVersions', 'heldAndDowngradeBlock',
             'mixedSummaryAndPartialRows', 'reinstallAllExplicitTargets', 'nativeStatusFixture',
             'debianVersionCompare', 'componentActionMatrix', 'targetSpaceEstimate', 'executionConditions', 'defaultLockObservation',
             'nativeDependencyResolution', 'nativeSimulationObservation', 'nativeAptSimulationFixture',
             'originalInstallerReadOnlyPreview', 'previewProtocol')
    return unittest.TestSuite(PlanTest(name) for name in cases)


if __name__ == '__main__':
    unittest.main(testRunner=unittest.TextTestRunner(stream=sys.stdout, verbosity=2))
