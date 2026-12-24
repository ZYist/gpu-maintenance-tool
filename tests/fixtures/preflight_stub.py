"""FAKE worker only, executed by the same trusted supervisor as the real worker."""
import json
import os
import signal
import socket
import sys
import time

TEST_FIXTURE = True


# This override exists only in the test-core appended bytes.
_real_network_guard = network_guard

def network_guard():
    if len(sys.argv) == 11 and sys.argv[10] == 'guard-fail':
        prctl(22, 99)
    _real_network_guard()


# Inject an actual rename after the supervisor's final pathname identity check.
_original_stat = os.stat
_supervisor_pid = os.getpid()
_swapped = False

def cleanup_race_stat(path, *args, **kwargs):
    global _swapped
    st = _original_stat(path, *args, **kwargs)
    if (not _swapped and os.getpid() == _supervisor_pid and len(sys.argv) == 11
            and sys.argv[10] == 'cleanup-root-swap' and path == sys.argv[2]
            and os.path.exists(sys.argv[1]+'/replacement/sentinel')):
        _swapped = True
        task = os.environ['HOME']
        os.rename(task, sys.argv[1]+'/moved')
        os.rename(sys.argv[1]+'/replacement', task)
    return st

os.stat = cleanup_race_stat


def worker(root, parent, system, task_id, scenario, staged):
    # Only test-core selects this code; all paths here designate synthetic fixtures.
    result = {'protocol': 1, 'taskId': task_id, 'status': 'blocked', 'code': 'resource',
              'system': list(system), 'resource': None, 'match': 'notChecked', 'zip': 'notChecked',
              'deb': 'notChecked', 'rows': [], 'risks': {'network': 'notChecked', 'space': 'notChecked', 'locks': 'notChecked', 'dependencies': 'notChecked'},
              'identity': None, 'trust': 'notChecked', 'planValid': False, 'reinstallAll': False,
              'preview': '', 'previewRc': -1}
    if scenario in ('cleanup-root-swap', 'cleanup-foreign', 'recovery-foreign'):
        task = os.environ['HOME']
        with open(root+'/task-path', 'w') as f: f.write(task)
        with open(root+'/worker', 'w') as f: f.write(str(os.getpid()))
        if scenario == 'cleanup-root-swap':
            os.mkdir(root+'/replacement', 0o700)
            sentinel = root+'/replacement/sentinel'
        else:
            # Same uid, matching name, but not an object made by snapshot_directory.
            inner = task+'/gpu-preflight-'+'a'*32
            os.mkdir(inner, 0o700)
            sentinel = inner+'/snapshot.zip'
        with open(sentinel, 'wb') as f: f.write(b'FAKE sentinel untouched')
        if scenario == 'recovery-foreign':
            os.kill(os.getppid(), signal.SIGKILL)
            os._exit(19)
        print(json.dumps(result), flush=True)
        return 11
    if scenario == 'guard-fail':
        with open(root+'/guard-ran', 'w') as f: f.write('FAKE guard bypassed')
    if scenario == 'network':
        for family in (socket.AF_INET, socket.AF_INET6, socket.AF_UNIX):
            try:
                sock = socket.socket(family, socket.SOCK_STREAM)
            except PermissionError:
                continue
            sock.close()
            return 19
        # 匿名本地 IPC 必须可用，但其他地址族的 socketpair 仍由 guard 拒绝。
        left, right = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        with left, right:
            left.sendall(b'IPC')
            if right.recv(3) != b'IPC':
                return 19
        for family, kind in ((socket.AF_INET, socket.SOCK_STREAM), (socket.AF_INET6, socket.SOCK_STREAM),
                             (socket.AF_UNIX, socket.SOCK_DGRAM)):
            try:
                pair = socket.socketpair(family, kind)
            except PermissionError:
                continue
            for sock in pair:
                sock.close()
            return 19
        if ctypes.CDLL(None, use_errno=True).syscall(425, 1, 0) != -1 or ctypes.get_errno() != errno.EPERM:
            return 19
        result['code'] = 'resource'
    if scenario in ('tree','crash-tree','timeout','supervisor-crash','staged-tree'):
        if scenario == 'staged-tree':
            assert len(staged) == len(RELEASE_FILES)
            for fd in staged:
                os.write(fd, b'FAKE partial DEB')
        child = os.fork()
        if child == 0:
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            grandchild = os.fork()
            if grandchild == 0:
                with open(root+'/grandchild', 'w') as f: f.write(str(os.getpid()))
                while True: time.sleep(.1)
            with open(root+'/child', 'w') as f: f.write(str(os.getpid()))
            while True: time.sleep(.1)
        with open(root+'/worker', 'w') as f: f.write(str(os.getpid()))
        if scenario in ('crash-tree','supervisor-crash'):
            end = time.monotonic()+1
            while not os.path.exists(root+'/grandchild') and time.monotonic()<end: time.sleep(.01)
            if scenario == 'supervisor-crash':
                # Leave a bounded, actual private partial snapshot for Qt recovery.
                with snapshot_directory(parent, 16) as (fd, check):
                    check(16, 1)
                    os.write(fd, b'FAKE-partial')
                    time.sleep(.2)
                    os.kill(os.getppid(), signal.SIGKILL)
                    os._exit(19)
            os._exit(19)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        while True: time.sleep(.1)
    if scenario == 'missing': return 11
    if scenario == 'bad': print('{'); return 11
    if scenario == 'invalid-utf8': sys.stdout.buffer.write(b'{\"x\":\"\xff\"}\n'); return 11
    if scenario == 'unknown-field': result['extra'] = True
    if scenario == 'nested-duplicate':
        print(json.dumps(result).replace('\"network\": \"notChecked\"', '\"network\": \"notChecked\", \"networ\\u006b\": \"notChecked\"')); return 11
    if scenario == 'stdout': print('x' * (256*1024+1)); return 11
    if scenario == 'stderr': print('x' * (64*1024+1), file=sys.stderr); return 11
    if scenario == 'wrong-task': result['taskId'] = '999'
    if scenario == 'wrong-type': result['planValid'] = 0
    if scenario == 'missing-field': del result['trust']
    data = json.dumps(result, separators=(',', ':'))
    if scenario == 'duplicate': data = data.replace('"protocol":1', '"protocol":1,"protocol":1')
    print(data, flush=True)
    if scenario == 'extra': print(data, flush=True)
    return 0 if scenario == 'wrong-rc' else 11
