"""Read-only developer VM baseline; fixed live paths, no package solver or desktop input."""
import collections
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys

HOME = os.environ.get('HOME') or str(Path.home())
SDK_ROOT = os.environ.get('GPU_QT_SDK_ROOT') or HOME + '/work/gpu-maintenance-tool/sdk/qt5-5.12.12-update6/root'
ENV = {'PATH': '/usr/bin:/bin', 'HOME': HOME, 'LANG': 'C.UTF-8', 'LC_ALL': 'C',
       'GPU_QT_SDK_ROOT': SDK_ROOT}
LOCKS = ('/var/lib/dpkg/lock', '/var/lib/dpkg/lock-frontend', '/var/lib/apt/lists/lock',
         '/var/cache/apt/archives/lock')
LOCK_METADATA = set(LOCKS) | {'/var/lib/dpkg/triggers/Lock'}
PRIVATE_DIRS = {'/var/lib/apt/lists/partial', '/var/cache/apt/archives/partial'}
GROUPS = {'dpkg': '/var/lib/dpkg', 'apt-state': '/var/lib/apt',
          'apt-cache': '/var/cache/apt', 'apt-config': '/etc/apt',
          'dpkg-config': '/etc/dpkg'}
PACKAGES = '''apt dpkg python3 python3-apt gcc g++ make cmake pkg-config
libqt5core5a libqt5widgets5 libqt5gui5 libqt5test5 libqt5dbus5
python3-pyatspi at-spi2-core python3-gi gir1.2-gtk-3.0 gir1.2-glib-2.0
libgtk-3-0 libgdk-pixbuf2.0-0 libx11-6 libxres1 libatspi2.0-0
xdotool wmctrl x11-utils imagemagick libglib2.0-bin dbus dbus-x11
xserver-xorg-core unzip zlib1g-dev'''.split()
# dbus-x11 is informative, not an actual test dependency (session socket is).
DESKTOP_PACKAGES = set('python3-pyatspi at-spi2-core python3-gi gir1.2-gtk-3.0 gir1.2-glib-2.0 libgtk-3-0 libgdk-pixbuf2.0-0 libxres1 libatspi2.0-0 xdotool wmctrl x11-utils imagemagick libglib2.0-bin xserver-xorg-core'.split())
OPTIONAL_PACKAGES = {'dbus-x11'}
BLOCK = []
STABLE = {}


def need(condition, message):
    if not condition:
        BLOCK.append(message)
    return condition


