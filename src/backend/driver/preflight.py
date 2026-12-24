"""Trusted, read-only Phase 02 helper. Bundle paths designate data, never code."""
import base64
import ctypes
import errno
import fcntl
import hashlib
import json
import resource
import selectors
import sys
import time
import os
import signal
import socket
import stat
import subprocess
import re
from contextlib import contextmanager, nullcontext, ExitStack

TARGET = 'JM9_1.7.4-driver-kos-desktop-release-x86_64.zip'
APPROVED_ZIP = '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13'
BLOCK = 64 * 1024
MAX_ZIP = 32 * 1024 * 1024
MARGIN = 16 * 1024 * 1024
TEMP_PEAK = 64 * 1024  # 目录及元数据开销；ZIP 常驻时，另按实际可用空间检查单个 DEB。
MAX_DEB_DATA = 128 * 1024 * 1024
MAX_GROUP_DATA = 2 * MAX_DEB_DATA
MAX_INT = (1 << 63) - 1
DIR = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
READ = os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC


class Blocked(Exception):
    pass


def identity(st):
    return (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)


def target_system(system):
    return (len(system) == 4 and system[0] == 'kylin'
            and (system[1].lower() in ('v10', '10') or system[1].lower().startswith(('v10.', '10.')))
            and tuple(system[2:]) == ('x86_64', 'amd64'))


@contextmanager
def directory(path):
    if not path.startswith('/') or any(p in ('', '.', '..') for p in path[1:].split('/')):
        raise Blocked('resource')
    fd = os.open('/', DIR)
    try:
        for part in path[1:].split('/'):
            nxt = os.open(part, DIR, dir_fd=fd)
            os.close(fd)
            fd = nxt
        yield fd
    finally:
        os.close(fd)


def tmpfs_without_quota(fd):
    # Only use a local tmpfs with no quota options. Unknown filesystem/quota
    # arrangements cannot be inferred from free-block counts alone.
    device = os.fstat(fd).st_dev
    dev = '%d:%d' % (os.major(device), os.minor(device))
    with open('/proc/self/mountinfo', encoding='ascii', errors='strict') as stream:
        lines = stream.read(1024 * 1024 + 1)
    if len(lines) > 1024 * 1024:
        return False
    found = False
    for line in lines.splitlines():
        left, right = line.split(' - ', 1)
        fields, fs = left.split(), right.split()
        if fields[2] == dev:
            if fs[0] != 'tmpfs' or any('quota' in option for option in (fields[5]+','+fs[2]).split(',')):
                return False
            found = True
    return found


def budget(fd, device, remaining, inodes):
    try:
        st = os.fstat(fd)
        v = os.fstatvfs(fd)
        required = remaining + MARGIN + TEMP_PEAK
        if (st.st_dev != device or st.st_uid != os.getuid() or v.f_flag & os.ST_RDONLY
                or not 0 <= remaining <= MAX_INT or required > MAX_INT
                or not 0 < v.f_frsize <= MAX_INT or not 0 <= v.f_bavail <= MAX_INT // v.f_frsize
                or not 0 <= v.f_favail <= MAX_INT
                or v.f_bavail * v.f_frsize < required or v.f_favail < max(inodes, 1)):
            raise Blocked('space')
    except OSError as exc:
        raise Blocked('space') from exc


def candidate(fd):
    stem = TARGET[:-4].casefold()
    matches = []
    with os.scandir(fd) as entries:
        for i, entry in enumerate(entries):
            if i >= 4096:
                raise Blocked('resource')
            name = entry.name.casefold()
            if name.startswith(stem) and name.endswith('.zip'):
                matches.append(entry.name)
    if matches != [TARGET]:
        raise Blocked('resource')
    return TARGET


def regular(fd):
    st = os.fstat(fd)
    if not stat.S_ISREG(st.st_mode) or not 0 < st.st_size <= MAX_ZIP:
        raise Blocked('resource')
    return identity(st)


def read_digest(fd, size, out=None, check=None):
    os.lseek(fd, 0, os.SEEK_SET)
    digest = hashlib.sha256()
    count = 0
    while True:
        data = os.read(fd, BLOCK)
        if not data:
            break
        if len(data) > size - count:
            raise Blocked('changed')
        if out is not None:
            check(size - count, 1)
            try:
                if os.write(out, data) != len(data):
                    raise Blocked('space')
            except InterruptedError:
                raise
            except OSError as exc:
                raise Blocked('space') from exc
        digest.update(data)
        count += len(data)
    if count != size:
        raise Blocked('changed')
    if out is not None:
        check(0, 1)
    return digest.hexdigest()


@contextmanager
def snapshot_directory(parent, size):
    device = os.fstat(parent).st_dev
    if (os.getuid() == 0 or stat.S_IMODE(os.fstat(parent).st_mode) != 0o700
            or not os.access('.', os.W_OK | os.X_OK, dir_fd=parent, effective_ids=True)
            or not tmpfs_without_quota(parent)):
        raise Blocked('space')
    budget(parent, device, size, 2)
    # An anonymous tmpfs inode has no pathname to replace or unlink. Even
    # SIGKILL releases the snapshot when its last descriptor closes.
    try:
        output = os.open('.', os.O_RDWR | os.O_TMPFILE | os.O_EXCL | os.O_CLOEXEC,
                         0o600, dir_fd=parent)
    except InterruptedError:
        raise
    except OSError as exc:
        raise Blocked('space') from exc
    try:
        st = os.fstat(output)
        if st.st_dev != device or not stat.S_ISREG(st.st_mode) or st.st_nlink != 0:
            raise Blocked('changed')
        yield output, lambda remaining, inodes: budget(parent, device, remaining, inodes)
    finally:
        os.close(output)


