"""Linux-only bounded supervisor. Only children adopted by this process are reaped."""
import ctypes
import errno
import os
import signal
import subprocess
import sys
import time
from pathlib import Path


def supervise(seconds, command):
    # Adopt descendants even when GNU timeout/CTest creates another process group.
    if ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0) != 0:
        raise OSError('cannot establish child subreaper')
    cancelled = False

    def cancel(*_):
        nonlocal cancelled
        cancelled = True

    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, cancel)
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall.restype = ctypes.c_long
    # Verify the supported kernel primitives before starting any workload.
    fd = libc.syscall(434, os.getpid(), 0)
    if fd < 0:
        raise OSError('pidfd unavailable')
    try:
        if libc.syscall(424, fd, 0, 0, 0) < 0:
            raise OSError('pidfd signal unavailable')
    finally:
        os.close(fd)

    proc = subprocess.Popen(command, start_new_session=True, stdin=subprocess.DEVNULL, close_fds=True)
    primary = None
    fault = False

    def reap():
        nonlocal primary
        # One waiter owns all statuses; procfs is only a signal target hint.
        # Bound each drain pass even if children keep exiting during cleanup.
        for _ in range(1024):
            try:
                pid, status = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                return True  # ECHILD: no direct or adopted descendants remain.
            except InterruptedError:
                continue
            if pid == 0:
                return False
            if pid == proc.pid:
                primary = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status)
                proc.returncode = primary  # suppress Popen's own wait/destructor polling
        return False

    def note(message):
        try:
            print(message, flush=True)
        except OSError:
            pass  # a disconnected output channel must not interrupt cleanup

    def failed(exc):
        nonlocal fault
        if not fault:
            note('SUPERVISOR_FAULT ' + type(exc).__name__)
        fault = True

    def direct_children(pid):
        result = set()
        try:
            for task in (Path('/proc') / str(pid) / 'task').iterdir():
                try:
                    result.update(map(int, (task/'children').read_text().split()))
                except (FileNotFoundError, ProcessLookupError):
                    pass
        except (FileNotFoundError, ProcessLookupError):
            pass
        return result

    def terminate(sig, parent=None):
        if parent is None:
            parent = os.getpid()
        for pid in direct_children(parent):
            fd = libc.syscall(434, pid, 0)  # pidfd_open (Python 3.8, Linux x86_64)
            if fd < 0:
                if ctypes.get_errno() == errno.ESRCH:
                    continue
                raise OSError('pidfd unavailable')
            try:
                if pid not in direct_children(parent):
                    continue
                terminate(sig, pid)
                if libc.syscall(424, fd, int(sig), 0, 0) < 0 and ctypes.get_errno() != errno.ESRCH:
                    raise OSError('pidfd signal failed')
            finally:
                os.close(fd)

    completed_primary = None
    try:
        deadline = time.monotonic() + seconds
        while not cancelled and time.monotonic() < deadline:
            if reap():
                if primary is None:
                    return None
                return primary if primary >= 0 else 128-primary
            if primary is not None:
                completed_primary = primary if primary >= 0 else 128-primary
                break  # primary left live descendants: terminate and reap them
            time.sleep(.05)
    except Exception as exc:
        failed(exc)

    # Every post-launch observation/signal fault enters or stays in bounded cleanup.
    # Repeated KILL catches descendants newly adopted after their parent exits.
    for sig, grace in ((signal.SIGTERM, 2), (signal.SIGKILL, 5)):
        limit = time.monotonic() + grace
        sent = False
        while time.monotonic() < limit:
            try:
                if reap():
                    if primary is None:
                        return None
                    note('OWNED_CHILDREN_REAPED')
                    if fault:
                        return 1
                    # Keep the primary's real failure status if it exited before
                    # cancellation. A zero with leaked descendants is not success.
                    return completed_primary or 124
            except Exception as exc:
                failed(exc)
            try:
                if not sent or sig == signal.SIGKILL:
                    terminate(sig)
                    sent = True
            except Exception as exc:
                failed(exc)
            time.sleep(.05)
    note('OWNED_CHILDREN_NOT_REAPED')
    return None


def main():
    # fd 3 is opened by the entry shell in this run's exclusive pending file.
    # Only the supervisor writes it; Popen closes it in the worker. The shell
    # requires BOTH a valid record and supervisor exit 0 (never worker stdout).
    try:
        os.fstat(3)
        rc = supervise(int(sys.argv[1]), sys.argv[2:])
        if rc is None:
            return 125
        record = ('REAPED %d\n' % rc).encode('ascii')
        if os.write(3, record) != len(record):
            return 125
        return 0
    except Exception as exc:
        print('SUPERVISOR_UNCONFIRMED ' + type(exc).__name__, flush=True)
        return 125


if __name__ == '__main__':
    sys.exit(main())