def run(args, timeout=10, env=None):
    p = subprocess.run(args, env=env or ENV, stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    return p.returncode, p.stdout.decode('utf-8', 'replace').strip(), p.stderr


def output(args, timeout=10, env=None):
    rc, text, err = run(args, timeout, env)
    if rc != 0 or err:
        # Do not publish unexpected diagnostics (could contain credentials).
        raise RuntimeError('command failed/warned: ' + args[0] + ' rc=' + str(rc))
    return text


def parse_locks(text):
    rows = []
    for line in text.splitlines():
        m = re.fullmatch(r'\d+:\s+(?:->\s+)?(POSIX|FLOCK|OFDLCK)\s+(ADVISORY|MANDATORY)\s+(READ|WRITE)\s+(-?\d+)\s+([0-9a-fA-F]+):([0-9a-fA-F]+):(\d+)\s+(\d+)\s+(EOF|\d+)', line)
        if not m or (int(m[4]) <= 0 and not (m[1] == 'OFDLCK' and m[4] == '-1')):
            raise ValueError('unknown lock row')
        rows.append((int(m[5],16), int(m[6],16), int(m[7])))
    return rows


def lock_snapshot(read_locks):
    before = {p: os.lstat(p) for p in LOCKS}
    if any(not stat.S_ISREG(s.st_mode) or s.st_uid != 0 or s.st_gid != 0 or stat.S_IMODE(s.st_mode) != 0o640 for s in before.values()):
        raise ValueError('unexpected lock metadata')
    locks = parse_locks(read_locks())
    if any(metadata(os.lstat(p)) != metadata(s) for p,s in before.items()):
        raise ValueError('lock identity changed')
    rows = {}
    for p,s in before.items():
        ident = (os.major(s.st_dev), os.minor(s.st_dev), s.st_ino)
        matches = ['occupied'] * locks.count(ident)
        rows[p] = {'identity': '%x:%x:%d' % ident, 'occupants': matches}
        need(not matches, 'occupied or waiting lock: ' + p)
    return rows


def lock_process_state():
    # Supported dedicated Linux VM: initial PID/user namespaces, unrestricted proc.
    # The kernel's initial namespace inode constants are observed on this VM.
    mounts = Path('/proc/self/mountinfo').read_text().splitlines()
    proc = [line.split() for line in mounts if line.split()[4] == '/proc']
    need(len(proc) == 1 and proc[0][3] == '/' and proc[0][proc[0].index('-')+1] == 'proc'
         and not any('hidepid=' in x or 'subset=pid' in x for x in proc[0]), 'unexpected /proc visibility')
    need(os.readlink('/proc/self/ns/pid') == 'pid:[4026531836]' and os.readlink('/proc/self/ns/user') == 'user:[4026531837]', 'not initial Linux namespaces')
    need(Path('/proc/1/comm').read_text().strip() == 'systemd' and
         re.search(r'^Uid:\s+0\s+0\s+0\s+0$', Path('/proc/1/status').read_text(), re.M) and
         Path('/proc/self/uid_map').read_text().split() == ['0','0','4294967295'] and
         Path('/proc/1/uid_map').read_text().split() == ['0','0','4294967295'] and
         re.search(r'^NSpid:\s+\d+$', Path('/proc/self/status').read_text(), re.M), 'root process visibility missing')
    def read_locks():
        with open('/proc/locks') as f:
            text = f.read(1024*1024+1)
        if len(text) > 1024*1024 or (text and not text.endswith('\n')):
            raise ValueError('oversized/truncated locks')
        return text
    rows = lock_snapshot(read_locks)
    if lock_snapshot(read_locks) != rows:
        raise ValueError('lock observation changed')
    # Exact executables and script aliases, not substring grep (wpsupdateserver is unrelated).
    names = {'apt', 'apt-get', 'aptitude', 'apt.systemd.daily', 'apt-helper', 'dpkg', 'dpkg-deb',
             'dpkg-preconfigure', 'dpkg-reconfigure', 'dpkg-trigger', 'unattended-upgrade',
             'unattended-upgrades', 'packagekitd', 'aptd', 'synaptic', 'update-manager',
             'do-release-upgrade', 'mintupdate', 'kylin-update-manager', 'kylin-software-center'}
    prefixes = {name[:15] for name in names}
    found, background, hidden = [], [], 0
    for p in Path('/proc').iterdir():
        if not p.name.isdigit():
            continue
        try:
            comm = (p / 'comm').read_text().strip()
            raw = (p / 'cmdline').read_bytes().split(b'\0')
            tokens = [os.path.basename(os.fsdecode(x)) for x in raw[:5] if x]
            if tokens[:1] in (['kylin-software-properties-service'], ['kylin-software-center-plugin-synchrodata']):
                background.append({'pid': int(p.name), 'name': tokens[0], 'comm': comm})
                continue
            if comm in prefixes or any(x in names for x in tokens[:1]) or (
                    comm.startswith(('python', 'bash', 'sh', 'sudo', 'dash')) and any(x in names for x in tokens[1:])):
                found.append({'pid': int(p.name), 'uid': (p / 'status').stat().st_uid, 'comm': 'package-manager'})
        except (FileNotFoundError, ProcessLookupError):
            continue  # process exited while enumerating
        except PermissionError:
            hidden += 1
    need(hidden == 0, 'package process visibility unknown')
    need(not found, 'package management related process observed')
    return {'locks': rows, 'package_processes': sorted(found, key=lambda x: x['pid']), 'hidden_processes': hidden, 'background_package_services': sorted(background, key=lambda x: x['pid']),
            'pid_namespace': os.readlink('/proc/self/ns/pid')}


def metadata(s):
    return (s.st_dev, s.st_ino, s.st_mode, s.st_uid, s.st_gid, s.st_size, s.st_mtime_ns, s.st_ctime_ns)


def summarize(root, fixture_root):
    h = hashlib.sha256()
    counts = collections.Counter()
    unknown = []
    def visit(p):
        logical = "/" + Path(p).relative_to(fixture_root).as_posix()
        config = root.startswith((str(fixture_root / "etc/apt"), str(fixture_root / "etc/dpkg")))
        # Never open, hash, enumerate inside, or include metadata for auth/secret paths.
        if logical in ('/etc/apt/auth.conf', '/etc/apt/auth.conf.d'):
            counts['secret_excluded'] += 1
            return
        try:
            s = os.lstat(p)
            m = metadata(s)
            if logical in LOCK_METADATA and (not stat.S_ISREG(s.st_mode) or (fixture_root == Path('/') and (s.st_uid != 0 or s.st_gid != 0 or stat.S_IMODE(s.st_mode) != (0o600 if logical.endswith('/Lock') else 0o640)))):
                raise OSError('unexpected lock type/owner')
            if logical in PRIVATE_DIRS and not stat.S_ISDIR(s.st_mode):
                raise OSError('unexpected partial type')
            if not stat.S_ISREG(s.st_mode) or logical in LOCK_METADATA:
                h.update(json.dumps([logical, m], ensure_ascii=True).encode() + b'\0')
            if stat.S_ISDIR(s.st_mode):
                counts['directories'] += 1
                if logical in PRIVATE_DIRS and not os.access(p, os.R_OK | os.X_OK):
                    if s.st_uid != 100 or s.st_gid != 0 or stat.S_IMODE(s.st_mode) != 0o700:
                        raise OSError('unknown private partial')
                    counts['expected_private_directory'] += 1
                    if metadata(os.lstat(p)) != m: raise OSError('changed partial')
                    return
                for n in sorted(os.listdir(p)):
                    visit(os.path.join(p, n))
            elif stat.S_ISREG(s.st_mode):
                if logical in LOCK_METADATA:
                    counts['lock_metadata_only'] += 1
                    if metadata(os.lstat(p)) != m: raise OSError('changed lock')
                    return
                fd = os.open(p, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
                with os.fdopen(fd, 'rb') as f:
                    if metadata(os.fstat(f.fileno())) != m:
                        raise OSError('changed identity')
                    digest = hashlib.sha256()
                    if config:
                        # Refuse to emit digest of config containing inline authentication.
                        data = f.read(16 * 1024 * 1024 + 1)
                        if len(data) > 16 * 1024 * 1024:
                            raise OSError('config exceeds limit')
                        if sensitive_config(data, logical):
                            counts['sensitive_config_not_hashed'] += 1
                            raise OSError('sensitive config')
                        digest.update(data)
                    else:
                        for block in iter(lambda: f.read(1024 * 1024), b''):
                            digest.update(block)
                    if metadata(os.fstat(f.fileno())) != m:
                        raise OSError('changed during read')
                h.update(json.dumps([logical, m], ensure_ascii=True).encode() + b'\0')
                h.update(digest.digest())
                counts['regular_read'] += 1
            elif stat.S_ISLNK(s.st_mode):
                # Don't silently treat linked configuration/index content as known.
                counts['symlink'] += 1
                link = os.readlink(p)
                target = os.path.realpath(p)
                allowed_links = {'/etc/apt/trusted.gpg.d/ubuntukylin-archive-keyring.gpg': '/usr/share/keyrings/ubuntukylin-archive-keyring.gpg',
                                 '/etc/dpkg/origins/default': '/etc/dpkg/origins/ubuntu'}
                if fixture_root != Path("/") or allowed_links.get(logical) != target or not stat.S_ISREG(os.lstat(target).st_mode):
                    raise OSError('unresolved linked input')
                h.update(os.fsencode(link))
                counts['reviewed_link_target'] += 1
                visit(target)
            else:
                raise OSError('unexpected file type')
            if metadata(os.lstat(p)) != m:
                raise OSError('changed after read')
        except OSError as e:
            counts['unknown'] += 1
            # Never publish file names or exception text that may contain credentials.
            unknown.append({'reason': type(e).__name__ + ':' + str(e.errno)})
    visit(root)
    return {'sha256': h.hexdigest(), 'counts': dict(counts), 'unknown': unknown}


def sensitive_config(data, logical):
    # Unsupported includes and external/inline Signed-By forms are not part of
    # the approved default layout. Reject rather than follow or hash them.
    if logical.endswith(('.gpg', '.asc')):
        return False  # reviewed trust files are public key material
    return bool(re.search(rb'(?i)(://[^\s/"\x27]+@|\b(?:password|passwd|token|secret|credentials?|authorization|api[-_]?key)\b|BEGIN [A-Z ]*PRIVATE KEY|#\s*include|\bsigned-by\b|[a-z]+://[^\s"\x27]*[?%])', data))


REQUIRED = ('var/lib/dpkg/status', 'var/lib/dpkg/updates', 'var/lib/apt/lists',
            'var/cache/apt/archives', 'etc/apt', 'etc/apt/sources.list',
            'etc/apt/sources.list.d', 'etc/apt/apt.conf.d', 'etc/apt/preferences.d', 'etc/dpkg')


def capture_state(root):
    root = Path(root)
    missing = 0
    for name in REQUIRED:
        p = root / name
        try:
            mode = p.lstat().st_mode
            valid = stat.S_ISREG(mode) if name in ('var/lib/dpkg/status','etc/apt/sources.list') else stat.S_ISDIR(mode)
            if not valid or not os.access(p, os.R_OK): missing += 1
        except OSError:
            missing += 1
    groups = {key: summarize(str(root / path.lstrip('/')), root) for key, path in GROUPS.items()}
    return {'sha256': hashlib.sha256(json.dumps(groups, sort_keys=True).encode()).hexdigest(),
            'required_unreadable': missing + sum(len(group['unknown']) for group in groups.values()),
            'missing_required': missing, 'groups': groups}


def package_state(desktop_required=False):
    audit_rc, audit, stderr = run(['/usr/bin/dpkg', '--audit'], 30)
    need(audit_rc == 0 and not audit and not stderr, 'dpkg audit nonclean or failed')
    rows = output(['/usr/bin/dpkg-query', '-W', '-f=${binary:Package}\t${Status}\t${Version}\n'], 30)
    states = collections.Counter()
    for line in rows.splitlines():
        fields = line.split('\t')
        if len(fields) != 3:
            raise RuntimeError('malformed dpkg status query')
        states[fields[1]] += 1
        need(fields[1].split()[1:] in (['ok', 'installed'], ['ok', 'config-files'], ['ok', 'not-installed']),
             'nonclean dpkg package state')
    packages = {}
    for pkg in PACKAGES:
        rc, text, err = run(['/usr/bin/dpkg-query', '-W', '-f=${Status}\t${Version}', pkg])
        if rc == 0 and not err and text.startswith('install ok installed\t'):
            packages[pkg] = text.split('\t')[1]
        else:
            packages[pkg] = 'unknown/not-installed'
            need(pkg in OPTIONAL_PACKAGES or (not desktop_required and pkg in DESKTOP_PACKAGES), 'missing required package ' + pkg)
    return {'audit_rc': audit_rc,
            'audit_empty': not audit and not stderr, 'status_counts': dict(states),
            'query_sha256': hashlib.sha256(rows.encode()).hexdigest(), 'packages': packages}


def activation_path():
    filename = Path(globals().get('__file__', '<stdin>'))
    if filename.name == 'phase02-baseline.py':
        return filename.with_name('activate-qt-sdk.sh')
    # stdin invocation has no script directory; prefer the staged or checkout copy.
    for candidate in ('source/tools/activate-qt-sdk.sh', 'tools/activate-qt-sdk.sh'):
        path = Path(candidate)
        if path.exists():
            return path
    return Path(SDK_ROOT).parent.parent / 'activate-qt-sdk.sh'


def sdk():
    activation = activation_path()
    data = activation.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if not need(digest == 'd1d9eff5f2ea94ff171e25d635c241339c3cbdb93dc0fbe3ffbca59701205b81',
                'existing SDK activation script differs from locally reviewed source'):
        return {'activation_sha256': digest}
    # Exact reviewed activation only; no original release script. Read-only version queries.
    command = 'set -eo pipefail\n' + data.decode('utf-8') + '''
qmake -v
qmake -query QT_VERSION
pkg-config --modversion Qt5Widgets Qt5Test
moc -v
rcc -v
uic -v
gcc -dumpfullversion
g++ -dumpfullversion
for tool in cmake ctest make; do version=$("$tool" --version); printf '%s\n' "${version%%$'\n'*}"; done
'''
    rc, text, err = run(['/bin/bash', '--noprofile', '--norc', '-c', command, 'sdk'], 20)
    need(rc == 0, 'SDK version command failed')
    # moc/rcc use stderr for version strings; suppress all unexpected data.
    stderr = err.decode('utf-8', 'replace').splitlines()
    need(all(re.fullmatch(r'(?:moc|rcc|uic) 5\.12\.12', x.strip()) for x in stderr), 'unexpected SDK diagnostics')
    lib = os.path.realpath(SDK_ROOT) + '/usr/lib/x86_64-linux-gnu'
    expected = ['QMake version 3.1', 'Using Qt version 5.12.12-kylin in ' + lib, '5.12.12','5.12.12','5.12.12','moc 5.12.12','rcc 5.12.12','uic 5.12.12','9.3.0','9.3.0','cmake version 3.16.3','ctest version 3.16.3','GNU Make 4.2.1']
    valid = need(text.splitlines() == expected and not stderr, 'unexpected SDK version output')
    return {'activation_sha256': digest, 'rc': rc, 'versions': expected if valid else []}



def tool_paths(desktop_required=False):
    names = 'xdotool import identify xdpyinfo xwininfo wmctrl gdbus timeout tar sha256sum scp dpkg-deb dpkg-query apt apt-get apt-cache apt-config unzip'.split()
    paths = {n: shutil.which(n, path=ENV['PATH']) for n in names}
    desk = set('xdotool import identify xdpyinfo xwininfo wmctrl gdbus'.split())
    need(all(v for k,v in paths.items() if desktop_required or k not in desk), 'required tool missing')
    return paths


def desktop_env():
    return {'DISPLAY': os.environ.get('GPU_TEST_DISPLAY') or ':0',
            'XAUTHORITY': os.environ.get('GPU_TEST_XAUTHORITY') or HOME + '/.Xauthority',
            'DBUS_SESSION_BUS_ADDRESS': os.environ.get('GPU_TEST_DBUS_ADDRESS') or
            'unix:path=/run/user/%d/bus' % os.getuid()}


def desktop_connection(env):
    display = env['DISPLAY']
    xauth = env['XAUTHORITY']
    address = env['DBUS_SESSION_BUS_ADDRESS']
    # Support a local X11 display and one filesystem Unix socket, never a remote or fallback bus.
    if not (re.fullmatch(r':[0-9]+(?:\.[0-9]+)?', display) and os.path.isabs(xauth)
            and os.access(xauth, os.R_OK)
            and re.fullmatch(r'unix:path=/[^,;%\x00-\x1f\x7f]+', address)):
        return False
    socket = os.stat(address[len('unix:path='):])
    return stat.S_ISSOCK(socket.st_mode) and socket.st_uid == os.getuid()


def desktop_session_matches(sessions, display):
    return (os.getuid() == os.geteuid() != 0 and len(sessions) == 1
            and sessions[0].get('User') == str(os.getuid())
            and sessions[0].get('LockedHint') == 'no' and sessions[0].get('Remote') == 'no'
            and sessions[0].get('Display', '').partition('.')[0] == display.partition('.')[0])


def desktop():
    import ctypes as C
    names = 'xdotool import identify xdpyinfo xwininfo wmctrl gdbus timeout tar sha256sum scp dpkg-deb dpkg-query apt apt-get apt-cache apt-config unzip'.split()
    paths = {n: shutil.which(n, path=ENV['PATH']) for n in names}
    need(all(paths.values()), 'desktop/transport command missing')
    if not need(desktop_connection(os.environ), 'local X11/D-Bus connection unavailable'):
        return {}
    # Query existing display only, no window creation, no selection conversion.
    x = C.CDLL('libX11.so.6')
    res = C.CDLL('libXRes.so.1')
    x.XOpenDisplay.argtypes = [C.c_char_p]
    x.XOpenDisplay.restype = C.c_void_p
    x.XCloseDisplay.argtypes = [C.c_void_p]
    x.XInternAtom.argtypes = [C.c_void_p, C.c_char_p, C.c_int]
    x.XInternAtom.restype = C.c_ulong
    x.XGetSelectionOwner.argtypes = [C.c_void_p, C.c_ulong]
    x.XGetSelectionOwner.restype = C.c_ulong
    res.XResQueryVersion.argtypes = [C.c_void_p, C.POINTER(C.c_int), C.POINTER(C.c_int)]
    d = x.XOpenDisplay(os.fsencode(os.environ['DISPLAY']))
    if not d:
        raise RuntimeError('XOpenDisplay failed')
    try:
        major, minor = C.c_int(), C.c_int()
        need(res.XResQueryVersion(d, C.byref(major), C.byref(minor)) and (major.value, minor.value) >= (1, 2), 'XRes PID query unavailable')
        owners = {}
        for name in ('CLIPBOARD', 'PRIMARY'):
            atom = x.XInternAtom(d, name.encode(), 1)
            owners[name] = int(x.XGetSelectionOwner(d, atom)) if atom else 0
        # 仅记录占用；独立复制用例在执行前检查并保护 selection。
    finally:
        x.XCloseDisplay(d)
    info = output(['/usr/bin/xdpyinfo'], env=os.environ.copy())
    geometry = [line.strip() for line in info.splitlines() if 'dimensions:' in line or 'resolution:' in line]
    workarea = output(['/usr/bin/wmctrl', '-d'], env=os.environ.copy())
    active = [line for line in workarea.splitlines() if line.split()[1] == '*']
    match = re.search(r'WA:\s+(-?\d+),(-?\d+)\s+(\d+)x(\d+)', active[0]) if len(active) == 1 else None
    # Existing test_atspi.py demands requested size plus 40px in each dimension.
    need(match and int(match[3]) >= 1240 and int(match[4]) >= 800, 'workarea too small for unchanged Full 1200x760 + 40px guard')
    # No window titles or clipboard values are retrieved or logged.
    sessions = output(['/usr/bin/loginctl', 'list-sessions', '--no-legend'])
    x11_sessions = []
    for line in sessions.splitlines():
        session = line.split()[0]
        details = output(['/usr/bin/loginctl', 'show-session', session, '-p', 'User', '-p', 'Type', '-p', 'Active', '-p', 'State', '-p', 'Display', '-p', 'LockedHint', '-p', 'Remote'])
        fields = dict(row.split('=', 1) for row in details.splitlines())
        if fields.get('Type') == 'x11' and fields.get('Active') == 'yes':
            x11_sessions.append(fields)
    if not need(desktop_session_matches(x11_sessions, os.environ['DISPLAY']), 'active unlocked same-UID X11 session not established'):
        return {}
    os.environ['NO_AT_BRIDGE'] = '1'
    import gi
    import pyatspi
    gi.require_version('Gtk', '3.0')
    gi.require_version('Gdk', '3.0')
    from gi.repository import Gtk, Gdk, GLib
    need(Gdk.Display.get_default() is not None, 'Gdk display unavailable')
    bus = output(['/usr/bin/gdbus', 'call', '--session', '--dest', 'org.freedesktop.DBus', '--object-path', '/org/freedesktop/DBus', '--method', 'org.freedesktop.DBus.NameHasOwner', 'org.a11y.Bus'], env=os.environ.copy())
    need(bus == '(true,)', 'existing a11y bus unavailable (not auto-started)')
    if bus == '(true,)':
        address = output(['/usr/bin/gdbus', 'call', '--session', '--dest', 'org.a11y.Bus', '--object-path', '/org/a11y/bus', '--method', 'org.a11y.Bus.GetAddress'], env=os.environ.copy())
        need(address.startswith("('unix:"), 'invalid a11y bus address')
    from gi.repository import Gtk
    return {'paths': paths, 'screen': geometry, 'workarea': workarea, 'sessions': x11_sessions,
            'selection_xids': owners, 'xres_protocol': [major.value, minor.value], 'a11y_bus_present': bus == '(true,)',
            'gtk_version': [Gtk.get_major_version(), Gtk.get_minor_version(), Gtk.get_micro_version()],
            'pyatspi_import': bool(pyatspi.__file__), 'gi_import': bool(gi.__file__)}


APT_PATHS = [('STATUS', 'Dir::State::status/f', '/var/lib/dpkg/status'),
                      ('LISTS', 'Dir::State::lists/d', '/var/lib/apt/lists/'),
                      ('ARCHIVES', 'Dir::Cache::archives/d', '/var/cache/apt/archives/'),
                      ('MAIN', 'Dir::Etc::main/f', '/etc/apt/apt.conf'),
                      ('PARTS', 'Dir::Etc::parts/d', '/etc/apt/apt.conf.d/'),
                      ('SOURCES', 'Dir::Etc::sourcelist/f', '/etc/apt/sources.list'),
                      ('SOURCEPARTS', 'Dir::Etc::sourceparts/d', '/etc/apt/sources.list.d/'),
                      ('PREFS', 'Dir::Etc::preferences/f', '/etc/apt/preferences'),
                      ('PREFPARTS', 'Dir::Etc::preferencesparts/d', '/etc/apt/preferences.d/'),
                      ('STATE', 'Dir::State/d', '/var/lib/apt/'),
                      ('CACHE', 'Dir::Cache/d', '/var/cache/apt/'),
                      ('ETC', 'Dir::Etc/d', '/etc/apt/')]
APT_PATHS += [('ROOT','Dir/d','/'), ('EXT','Dir::State::extended_states/f','/var/lib/apt/extended_states'),
              ('CD','Dir::State::cdroms/f','/var/lib/apt/cdroms.list'), ('PC','Dir::Cache::pkgcache/f','/var/cache/apt/pkgcache.bin'),
              ('SC','Dir::Cache::srcpkgcache/f','/var/cache/apt/srcpkgcache.bin'), ('AUTH','Dir::Etc::netrc/f','/etc/apt/auth.conf'),
              ('AUTHP','Dir::Etc::netrcparts/d','/etc/apt/auth.conf.d/'), ('TRUST','Dir::Etc::trusted/f','/etc/apt/trusted.gpg'),
              ('TRUSTP','Dir::Etc::trustedparts/d','/etc/apt/trusted.gpg.d/'), ('AF','Dir::Etc::apt-file-main/f','/etc/apt/apt-file.conf')]


def validate_apt_paths(text):
    expected = {k+"='"+p+"'" for k,q,p in APT_PATHS}
    return len(text.splitlines()) == len(expected) and set(text.splitlines()) == expected


def supported_os(text):
    rows = re.findall(r'^((?:ID|VERSION_ID))=(.*)$',text,re.M)
    return len(rows)==2 and dict((k,v.strip('"\'')) for k,v in rows)=={'ID':'kylin','VERSION_ID':'v10'}


def main():
    import resource
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    desktop_settings = desktop_env() if sys.argv[1:] == ['--desktop'] else None
    os.environ.clear()
    os.environ.update(ENV)
    STABLE['host'] = {'uid': os.getuid(), 'euid': os.geteuid(), 'os_release': Path('/etc/os-release').read_text(),
                      'kernel': os.uname().release, 'cpu': os.uname().machine,
                      'deb': output(['/usr/bin/dpkg', '--print-architecture']),
                      'foreign_arches': output(['/usr/bin/dpkg', '--print-foreign-architectures'])}
    need(os.getuid() == os.geteuid() != 0, 'not ordinary same-UID user')
    need(STABLE['host']['cpu'] == 'x86_64' and STABLE['host']['deb'] == 'amd64' and supported_os(STABLE['host']['os_release']), 'unexpected system')
    STABLE['lock_process'] = lock_process_state()
    if not BLOCK:
        STABLE['state'] = capture_state(Path('/'))
        need(STABLE['state']['required_unreadable'] == 0, 'required state unreadable or changed')
    if not BLOCK:
        STABLE['dpkg'] = package_state('--desktop' in sys.argv[1:])
        import apt_pkg
        apt_pkg.init_config()  # configuration only, never apt_pkg.init_system()/Cache()/solver
        # apt_pkg.init_config alone does not populate status default. apt-config shell
        # resolves native effective paths without loading a cache/solver. No raw values logged.
        actual = output(['/usr/bin/apt-config', 'shell'] + [v for k, q, p in APT_PATHS for v in (k, q)])
        default_paths = validate_apt_paths(actual)
        dump = output(['/usr/bin/apt-config', 'dump'])
        expected_dir_keys = {q.rsplit('/',1)[0] for k,q,p in APT_PATHS}
        actual_dir_keys = {line.split()[0] for line in dump.splitlines() if re.match(r'^Dir(?:::State|:::Cache|:::Etc|::State|::Cache|::Etc)(?:::|\s)',line)}
        default_paths = default_paths and actual_dir_keys == expected_dir_keys - {'Dir'}
        need(default_paths, 'effective APT path differs from covered default (values not logged)')
        STABLE['apt'] = {'apt_pkg_version': apt_pkg.VERSION, 'python_version': sys.version.split()[0],
                         'effective_default_paths': default_paths,
                         'apt_version': output(['/usr/bin/apt-get', '--version']).splitlines()[0],
                         'dpkg_version': output(['/usr/bin/dpkg', '--version']).splitlines()[0],
                         'source_status_presence': {p: os.path.exists(p) for k, q, p in APT_PATHS if k not in ('AUTH','AUTHP')}}
        STABLE['sdk'] = sdk()
        STABLE['tool_paths'] = tool_paths('--desktop' in sys.argv[1:])
        STABLE['desktop'] = 'NOT SAMPLED (system baseline)'
        if sys.argv[1:] == ['--desktop']:
            os.environ.update(desktop_settings)
            STABLE['desktop'] = desktop()
        elif sys.argv[1:]:
            raise RuntimeError('unknown arguments')
    end = lock_process_state()
    need(end == STABLE['lock_process'], 'lock/process state changed inside sample')
    print(json.dumps({'state': STABLE, 'blockers': sorted(set(BLOCK))}, sort_keys=True, ensure_ascii=True), flush=True)
    return 1 if BLOCK else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as e:
        # No exception text or traceback: unknown configuration could include sensitive values.
        print(json.dumps({'state': STABLE, 'blockers': sorted(set(BLOCK + ['probe failed: ' + type(e).__name__]))}, sort_keys=True), flush=True)
        sys.exit(1)