def capture(root, parent, inspect=None):
    with directory(root) as rootfd, directory(root + '/kylin') as kylin:
        root_id, kylin_id = identity(os.fstat(rootfd)), identity(os.fstat(kylin))
        if identity(os.stat('kylin', dir_fd=rootfd, follow_symlinks=False)) != kylin_id:
            raise Blocked('changed')
        name = candidate(kylin)
        if not stat.S_ISREG(os.stat(name, dir_fd=kylin, follow_symlinks=False).st_mode):
            raise Blocked('resource')
        source = os.open(name, READ, dir_fd=kylin)
        try:
            before = regular(source)
            with (nullcontext(parent) if isinstance(parent, int) else directory(parent)) as dest, \
                    snapshot_directory(dest, before[2]) as (out, check):
                sha = read_digest(source, before[2], out, check)
                if regular(out)[2] != before[2] or read_digest(out, before[2]) != sha:
                    raise Blocked('space')
                if inspect is not None:
                    inspect(out, sha)
                if identity(os.fstat(source)) != before:
                    raise Blocked('changed')
                with directory(root) as again_root, directory(root + '/kylin') as again:
                    if (identity(os.fstat(again_root)) != root_id or identity(os.fstat(again)) != kylin_id
                            or candidate(again) != name
                            or identity(os.stat(name, dir_fd=again, follow_symlinks=False)) != before):
                        raise Blocked('changed')
                    # Enumeration can return a stale selection if the tree
                    # changes during iteration. Revalidate the opened objects
                    # and the path bindings *after* the last candidate scan.
                    # A same-tick, same-size write can leave metadata unchanged.
                    if read_digest(source, before[2]) != sha:
                        raise Blocked('changed')
                    with directory(root) as final_root:
                        if (identity(os.fstat(final_root)) != root_id
                                or identity(os.stat('kylin', dir_fd=final_root, follow_symlinks=False)) != kylin_id
                                or identity(os.stat(name, dir_fd=again, follow_symlinks=False)) != before
                                or identity(os.fstat(source)) != before
                                or identity(os.fstat(again)) != kylin_id
                                or identity(os.fstat(again_root)) != root_id):
                            raise Blocked('changed')
            return {'path': root+'/kylin/'+name, 'size': before[2], 'sha256': sha,
                    'fileIdentity': [str(x) for x in before]}
        finally:
            os.close(source)


COMPONENTS = ('mwv207-dev', 'mwv207-dkms', 'mwv207-vaapi')
RELEASE_FILES = ('mwv207-dev_1.7.4-0kylin1_amd64.deb', 'mwv207-dkms_1.7.4-0kylin1_all.deb',
                 'mwv207-vaapi_1.6.2-0kylin1_amd64.deb')


@contextmanager
def staged_packages(parent):
    # APT 需要有 .deb 后缀的普通文件。监督进程登记并持有本轮文件，子树回收后才清理。
    files = []
    try:
        for name in RELEASE_FILES:
            fd = os.open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=parent)
            files.append((name, fd))
        yield tuple(fd for _, fd in files)
    finally:
        try:
            for name, fd in files:
                st = os.stat(name, dir_fd=parent, follow_symlinks=False)
                if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.getuid() or st.st_nlink != 1
                        or identity(st) != identity(os.fstat(fd))):
                    raise Blocked('unknown')
            for name, fd in files:
                if identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) != identity(os.fstat(fd)):
                    raise Blocked('unknown')
                os.unlink(name, dir_fd=parent)
                if os.fstat(fd).st_nlink != 0:
                    raise Blocked('unknown')
        finally:
            for _, fd in files:
                os.close(fd)


def native_read(argv, limit, timeout=10, descriptors=()):
    # 固定参数的只读命令；输出、耗时均有上限，不执行资源中的脚本。
    with subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, pass_fds=descriptors) as process, selectors.DefaultSelector() as selector:
        buffers = {process.stdout: bytearray(), process.stderr: bytearray()}
        for stream in buffers:
            selector.register(stream, selectors.EVENT_READ)
        deadline = time.monotonic() + timeout
        try:
            while selector.get_map():
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise Blocked('unknown')
                for key, _ in selector.select(remaining):
                    stream = key.fileobj
                    chunk = os.read(stream.fileno(), BLOCK)
                    if not chunk:
                        selector.unregister(stream)
                        continue
                    if len(buffers[stream]) + len(chunk) > limit:
                        raise Blocked('deb')
                    buffers[stream].extend(chunk)
            rc = process.wait(timeout=max(0, deadline - time.monotonic()))
            return rc, bytes(buffers[process.stdout]), bytes(buffers[process.stderr])
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


def script_preview(fd, parent, script, staged=None):
    # 原脚本是唯一组件动作及 APT 预览来源；仅调用普通用户只读模式。
    if not script:
        raise Blocked('unknown')
    # 固定发布内容的三个压缩 DEB 总量小于 MAX_ZIP；匿名 ZIP 已计入实际占用。
    budget(parent, os.fstat(parent).st_dev, MAX_ZIP, 8)
    with (staged_packages(parent) if staged is None else nullcontext(staged)) as files, ExitStack() as opened:
        # 脚本固定使用 fd3 发布事件，不覆盖原有快照或任务目录描述符。
        descriptors = []
        for item in (fd, parent, *files):
            copy = fcntl.fcntl(item, fcntl.F_DUPFD_CLOEXEC, 10)
            opened.callback(os.close, copy)
            descriptors.append(copy)
        rc, output, _ = native_read(['/bin/bash', '--noprofile', '--norc', '-c', script,
            'install.sh', '--gui-check'] + ['/proc/self/fd/%d' % item for item in descriptors],
            192*1024, timeout=90, descriptors=tuple(descriptors))
    if rc not in (0, 1, 21):
        raise Blocked('unknown')
    try:
        return parse_preview(rc, output)
    except ValueError as exc:
        raise Blocked('protocol') from exc


