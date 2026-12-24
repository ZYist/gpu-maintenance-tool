"""Read/copy only the approved ZIP, with Linux directory-relative descriptors."""
import hashlib
import os
import shutil
import signal
import stat
import sys
from contextlib import contextmanager
from pathlib import Path

APPROVED = '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13'
RELEASE_NAME = 'JM9_1.7.4-driver-kos-desktop-release-x86_64.zip'
DIR = os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0) | getattr(os, 'O_NOFOLLOW', 0)
READ = os.O_RDONLY | getattr(os, 'O_NOFOLLOW', 0) | getattr(os, 'O_NONBLOCK', 0)
BUNDLES = ('default', '中文 空格')


def configured_source():
    value = os.environ.get('GPU_DRIVER_ASSET', '')
    source = Path(value)
    if (not source.is_absolute() or value.endswith('/') or '//' in value
            or {'.', '..'}.intersection(value.split('/')) or any(ord(c) < 32 or ord(c) == 127 for c in value)):
        raise ValueError('ASSET_PATH_REQUIRED')
    if source.name != RELEASE_NAME:
        raise ValueError('ASSET_NOT_APPROVED')
    return source


def identity(s):
    return (s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns)


@contextmanager
def directory(path):
    path = Path(os.path.abspath(path))
    fd = os.open('/', DIR)
    try:
        for part in path.parts[1:]:
            nxt = os.open(part, DIR, dir_fd=fd)
            os.close(fd)
            fd = nxt
        before = identity(os.fstat(fd))[:2]
        yield fd
        if identity(os.stat(path, follow_symlinks=False))[:2] != before:
            raise ValueError('ASSET_DIRECTORY_CHANGED')
    finally:
        os.close(fd)


@contextmanager
def child(parent, name, create=False):
    if create:
        os.mkdir(name, 0o700, dir_fd=parent)
    fd = os.open(name, DIR, dir_fd=parent)
    try:
        if os.fstat(fd).st_uid != os.getuid() or stat.S_IMODE(os.fstat(fd).st_mode) != 0o700:
            raise ValueError('ASSET_DIRECTORY_OWNER')
        yield fd
        if identity(os.stat(name, dir_fd=parent, follow_symlinks=False))[:2] != identity(os.fstat(fd))[:2]:
            raise ValueError('ASSET_DIRECTORY_CHANGED')
    finally:
        os.close(fd)


def check_file(parent, name, expected, out=None):
    fd = os.open(name, READ, dir_fd=parent)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= 134217728:
            raise ValueError('ASSET_MISMATCH')
        before = identity(info)
        digest = hashlib.sha256()
        count = 0
        while True:
            data = os.read(fd, 1024*1024)
            if not data:
                break
            count += len(data)
            if count > info.st_size:
                raise ValueError('ASSET_CHANGED')
            digest.update(data)
            if out is not None:
                budget(out, info.st_size-count+len(data), 0)
                if os.write(out, data) != len(data):
                    raise ValueError('ASSET_SHORT_WRITE')
        if count != info.st_size or digest.hexdigest() != expected or identity(os.fstat(fd)) != before or identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) != before:
            raise ValueError('ASSET_MISMATCH')
        return before
    finally:
        os.close(fd)


def source_record(source, expected):
    with directory(source.parent) as fd:
        return check_file(fd, source.name, expected)


def budget(fd, size, inodes):
    s = os.fstatvfs(fd)
    if s.f_frsize <= 0 or s.f_bavail < 0 or s.f_favail < 0:
        raise ValueError('ASSET_SPACE_UNKNOWN')
    if s.f_bavail*s.f_frsize < size+16777216:
        raise ValueError('ASSET_SPACE')
    if s.f_favail < max(inodes, 1):
        raise ValueError('ASSET_INODES')