def parse_preview(rc, output):
    # 只转接固定脚本字段；不解析日志推测包状态，也不把预览当安装授权。
    rows = []
    zipped = checked = complete = False
    preview = ''
    actions = {'新装': 'install', '升级': 'upgrade', '修复': 'repair', '重装': 'reinstall',
               '跳过': 'unchanged', '降级': 'downgrade', '冲突': 'conflict', '未知': 'unknown'}
    text = output.decode('utf-8', 'strict')
    if text and not text.endswith('\n'):
        raise Blocked('protocol')
    for line in text.splitlines():
        if line == 'GPU_GUI_ZIP_CHECKED_V1' and not zipped:
            zipped = True
        elif line.startswith('GPU_GUI_ROW_V1\t') and zipped and not checked:
            _, name, target, arch, size, sha, installed_size, data_size, current, state, held, action, repair = line.split('\t')
            if (name not in COMPONENTS or any(row['name'] == name for row in rows)
                    or held not in ('0', '1') or repair not in ('0', '1') or action not in actions):
                raise Blocked('protocol')
            rows.append(dict(name=name, target=target, architecture=arch, size=int(size), sha256=sha,
                             installedSize=int(installed_size), dataSize=int(data_size), current=current,
                             state=state, held=held == '1', action=actions[action], requiresReinstall=repair == '1'))
        elif line == 'GPU_GUI_DEB_CHECKED_V1' and zipped and not checked and len(rows) == len(COMPONENTS):
            checked = True
        elif line.startswith('GPU_GUI_PLAN_V1 ') and checked and not preview:
            raw = base64.b64decode(line.split(' ', 1)[1], validate=True)
            if not raw or len(raw) > 131072:
                raise Blocked('protocol')
            preview = raw.decode('utf-8', 'strict')
        elif line == 'GPU_GUI_PREVIEW_COMPLETE_V1' and preview and not complete:
            complete = True
        else:
            raise Blocked('protocol')
    if (rc == 0 and not complete or rc != 0 and complete
            or rc == 21 and (not checked or preview or any(row['action'] != 'unchanged' or row['held'] for row in rows))
            or rc == 1 and preview):
        raise Blocked('protocol')
    if any(not 1024 <= row['dataSize'] <= MAX_DEB_DATA for row in rows) or sum(row['dataSize'] for row in rows) > MAX_GROUP_DATA:
        raise Blocked('deb')
    return dict(zip='checked' if zipped else 'rejected', deb='checked' if checked else 'rejected' if zipped else 'notChecked',
                rows=rows, preview=preview, previewRc=rc)


def inspect_resource(root, parent, system, script=None, staged=None):
    result = {'code': 'notChecked', 'resource': None, 'match': 'notChecked', 'zip': 'notChecked',
              'deb': 'notChecked', 'status': 'blocked', 'rows': [], 'preview': '', 'previewRc': -1}
    try:
        if not target_system(system):
            raise Blocked('platform')
        def inspect(snapshot, digest):
            # 先核实独立批准的发布内容，再允许 native 工具接触归档。
            if digest != APPROVED_ZIP:
                raise Blocked('zip')
            before = file_sha256('/var/lib/dpkg/status')
            with (nullcontext(parent) if isinstance(parent, int) else directory(parent)) as dest:
                result.update(script_preview(snapshot, dest, script, staged))
            if file_sha256('/var/lib/dpkg/status') != before:
                raise Blocked('changed')
        result['resource'] = capture(root, parent, inspect if script is not None else None)
        result['match'] = 'matched'
        if script is not None and result['deb'] != 'checked':
            result['code'] = 'deb' if result['zip'] == 'checked' else 'zip'
    except (Blocked, InterruptedError, OSError, ValueError, subprocess.TimeoutExpired) as exc:
        result.update(resource=None, match='notChecked', rows=[], preview='', previewRc=-1,
                      zip='notChecked', deb='notChecked')
        code = str(exc) if isinstance(exc, Blocked) else 'cancelled' if isinstance(exc, InterruptedError) else 'resource'
        result['code'] = code
        if code == 'zip':
            result['zip'] = 'rejected'
        elif code == 'deb':
            result['deb'] = 'rejected'
    return result


# 只读观察首发系统的默认包管理锁，不代表已经取得锁或验证了 APT 配置。
LOCK_PATHS = ('/var/lib/dpkg/lock', '/var/lib/dpkg/lock-frontend',
              '/var/lib/apt/lists/lock', '/var/cache/apt/archives/lock')


def observed_locks():
    try:
        # 复用专用麒麟 VM 已验证的初始命名空间前提；不确定则不报告空闲。
        if (os.readlink('/proc/self/ns/pid') != 'pid:[4026531836]'
                or os.readlink('/proc/self/ns/user') != 'user:[4026531837]'):
            return 'unknown'
        with open('/proc/self/mountinfo', encoding='ascii') as stream:
            mounts = stream.read(1024*1024+1)
        proc = [line.split() for line in mounts.splitlines() if line.split()[4] == '/proc']
        if (len(mounts) > 1024*1024 or len(proc) != 1 or proc[0][3] != '/'
                or proc[0][proc[0].index('-')+1] != 'proc'
                or any('hidepid=' in field or 'subset=pid' in field for field in proc[0])):
            return 'unknown'
        def identities():
            result = []
            for path in LOCK_PATHS:
                st = os.lstat(path)
                if not stat.S_ISREG(st.st_mode) or st.st_uid != 0:
                    raise ValueError('lock metadata')
                result.append((os.major(st.st_dev), os.minor(st.st_dev), st.st_ino))
            return result
        before = identities()
        with open('/proc/locks', encoding='ascii') as stream:
            text = stream.read(1024*1024+1)
        if len(text) > 1024*1024 or (text and not text.endswith('\n')):
            return 'unknown'
        occupied = set()
        for line in text.splitlines():
            match = re.fullmatch(r'\d+:\s+(?:->\s+)?(?:POSIX|FLOCK|OFDLCK)\s+(?:ADVISORY|MANDATORY)\s+(?:READ|WRITE)\s+-?\d+\s+([0-9a-fA-F]+):([0-9a-fA-F]+):(\d+)\s+\d+\s+(?:EOF|\d+)', line)
            if not match:
                return 'unknown'
            occupied.add((int(match[1], 16), int(match[2], 16), int(match[3])))
        if before != identities():
            return 'unknown'
        return 'busy' if occupied.intersection(before) else 'observedFree'
    except (OSError, ValueError, IndexError):
        return 'unknown'


def trusted_dependency_digests(simulation, files):
    # 交由原生 APT 读取现有可信索引；不自行下载、求解或验证签名。
    dependencies = {}
    for line in simulation.splitlines():
        if not line.startswith('Inst '):
            continue
        match = re.fullmatch(r'Inst ([a-z0-9][a-z0-9+.-]*)(?::amd64)?(?: \[[^\] ]+\])? \(([^ )]+) (.+) \[(amd64|all)\]\)', line)
        if not match:
            raise ValueError('invalid planned dependency')
        name, version, origin, arch = match.groups()
        if name not in files:
            if name in dependencies or origin == 'local-deb':
                raise ValueError('invalid dependency identity')
            dependencies[name] = (version, arch)
    if not dependencies:
        return {}
    import apt_pkg
    apt_pkg.init()
    apt_pkg.config.set('Dir::Cache::pkgcache', '')
    apt_pkg.config.set('Dir::Cache::srcpkgcache', '')
    cache = apt_pkg.Cache(None)
    records = apt_pkg.PackageRecords(cache)
    sources = apt_pkg.SourceList()
    sources.read_main_list()
    result = {}
    for name, (version, arch) in dependencies.items():
        hashes = set()
        for candidate in cache[name].version_list:
            if candidate.ver_str != version or candidate.arch != arch:
                continue
            for package_file, index in candidate.file_list:
                source = sources.find_index(package_file)
                if source is None or not source.is_trusted:
                    continue
                records.lookup((package_file, index))
                digest = records.hashes.find('SHA256')
                if digest is not None and re.fullmatch(r'[0-9a-f]{64}', digest.hashvalue):
                    hashes.add(digest.hashvalue)
        if len(hashes) != 1:
            raise ValueError('dependency has no unique trusted SHA256')
        result[name] = hashes.pop()
    return result


def local_transaction_matches(simulation, hook, files, dependency_digests=None):
    """只读核对 APT 动作及 DEB 身份；软件源认证由调用方的原生 APT 承担。"""
    try:
        # APT v3 在配置段之后提供实际的包动作；不输出配置段。
        if len(hook) > 512 * 1024 or not hook.startswith('VERSION 3\n') or not hook.endswith('\n'):
            return False
        _, actions = hook.split('\n\n', 1)
        expected = []
        installed = {}
        configured = set()
        for line in simulation.splitlines():
            if line.startswith(('Remv ', 'Purg ')):
                return False
            if line.startswith(('W:', 'E:', 'Warning:', 'WARNING:')) and line != 'WARNING: apt does not have a stable CLI interface. Use with caution in scripts.':
                return False
            if not line.startswith(('Inst ', 'Conf ')):
                continue
            match = re.fullmatch(r'(Inst|Conf) ([a-z0-9][a-z0-9+.-]*)(?::amd64)?(?: \[([^\] ]+)\])? \(([^ )]+) (.+) \[(amd64|all)\]\)', line)
            if not match:
                return False
            stage, name, old, version, origin, arch = match.groups()
            if ((name in files) != (origin == 'local-deb')
                    or not re.fullmatch(r'[0-9][A-Za-z0-9.+:~-]{0,127}', version)
                    or old is not None and not re.fullmatch(r'[0-9][A-Za-z0-9.+:~-]{0,127}', old)):
                return False
            for value in (old, version):
                if value is not None and native_read(['/usr/bin/dpkg', '--validate-version', value], 4096)[0] != 0:
                    return False
            if stage == 'Inst':
                if name in installed:
                    return False
                if old is not None:
                    comparison = 'le' if name in files else 'lt'
                    if native_read(['/usr/bin/dpkg', '--compare-versions', old, comparison, version], 4096)[0] != 0:
                        return False
                action = files.get(name)
                installed[name] = (old or '-', version, arch, origin)
            else:
                if name in configured or old is not None:
                    return False
                if name not in installed:
                    # 正式脚本已限定仅配置动作必须是当前同版本的目标修复。
                    if name not in files:
                        return False
                    installed[name] = (version, version, arch, origin)
                elif installed[name][1:] != (version, arch, origin):
                    return False
                configured.add(name)
                action = '**CONFIGURE**'
            expected.append((name, *installed[name][:3], action))
        actual = []
        for line in actions.splitlines():
            name, old, old_arch, old_multi, direction, version, arch, multi, action = line.split(' ', 8)
            if direction not in ('<', '=') or old_arch != ('-' if old == '-' else arch):
                return False
            if (direction == '=') != (old == version):
                return False
            if old_multi not in ('none', 'no', 'same', 'foreign', 'allowed') or multi not in ('none', 'no', 'same', 'foreign', 'allowed'):
                return False
            # 本地驱动路径必须与确认时关联一致；依赖只核对实际 APT 交付的包身份。
            # 此处不把路径或元数据视为认证，正式入口仍须保证 APT 的原生认证。
            if len(actual) >= len(expected):
                return False
            planned = expected[len(actual)]
            if planned[:4] != (name, old, version, arch):
                return False
            if planned[4] != '**CONFIGURE**':
                if not os.path.isabs(action) or (planned[4] is not None and action != planned[4]):
                    return False
                before = os.lstat(action)
                if not stat.S_ISREG(before.st_mode):
                    return False
                rc, metadata, _ = native_read(['/usr/bin/dpkg-deb', '-f', action, 'Package', 'Version', 'Architecture'], 4096)
                lines = metadata.decode('ascii').splitlines()
                expected_fields = {'Package: ' + name, 'Version: ' + version, 'Architecture: ' + arch}
                if rc != 0 or len(lines) != 3 or set(lines) != expected_fields or identity(os.lstat(action)) != identity(before):
                    return False
                if planned[4] is None and dependency_digests is not None:
                    if file_sha256(action) != dependency_digests.get(name):
                        return False
                actual.append((*planned[:4], planned[4]))
            else:
                if action != '**CONFIGURE**':
                    return False
                actual.append((name, old, version, arch, action))
        return bool(expected) and configured == set(installed) and expected == actual
    except (OSError, ValueError, TypeError, Blocked, subprocess.TimeoutExpired):
        return False