def prepare(source, expected, dest):
    # The parent is a new private run asset directory. Every write uses a held
    # directory descriptor and an exclusive file create, never a followed link.
    before = source_record(source, expected)
    with directory(dest.parent) as parent, directory(source.parent) as origin:
        budget(parent, 2*before[2], 16)
        owned = None
        # Defer asynchronous cancellation only over mkdir + ownership registration.
        # Unblock inside the cleanup try so a pending signal takes the same path.
        mask = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM, signal.SIGINT, signal.SIGHUP})
        try:
            try:
                os.mkdir(dest.name, 0o700, dir_fd=parent)
                owned = identity(os.stat(dest.name, dir_fd=parent, follow_symlinks=False))[:2]
            finally:
                signal.pthread_sigmask(signal.SIG_SETMASK, mask)
            with child(parent, dest.name) as real:
                for i, bundle in enumerate(BUNDLES):
                    budget(real, (2-i)*before[2], 8)
                    with child(real, bundle, True) as bundle_fd, child(bundle_fd, 'kylin', True) as kylin:
                        out = os.open(source.name, os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW, 0o600, dir_fd=kylin)
                        try:
                            if check_file(origin, source.name, expected, out) != before:
                                raise ValueError('ASSET_CHANGED')
                        finally:
                            os.close(out)
                        check_file(kylin, source.name, expected)
                with child(real, 'no-package', True):
                    pass
            if source_record(source, expected) != before:
                raise ValueError('ASSET_CHANGED')
        except BaseException:
            # shutil.rmtree on supported Linux uses fd-relative no-follow walk.
            # Use the held parent via proc fd so ancestor replacement cannot redirect cleanup.
            if owned is not None:
                try:
                    if identity(os.stat(dest.name, dir_fd=parent, follow_symlinks=False))[:2] != owned:
                        raise ValueError('ASSET_DIRECTORY_CHANGED')
                    shutil.rmtree('/proc/self/fd/%d/%s' % (parent, dest.name))
                except (OSError, ValueError):
                    print('ASSET_INCOMPLETE_ISOLATED', file=sys.stderr, flush=True)
            else:
                print('ASSET_INCOMPLETE_ISOLATED', file=sys.stderr, flush=True)
            raise


def evidence(source, expected, root):
    records = [source_record(source, expected)]
    with directory(root.parent) as parent, child(parent, root.name) as real, child(parent, 'fake') as fake:
        if set(os.listdir(parent)) != {'real', 'fake'} or set(os.listdir(real)) != set(BUNDLES)|{'no-package'} or os.listdir(fake):
            raise ValueError('ASSET_LAYOUT')
        for bundle in BUNDLES:
            with child(real, bundle) as b, child(b, 'kylin') as k:
                if os.listdir(b) != ['kylin'] or os.listdir(k) != [source.name]:
                    raise ValueError('ASSET_LAYOUT')
                records.append(check_file(k, source.name, expected))
        with child(real, 'no-package') as empty:
            if os.listdir(empty):
                raise ValueError('ASSET_LAYOUT')
    if len({r[:2] for r in records}) != 3:
        raise ValueError('ASSET_ALIAS')
    return records


def main():
    action, expected = sys.argv[1:3]
    if expected != APPROVED:
        raise ValueError('ASSET_NOT_APPROVED')
    source = configured_source()
    def cancel(*_):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
        raise InterruptedError('ASSET_CANCELLED')
    signal.signal(signal.SIGTERM, cancel)
    signal.signal(signal.SIGINT, cancel)
    signal.signal(signal.SIGHUP, cancel)
    if action == 'source':
        print(':'.join(map(str, source_record(source, expected))))
    elif action == 'prepare':
        prepare(source, expected, Path('assets/real'))
    elif action == 'evidence':
        print('asset_sha256='+expected)
        for row in evidence(source, expected, Path('assets/real')):
            print(':'.join(map(str,row)))
    else:
        raise ValueError('ASSET_ACTION')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as exc:
        print(str(exc) if isinstance(exc, ValueError) else 'ASSET_IO_ERROR', file=sys.stderr)
        sys.exit(1)