def valid_transaction_manifest(plan):
    # 生成端与判定端共用同一份事务清单合同。
    if (not isinstance(plan, dict) or set(plan) != {'simulation', 'files', 'statusPath', 'digests', 'dependencies'}
            or not isinstance(plan['files'], dict) or not isinstance(plan['digests'], dict) or not isinstance(plan['dependencies'], dict)
            or not isinstance(plan['statusPath'], str) or not isinstance(plan['simulation'], str)
            or not 0 < len(plan['simulation'].encode('utf-8')) <= 131072):
        return False
    if not all(isinstance(path, str) and os.path.isabs(path) for path in plan['files'].values()):
        return False
    paths = set(plan['files'].values())
    return (set(plan['files']) == set(COMPONENTS) and len(paths) == len(COMPONENTS)
            and os.path.isabs(plan['statusPath']) and plan['statusPath'] not in paths
            and set(plan['digests']) == paths | {plan['statusPath']}
            and not set(plan['dependencies']).intersection(plan['files'])
            and all(re.fullmatch(r'[a-z0-9][a-z0-9+.-]*', name) and isinstance(digest, str)
                    and re.fullmatch(r'[0-9a-f]{64}', digest) for name, digest in plan['dependencies'].items())
            and all(isinstance(digest, str) and re.fullmatch(r'[0-9a-f]{64}', digest)
                    for digest in plan['digests'].values()))


def transaction_manifest(simulation, files, status_path, digests, dependencies=None):
    # 输入摘要来自确认前的快照；不以当前文件内容重新定义已确认的摘要。
    plan = dict(simulation=simulation, files=files, statusPath=status_path, digests=digests,
                dependencies=trusted_dependency_digests(simulation, files) if dependencies is None else dependencies)
    if not valid_transaction_manifest(plan) or not all(file_sha256(path) == expected for path, expected in digests.items()):
        raise ValueError('transaction manifest changed or invalid')
    encoded = json.dumps(plan, ensure_ascii=False).encode('utf-8')
    if len(encoded) > 256 * 1024:
        raise ValueError('transaction manifest too large')
    return encoded


def check_local_transaction(plan_path, hook_stream):
    # 只读核对实际事务及确认时的包状态和本地文件内容。
    try:
        fd = os.open(plan_path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, 'rb') as stream:
            before = os.fstat(stream.fileno())
            if not stat.S_ISREG(before.st_mode) or not 0 < before.st_size <= 256 * 1024:
                return False
            data = stream.read(256 * 1024 + 1)
            if (len(data) != before.st_size or identity(os.fstat(stream.fileno())) != identity(before)
                    or identity(os.lstat(plan_path)) != identity(before)):
                return False
        data = data.decode('utf-8', 'strict')
        def unique_pairs(pairs):
            result = dict(pairs)
            if len(result) != len(pairs):
                raise ValueError('duplicate manifest field')
            return result
        plan = json.loads(data, object_pairs_hook=unique_pairs)
        if not valid_transaction_manifest(plan):
            return False
        for path, expected in plan['digests'].items():
            if file_sha256(path) != expected:
                return False
        if not local_transaction_matches(plan['simulation'], hook_stream.read(512 * 1024 + 1), plan['files'], plan['dependencies']):
            return False
        # 读取实际事务及包元数据期间，确认过的状态和本地文件也不能变化。
        return (all(file_sha256(path) == expected for path, expected in plan['digests'].items())
                and identity(os.lstat(plan_path)) == identity(before))
    except (OSError, ValueError, TypeError, KeyError, RecursionError):
        return False


def verify_transaction_result(plan_path):
    # APT 正常退出后，核对用户确认的每个配置动作，包括新增或升级的依赖。
    try:
        with open(plan_path, 'rb') as stream:
            data = stream.read(256 * 1024 + 1)
        if len(data) > 256 * 1024:
            return False
        plan = json.loads(data.decode('utf-8', 'strict'))
        if not valid_transaction_manifest(plan):
            return False
        for line in plan['simulation'].splitlines():
            if not line.startswith('Conf '):
                continue
            match = re.fullmatch(r'Conf ([a-z0-9][a-z0-9+.-]*)(?::amd64)? \(([^ )]+) (.+) \[(amd64|all)\]\)', line)
            if not match:
                return False
            name, version, _, arch = match.groups()
            rc, out, err = native_read(['/usr/bin/dpkg-query', '-W', '-f=${Package}\\t${Architecture}\\t${Status}\\t${Version}', name], 4096)
            expected = '\t'.join((name, arch, 'install ok installed', version)).encode('ascii')
            if rc != 0 or err or out != expected:
                return False
        return True
    except (OSError, ValueError, TypeError, Blocked, subprocess.TimeoutExpired):
        return False


def file_sha256(path):
    # 状态摘要只针对普通文件；拒绝链接及可能阻塞读取的特殊文件。
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as stream:
        before = os.fstat(stream.fileno())
        if not stat.S_ISREG(before.st_mode):
            raise ValueError('not a regular file')
        digest = hashlib.sha256()
        for block in iter(lambda: stream.read(BLOCK), b''):
            digest.update(block)
        after = os.fstat(stream.fileno())
        linked = os.lstat(path)
        if identity(before) != identity(after) or identity(after) != identity(linked):
            raise ValueError('file changed during digest')
    return digest.hexdigest()


def target_space(rows):
    # 仅估算三个已核实目标包，不包含未知依赖、配额和维护脚本峰值。
    if len(rows) != len(COMPONENTS) or any(row['action'] in ('unknown', 'conflict', 'downgrade') for row in rows):
        return 'unknown'
    changed = [row for row in rows if row['action'] != 'unchanged']
    if not changed:
        return 'noTargetChanges'
    if any(type(row.get('installedSize')) is not int or type(row.get('dataSize')) is not int
           or not 0 <= row['installedSize'] <= 999999999
           or not 1024 <= row['dataSize'] <= MAX_DEB_DATA for row in changed):
        return 'unknown'
    size = sum(max(row['installedSize']*1024, row['dataSize']) for row in changed)
    required = size + max(256*1024*1024, 2*size)
    if not 0 < required <= MAX_INT:
        return 'unknown'
    try:
        for path in ('/', '/usr', '/var', '/lib/modules', '/usr/src', '/boot', '/var/cache/apt/archives'):
            # 系统固定路径仅用于容量查询，兼容麒麟 /lib 指向 /usr/lib。
            before = os.stat(path)
            if not stat.S_ISDIR(before.st_mode):
                return 'unknown'
            v = os.statvfs(path)
            after = os.stat(path)
            if (before.st_dev, before.st_ino) != (after.st_dev, after.st_ino):
                return 'unknown'
            if not 0 < v.f_frsize <= MAX_INT or not 0 <= v.f_bavail <= MAX_INT // v.f_frsize or not 0 <= v.f_favail <= MAX_INT:
                return 'unknown'
            if v.f_flag & os.ST_RDONLY or v.f_bavail*v.f_frsize < required or v.f_favail == 0:
                return 'insufficient'
        return 'targetEstimateOnly'
    except (OSError, Blocked):
        return 'unknown'


def execution_conditions(rows, status_digest):
    # 确认后重新观察基本容量及默认锁；实际互斥仍由 APT 负责。
    try:
        version = r'[0-9][A-Za-z0-9.+:~-]{0,127}'
        if (not re.fullmatch(r'[0-9a-f]{64}', status_digest)
                or len(rows) != len(COMPONENTS) or {row['name'] for row in rows} != set(COMPONENTS)):
            return 19
        for row in rows:
            state, action = row['state'], row['action']
            if (row['architecture'] != ('all' if row['name'] == 'mwv207-dkms' else 'amd64')
                    or not re.fullmatch(version, row['target'])
                    or (row['current'] != '' if state == 'absent' else not re.fullmatch(version, row['current']))
                    or not re.fullmatch(r'[0-9a-f]{64}', row['sha256'])
                    or row['held'] is not False or type(row['requiresReinstall']) is not bool
                    or row['requiresReinstall'] and state != 'partial'
                    or action not in {'absent': ('install',), 'residual': ('install',),
                                      'installed': ('upgrade', 'unchanged'), 'partial': ('repair',)}.get(state, ())):
                return 19
            if any(type(row[key]) is not int or not lo <= row[key] <= hi for key, lo, hi in
                   (('size', 1, MAX_ZIP), ('installedSize', 0, 999999999), ('dataSize', 1024, MAX_DEB_DATA))):
                return 19
            for value in (row['target'], row['current']):
                if value and native_read(['/usr/bin/dpkg', '--validate-version', value], 4096)[0] != 0:
                    return 19
            if state in ('installed', 'partial'):
                comparison = {'upgrade': 'lt', 'unchanged': 'eq', 'repair': 'le'}[action]
                if native_read(['/usr/bin/dpkg', '--compare-versions', row['current'], comparison, row['target']], 4096)[0] != 0:
                    return 19
        if (sum(row['size'] for row in rows) > MAX_ZIP or sum(row['dataSize'] for row in rows) > MAX_GROUP_DATA
                or any(row['requiresReinstall'] for row in rows) and any(row['action'] == 'unchanged' for row in rows)):
            return 19
        if file_sha256('/var/lib/dpkg/status') != status_digest:
            return 18
        space = target_space(rows)
        if space != 'targetEstimateOnly':
            return 12 if space == 'insufficient' else 19
        locks = observed_locks()
        if locks != 'observedFree':
            return 13 if locks == 'busy' else 19
        return 0 if file_sha256('/var/lib/dpkg/status') == status_digest else 18
    except (OSError, ValueError, TypeError, KeyError, Blocked, subprocess.TimeoutExpired):
        return 19


# Linux x86_64 only. Deny network creation/connection, alternate ABI and
# descendants escaping the task session. The supervisor uses no external tool.
def prctl(option, arg):
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(option, arg, 0, 0, 0) != 0:
        raise OSError(ctypes.get_errno(), 'prctl')


def network_guard():
    class Filter(ctypes.Structure):
        _fields_ = [('code', ctypes.c_ushort), ('jt', ctypes.c_ubyte),
                    ('jf', ctypes.c_ubyte), ('k', ctypes.c_uint)]

    class Program(ctypes.Structure):
        _fields_ = [('length', ctypes.c_ushort), ('filters', ctypes.POINTER(Filter))]

    # seccomp_data.arch, then nr; x32 uses bit 30. The BPF return is EPERM.
    deny = 0x00050000 | errno.EPERM
    rules = [Filter(0x20, 0, 0, 4), Filter(0x15, 1, 0, 0xc000003e), Filter(0x06, 0, 0, deny),
             Filter(0x20, 0, 0, 0), Filter(0x45, 0, 1, 0x40000000), Filter(0x06, 0, 0, deny)]
    for nr in (41, 42, 425, 109, 112, 272, 308):  # socket/connect/io_uring/setsid/setpgid/unshare/setns
        rules.extend((Filter(0x15, 0, 1, nr), Filter(0x06, 0, 0, deny)))
    # APT 只需要匿名 UNIX 流式 IPC；数据报 socketpair 仍不得创建。
    rules.extend((Filter(0x15, 0, 7, 53), Filter(0x20, 0, 0, 16),
                  Filter(0x15, 1, 0, socket.AF_UNIX), Filter(0x06, 0, 0, deny),
                  Filter(0x20, 0, 0, 24),
                  Filter(0x54, 0, 0, 0xffffffff ^ (socket.SOCK_CLOEXEC | socket.SOCK_NONBLOCK)),
                  Filter(0x15, 1, 0, socket.SOCK_STREAM), Filter(0x06, 0, 0, deny)))
    rules.append(Filter(0x06, 0, 0, 0x7fff0000))
    array = (Filter * len(rules))(*rules)
    program = Program(len(rules), array)
    libc = ctypes.CDLL(None, use_errno=True)
    prctl(38, 1)  # no_new_privs
    if libc.prctl(22, 2, ctypes.byref(program), 0, 0) != 0:
        raise OSError(ctypes.get_errno(), 'seccomp')


def limits():
    for key, size in ((resource.RLIMIT_AS, 512*1024*1024), (resource.RLIMIT_CPU, 110),
                      (resource.RLIMIT_FSIZE, MAX_ZIP), (resource.RLIMIT_NOFILE, 64), (resource.RLIMIT_CORE, 0)):
        resource.setrlimit(key, (size, size))


CODES = {'notChecked': 12, 'platform': 10, 'resource': 11, 'space': 12, 'cancelled': 15,
         'zip': 11, 'deb': 11, 'changed': 18, 'unknown': 19, 'protocol': 20, 'busy': 13}


# 由 Qt 内嵌资源提供固定脚本字节，不从驱动目录读取可执行代码。
INSTALLER_SOURCE = ''


def real_worker(root, parent, system, task_id, _scenario, staged):
    result = inspect_resource(root, parent, system, script=INSTALLER_SOURCE, staged=staged)
    complete = result['deb'] == 'checked'
    dependencies = {0: 'simulated', 21: 'noChanges', 1: 'blocked'}.get(result['previewRc'], 'notChecked')
    result.update(protocol=1, taskId=task_id, system=list(system),
                  reinstallAll=any(row['requiresReinstall'] for row in result['rows']),
                  risks={'network': 'notChecked', 'dependencies': dependencies if complete else 'notChecked',
                         'space': target_space(result['rows']) if complete else 'snapshotChecked' if result['resource'] else 'notChecked',
                         'locks': observed_locks() if complete else 'notChecked'},
                  identity=None, trust='unverified' if result['resource'] else 'notChecked', planValid=False)
    print(json.dumps(result, ensure_ascii=False, separators=(',', ':')), flush=True)
    return CODES[result['code']]


def supervise(root, task_name, system, task_id, timeout, parent_pid, scenario=''):
    # The only supervisor is a fresh QProcess session leader. The supplied PID
    # is checked before any write/fork, and all signals target waitable children.
    import re
    if (os.getuid() == 0 or os.getpid() != os.getsid(0) or os.getpgrp() != os.getpid()
            or os.getppid() != parent_pid or not re.fullmatch(r'gpu-preflight-[0-9a-f]{32}', task_name)):
        return 19
    cancelled = False
    cleaning = False
    def cancel(*_):
        nonlocal cancelled
        if not cleaning:
            cancelled = True
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, cancel)
    if os.getppid() != parent_pid:
        return 15
    prctl(36, 1)  # child subreaper: ECHILD, not an empty /proc sample, is proof of completion
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall.restype = ctypes.c_long
    pidfd = libc.syscall(434, os.getpid(), 0)
    if pidfd < 0:
        return 19
    try:
        if libc.syscall(424, pidfd, 0, 0, 0) < 0:
            return 19
    finally:
        os.close(pidfd)
    # QProcess supplies only stdio. Close any unexpected inherited descriptors.
    for fd in os.listdir('/proc/self/fd'):
        if int(fd) > 2:
            try: os.close(int(fd))
            except OSError as exc:
                if exc.errno != errno.EBADF: raise
    os.umask(0o077)
    limits()
    network_guard()
    if cancelled:
        return 15
    runtime = '/run/user/%d' % os.getuid()
    with directory(runtime) as parent:
        st = os.fstat(parent)
        if stat.S_IMODE(st.st_mode) != 0o700 or st.st_uid != os.getuid() or not tmpfs_without_quota(parent):
            return 19
        # Conservative upper bound before HOME or the first output directory exists.
        budget(parent, st.st_dev, MAX_ZIP + TEMP_PEAK, 8)
        if not os.access('.', os.W_OK | os.X_OK, dir_fd=parent, effective_ids=True):
            return 19
        # Presence means the process may create descendants; abnormal exit
        # after this point cannot authorize another round without confirmation.
        os.mkdir(task_name, 0o700, dir_fd=parent)
        try:
            task_fd = os.open(task_name, DIR, dir_fd=parent)
            created = os.fstat(task_fd)
            owned = identity(created)[:2]
            if (created.st_uid != os.getuid() or stat.S_IMODE(created.st_mode) != 0o700
                    or created.st_dev != st.st_dev
                    or identity(os.stat(task_name, dir_fd=parent, follow_symlinks=False))[:2] != owned):
                os._exit(125)
        except OSError:
            os._exit(125)
        task = runtime + '/' + task_name
        confirmed = True
        staging = ExitStack()
        sys.stderr.write('PREFLIGHT_ACTIVE %s %d %d\n' % (task_id, *owned)); sys.stderr.flush()
        try:
            if cancelled: return 15
            staged = staging.enter_context(staged_packages(task_fd)) if not TEST_FIXTURE or scenario == 'staged-tree' else ()
            # Capture worker output separately; only the supervisor can publish it after ECHILD.
            out_r, out_w = os.pipe2(os.O_CLOEXEC)
            err_r, err_w = os.pipe2(os.O_CLOEXEC)
            selector = selectors.DefaultSelector()
            for fd in (out_r, err_r):
                os.set_blocking(fd, False)
                selector.register(fd, selectors.EVENT_READ)
            output = bytearray()
            stderr_count = 0
            overflow = False
            supervisor_pid = os.getpid()
            pid = os.fork()
            if pid == 0:
                try:
                    os.close(parent)
                    selector.close()
                    os.close(out_r); os.close(err_r)
                    os.dup2(out_w, 1); os.dup2(err_w, 2)
                    os.close(out_w); os.close(err_w)
                    prctl(1, signal.SIGKILL)
                    if os.getppid() != supervisor_pid: os._exit(19)
                    os.environ['HOME'] = task
                    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
                        signal.signal(sig, signal.SIG_DFL)
                    code = worker(root, task_fd, system, task_id, scenario, staged)
                    sys.stdout.flush(); sys.stderr.flush()
                    os._exit(code)
                except BaseException:
                    os._exit(19)
            confirmed = False
            primary = None
            def drain():
                nonlocal stderr_count, overflow
                for key, _ in selector.select(0):
                    data = os.read(key.fd, BLOCK)
                    if not data:
                        selector.unregister(key.fd)
                        continue
                    if key.fd == out_r:
                        if len(data) > 256*1024-len(output): overflow = True
                        elif not overflow: output.extend(data)
                    else:
                        stderr_count += len(data)
                        if stderr_count > 64*1024: overflow = True
            def reap():
                nonlocal primary
                for _ in range(1024):
                    try: child, status = os.waitpid(-1, os.WNOHANG)
                    except ChildProcessError: return True
                    except InterruptedError: continue
                    if not child: return False
                    if child == pid:
                        primary = os.WEXITSTATUS(status) if os.WIFEXITED(status) else 19
                return False

            def signal_children(sig):
                # Descendants cannot change process group/session under seccomp.
                # pidfds plus a second direct-parent check avoid PID-reuse signals.
                children = '/proc/self/task/%d/children' % os.getpid()
                with open(children) as stream: pids = list(map(int, stream.read().split()))
                for child in pids:
                    fd = libc.syscall(434, child, 0)
                    if fd < 0:
                        if ctypes.get_errno() == errno.ESRCH: continue
                        raise OSError('pidfd')
                    try:
                        with open(children) as stream:
                            if child not in map(int, stream.read().split()): continue
                        if libc.syscall(424, fd, int(sig), 0, 0, 0) < 0 and ctypes.get_errno() != errno.ESRCH:
                            raise OSError('signal')
                    finally: os.close(fd)

            deadline = time.monotonic() + timeout
            try:
                os.close(out_w); os.close(err_w)
                while not cancelled and not overflow and time.monotonic() < deadline and os.getppid() == parent_pid:
                    drain()
                    if reap():
                        confirmed = True
                        # ECHILD means all pipe writers are gone (we closed our own).
                        while selector.get_map() and not overflow and time.monotonic() < deadline:
                            drain()
                        if not selector.get_map() and not overflow and primary is not None:
                            # finally removes the task root before the caller publishes the result.
                            return primary, bytes(output)
                        return 19, b''
                    if primary is not None: break
                    time.sleep(.01)
            finally:
                if not confirmed:
                    cleaning = True
                    # Still the owned session leader: no unrelated process can
                    # join this session. Signal TERM to the entire group once.
                    os.killpg(os.getpgrp(), signal.SIGTERM)
                    for sig, grace in ((signal.SIGTERM, .5), (signal.SIGKILL, 1.5)):
                        until = time.monotonic() + grace
                        while time.monotonic() < until:
                            try:
                                if reap():
                                    confirmed = True
                                    break
                                signal_children(sig)
                            except OSError:
                                pass
                            time.sleep(.01)
                        if confirmed: break
                selector.close()
                os.close(out_r); os.close(err_r)
            return (15 if confirmed and cancelled else 19), b''
        finally:
            if confirmed:
                try:
                    # 已确认子树结束；只回收预建的本轮文件，未知条目由 rmdir 拒绝。
                    staging.close()
                    parent_id = identity(os.fstat(parent))
                    if (identity(os.stat(task_name, dir_fd=parent, follow_symlinks=False))[:2] != owned
                            or identity(os.fstat(parent)) != parent_id):
                        os._exit(125)
                    os.rmdir(task_name, dir_fd=parent)
                    if os.fstat(task_fd).st_nlink != 0:
                        os._exit(125)
                    os.close(task_fd)
                except (OSError, Blocked):
                    os._exit(125)
            else:
                # Fail closed: no cleanup/publish while the process tree is unconfirmed.
                os._exit(125)


worker = real_worker
TEST_FIXTURE = False


def main():
    if len(sys.argv) != (11 if TEST_FIXTURE else 10): return 20
    root, name, task, family, version, cpu, deb, duration, parent = sys.argv[1:10]
    system = (family, version, cpu, deb)
    if not target_system(system): return 10
    if not root.startswith('/') or len(root.encode('utf-8')) > 4096: return 20
    try:
        result = supervise(root, name, system, task, int(duration)/1000, int(parent), sys.argv[10] if len(sys.argv)==11 else '')
    except (OSError, ValueError, Blocked):
        result = 19
    rc, output = result if isinstance(result, tuple) else (result, b'')
    # Only the supervisor emits this confirmation, after its cleanup finally.
    sys.stderr.write('PREFLIGHT_REAPED '+task+'\n'); sys.stderr.flush()
    if output: sys.stdout.buffer.write(output); sys.stdout.buffer.flush()
    return rc


if __name__ == '__main__' and sys.argv[1:2] == ['--prepare-transaction-manifest']:
    # 仅生成数据，必须沿用确认前保存的摘要；不调用包管理器。
    if len(sys.argv) != 12:
        sys.exit(20)
    try:
        triples = list(zip(sys.argv[3::3], sys.argv[4::3], sys.argv[5::3]))
        files = {name: path for name, path, _ in triples}
        digests = {path: digest for _, path, digest in triples}
        digests['/var/lib/dpkg/status'] = sys.argv[2]
        simulation = sys.stdin.buffer.read(131073).decode('utf-8', 'strict')
        sys.stdout.buffer.write(transaction_manifest(simulation, files, '/var/lib/dpkg/status', digests))
    except (ValueError, OSError, Blocked, KeyError, ImportError, RuntimeError):
        sys.exit(18)
    sys.exit(0)

if __name__ == '__main__' and sys.argv[1:2] == ['--check-local-transaction']:
    # APT 前置检查入口仅返回判定，不执行安装或其它系统操作。
    if len(sys.argv) != 3:
        sys.exit(20)
    sys.exit(0 if check_local_transaction(sys.argv[2], sys.stdin) else 18)

if __name__ == '__main__' and sys.argv[1:2] == ['--verify-transaction-result']:
    sys.exit(0 if len(sys.argv) == 3 and verify_transaction_result(sys.argv[2]) else 19)

if __name__ == '__main__' and sys.argv[1:2] == ['--check-execution-conditions']:
    if len(sys.argv) != 3:
        sys.exit(20)
    try:
        data = sys.stdin.buffer.read(16385)
        if len(data) > 16384:
            sys.exit(19)
        parsed = parse_preview(1, data)
        if parsed['deb'] != 'checked':
            sys.exit(19)
        sys.exit(execution_conditions(parsed['rows'], sys.argv[2]))
    except (ValueError, OSError, Blocked):
        sys.exit(19)
