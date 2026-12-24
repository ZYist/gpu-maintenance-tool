#!/usr/bin/python3
# 独立真实产品进程的 AT-SPI 回归；X11 仅用于自产窗口的管理与取证。
import argparse
import ctypes as C
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time
import traceback

# 仅真实桌面路径加载 AT-SPI，本机安全回归无需 Linux 库或显示服务。
a = None

TITLE = '显卡维护工具 v0.1.0'
EXPORT_TITLE = '导出检测日志'


# X11 selection 窗口常是 Qt 的内部隐藏窗口，使用 X-Resource 获取实际客户端 PID，
# 不依赖可选的 _NET_WM_PID 属性，不读取其他客户端的选择内容。
class SelectionOwner:
    class Spec(C.Structure):
        _fields_ = [('client', C.c_ulong), ('mask', C.c_uint)]

    def __init__(self):
        class Value(C.Structure):
            _fields_ = [('spec', self.Spec), ('length', C.c_long), ('value', C.c_void_p)]
        self.Value = Value
        self.x = C.CDLL('libX11.so.6')
        self.res = C.CDLL('libXRes.so.1')
        self.x.XOpenDisplay.argtypes = [C.c_char_p]
        self.x.XOpenDisplay.restype = C.c_void_p
        self.x.XCloseDisplay.argtypes = [C.c_void_p]
        self.x.XInternAtom.argtypes = [C.c_void_p, C.c_char_p, C.c_int]
        self.x.XInternAtom.restype = C.c_ulong
        self.x.XGetSelectionOwner.argtypes = [C.c_void_p, C.c_ulong]
        self.x.XGetSelectionOwner.restype = C.c_ulong
        self.res.XResQueryClientIds.argtypes = [C.c_void_p, C.c_long, C.POINTER(self.Spec), C.POINTER(C.c_long), C.POINTER(C.POINTER(Value))]
        self.res.XResGetClientPid.argtypes = [C.POINTER(Value)]
        self.res.XResClientIdsDestroy.argtypes = [C.c_long, C.POINTER(Value)]
        self.display = self.x.XOpenDisplay(None)
        assert self.display, '无法查询 X11 selection owner'

    def xid(self, name):
        atom = self.x.XInternAtom(self.display, name.encode('ascii'), 0)
        return self.x.XGetSelectionOwner(self.display, atom)

    def pid(self, name):
        owner = self.xid(name)
        return self.window_pid(owner) if owner else 0

    def window_pid(self, window):
        spec = self.Spec(window, 2)  # XRES_CLIENT_ID_PID_MASK
        count, values = C.c_long(), C.POINTER(self.Value)()
        assert self.res.XResQueryClientIds(self.display, 1, C.byref(spec), C.byref(count), C.byref(values)) == 0
        try:
            assert count.value == 1
            pid = self.res.XResGetClientPid(C.byref(values[0]))
            assert pid > 0, '无法证明 selection owner 的 PID'
            return pid
        finally:
            self.res.XResClientIdsDestroy(count, values)

    def close(self):
        self.x.XCloseDisplay(self.display)


# xdotool --window 的部分版本在指定窗恰好有焦点时仍会走 XTEST。
# Qt 5.12.12 qxcbkeyboard.cpp 明确处理 fromSendEvent；实际效果由各端到端断言验证。
class KeyEvent(C.Structure):
    _fields_ = [('type', C.c_int), ('serial', C.c_ulong), ('send_event', C.c_int),
                ('display', C.c_void_p), ('window', C.c_ulong), ('root', C.c_ulong),
                ('subwindow', C.c_ulong), ('time', C.c_ulong), ('x', C.c_int), ('y', C.c_int),
                ('x_root', C.c_int), ('y_root', C.c_int), ('state', C.c_uint),
                ('keycode', C.c_uint), ('same_screen', C.c_int)]


class PropertyEvent(C.Structure):
    _fields_ = [('type', C.c_int), ('serial', C.c_ulong), ('send_event', C.c_int),
                ('display', C.c_void_p), ('window', C.c_ulong), ('atom', C.c_ulong),
                ('time', C.c_ulong), ('state', C.c_int)]


class XEvent(C.Union):
    _fields_ = [('key', KeyEvent), ('property', PropertyEvent), ('padding', C.c_long * 24)]


# 仅限原测试所需的 Qt 控件键；不发送全局修饰键，也不模拟 WM 快捷键。
WINDOW_KEYS = {'space': ('space', 0), 'Escape': ('Escape', 0), 'Tab': ('Tab', 0),
               'Shift+Tab': ('Tab', 1), 'End': ('End', 0), 'ctrl+a': ('a', 4),
               'ctrl+c': ('c', 4), 'Menu': ('Menu', 0)}


class WindowInput(SelectionOwner):
    def __init__(self):
        super().__init__()
        prototypes = {
            'XDefaultRootWindow': ([C.c_void_p], C.c_ulong),
            'XGetInputFocus': ([C.c_void_p, C.POINTER(C.c_ulong), C.POINTER(C.c_int)], C.c_int),
            'XGetWindowProperty': ([C.c_void_p, C.c_ulong, C.c_ulong, C.c_long, C.c_long, C.c_int,
                                    C.c_ulong, C.POINTER(C.c_ulong), C.POINTER(C.c_int),
                                    C.POINTER(C.c_ulong), C.POINTER(C.c_ulong), C.POINTER(C.c_void_p)], C.c_int),
            'XFree': ([C.c_void_p], C.c_int),
            'XGrabServer': ([C.c_void_p], C.c_int),
            'XUngrabServer': ([C.c_void_p], C.c_int),
            'XSync': ([C.c_void_p, C.c_int], C.c_int),
            'XCreateSimpleWindow': ([C.c_void_p, C.c_ulong, C.c_int, C.c_int, C.c_uint, C.c_uint, C.c_uint,
                                     C.c_ulong, C.c_ulong], C.c_ulong),
            'XDestroyWindow': ([C.c_void_p, C.c_ulong], C.c_int),
            'XSelectInput': ([C.c_void_p, C.c_ulong, C.c_long], C.c_int),
            'XChangeProperty': ([C.c_void_p, C.c_ulong, C.c_ulong, C.c_ulong, C.c_int, C.c_int,
                                 C.c_void_p, C.c_int], C.c_int),
            'XWindowEvent': ([C.c_void_p, C.c_ulong, C.c_long, C.POINTER(XEvent)], C.c_int),
            'XStringToKeysym': ([C.c_char_p], C.c_ulong),
            'XKeysymToKeycode': ([C.c_void_p, C.c_ulong], C.c_uint8),
            'XSendEvent': ([C.c_void_p, C.c_ulong, C.c_int, C.c_long, C.POINTER(XEvent)], C.c_int),
        }
        for name, (args, result) in prototypes.items():
            function = getattr(self.x, name)
            function.argtypes, function.restype = args, result
        self.root = self.x.XDefaultRootWindow(self.display)

    def active_window(self):
        atom = self.x.XInternAtom(self.display, b'_NET_ACTIVE_WINDOW', 1)
        assert atom, '无活动窗口属性'
        actual, fmt, count, remaining, data = C.c_ulong(), C.c_int(), C.c_ulong(), C.c_ulong(), C.c_void_p()
        try:
            # XA_WINDOW=33；Xlib 将 32 位属性返回为 unsigned long 数组。
            rc = self.x.XGetWindowProperty(self.display, self.root, atom, 0, 1, 0, 33,
                                           C.byref(actual), C.byref(fmt), C.byref(count),
                                           C.byref(remaining), C.byref(data))
            assert rc == 0 and actual.value == 33 and fmt.value == 32 and count.value == 1 and not remaining.value and data.value
            return C.cast(data, C.POINTER(C.c_ulong))[0]
        finally:
            if data.value:
                self.x.XFree(data)

    def focused_window(self):
        focus, revert = C.c_ulong(), C.c_int()
        self.x.XGetInputFocus(self.display, C.byref(focus), C.byref(revert))
        return focus.value

    def timestamp(self):
        # Qt clipboard/WM 激活依赖真实服务器时间；只在自产不可见窗口产生 PropertyNotify。
        stamp = self.x.XCreateSimpleWindow(self.display, self.root, 0, 0, 1, 1, 0, 0, 0)
        assert stamp
        try:
            atom = self.x.XInternAtom(self.display, b'WM_NAME', 0)
            mask = 1 << 22  # PropertyChangeMask
            self.x.XSelectInput(self.display, stamp, mask)
            data = C.c_char(b'x')
            self.x.XChangeProperty(self.display, stamp, atom, 31, 8, 0, C.byref(data), 1)
            event = XEvent()
            self.x.XWindowEvent(self.display, stamp, mask, C.byref(event))
            assert event.property.type == 28 and event.property.window == stamp and event.property.atom == atom
            return event.property.time
        finally:
            self.x.XDestroyWindow(self.display, stamp)

    def send_key(self, window, key, stamp):
        sym, modifiers = WINDOW_KEYS[key]
        code = self.x.XKeysymToKeycode(self.display, self.x.XStringToKeysym(sym.encode('ascii')))
        assert code, f'无对应键码：{key}'
        for kind, mask in ((2, 1), (3, 2)):  # KeyPress/Release、对应事件掩码
            event = XEvent()
            event.key = KeyEvent(type=kind, display=self.display, window=window, root=self.root,
                                 time=stamp, state=modifiers, keycode=code, same_screen=1)
            assert self.x.XSendEvent(self.display, window, 0, mask, C.byref(event)), '定向键盘事件发送失败'
        self.x.XSync(self.display, 0)

    def guarded_key(self, pid, window, key, owners=None):
        assert window > 1 and window != self.root and key in WINDOW_KEYS
        # 同一短时 server grab 内验证真实 XRes owner、焦点及 selection 并定向发送；
        # 不调用其他进程或 AT-SPI，不等待目标应用响应。外部 helper 超时会断开连接并释放 grab。
        # 获取时间可能等待 PropertyNotify，必须在 grab 之前完成。
        stamp = self.timestamp()
        self.x.XGrabServer(self.display)
        try:
            assert self.window_pid(window) == pid, '拒绝非自产窗口'
            if owners is not None:
                assert self.pid('CLIPBOARD') in owners[0] and self.pid('PRIMARY') in owners[1], '拒绝覆盖非自产 X11 selection'
            assert self.active_window() == self.focused_window() == window, '拒绝非自产实际焦点'
            self.send_key(window, key, stamp)
        finally:
            self.x.XUngrabServer(self.display)
            self.x.XSync(self.display, 0)


def window_key(pid, window, key, owners=None):
    assert os.getuid() != 0 and Path(f'/proc/{pid}').stat().st_uid == os.getuid()
    connection = WindowInput()
    try:
        connection.guarded_key(pid, window, key, owners)
    finally:
        connection.close()
    print(json.dumps(dict(key=key, pid=pid, window=window, method='XSendEvent, propagate=false'), ensure_ascii=False), flush=True)


def wait(predicate, seconds=8):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(.08)
    raise TimeoutError(predicate.__name__)


def app_for(pid):
    apps = [app for app in a.Registry.getDesktop(0) if app and app.get_process_id() == pid]
    assert len(apps) <= 1, '同 PID 应用不唯一'
    return apps[0] if apps else None


def walk(node, path='0'):
    node.clearCache()
    yield path, node
    for i in range(node.childCount):
        child = node.getChildAtIndex(i)
        assert child is not None, f'空节点 {path}/{i}'
        yield from walk(child, f'{path}/{i}')


def nodes(parent, role, *, name=None, description=None):
    return [node for path, node in walk(parent) if path != '0' and node.getRoleName() == role
            and (name is None or node.name == name)
            and (description is None or node.description == description)]


def unique(parent, role, *, name=None, description=None):
    matches = nodes(parent, role, name=name, description=description)
    assert len(matches) == 1, f'{role}/{name}/{description}: {len(matches)} matches'
    return matches[0]


def state(node, flag):
    node.clearCache()
    return node.getState().contains(flag)


def enabled(node):
    return state(node, a.STATE_ENABLED) and state(node, a.STATE_SENSITIVE)


def actions(node):
    query = node.queryAction()
    return [query.getName(i) for i in range(query.nActions)]


def disabled(node):
    return not state(node, a.STATE_ENABLED) and not state(node, a.STATE_SENSITIVE) and not actions(node)


def read_text(node):
    query = node.queryText()
    return query.getText(0, query.characterCount)


def field(parent, description):
    # QLabel 值在 Name，字段身份只按独立稳定 Description 读取。
    return unique(parent, 'label', description=description).name


def snapshot(app, dest):
    rows = []
    for path, node in walk(app):
        row = {'path': path, 'role': node.getRoleName(), 'name': node.name, 'description': node.description,
               'states': [a.stateToString(s) for s in node.getState().getStates()],
               'attributes': node.getAttributes(), 'accessibleId': node.accessibleId, 'id': node.id,
               'interfaces': node.get_interfaces(), 'children': node.childCount}
        if 'Action' in row['interfaces']:
            row['actions'] = actions(node)
        if 'Text' in row['interfaces']:
            row['text'] = read_text(node)
            row['characterCount'] = node.queryText().characterCount
        if 'Value' in row['interfaces']:
            query = node.queryValue()
            row['value'] = {'current': query.currentValue, 'min': query.minimumValue, 'max': query.maximumValue}
        if 'Component' in row['interfaces']:
            row['extents'] = list(node.queryComponent().getExtents(a.DESKTOP_COORDS))
        rows.append(row)
    dest.write_text(json.dumps(rows, ensure_ascii=False, indent=2), encoding='utf-8')
    assert len({row['path'] for row in rows}) == len(rows) == 1 + sum(row['children'] for row in rows)
    return rows


def owned_windows(pid):
    # 窗口销毁与 wmctrl 枚举存在竞争；仅重试已实测的窗口/几何查询错误。
    for _ in range(10):
        result = subprocess.run(['wmctrl', '-lpG'], text=True, capture_output=True, timeout=5)
        if result.returncode == 0:
            rows = [line.split(None, 8) for line in result.stdout.splitlines()]
            return [row for row in rows if len(row) >= 9 and row[2] == str(pid)]
        print('wmctrl error:', result.stderr, flush=True)
        if 'BadWindow' not in result.stderr and not (
                'BadDrawable' in result.stderr and 'X_GetGeometry' in result.stderr):
            break
        time.sleep(.08)
    result.check_returncode()


def xwindow(pid, title):
    rows = [row for row in owned_windows(pid) if row[8] == title]
    assert len(rows) <= 1, '同 PID/标题窗口不唯一'
    return rows[0] if rows else None


def work_area():
    listing = subprocess.check_output(['wmctrl', '-d'], text=True, timeout=5)
    active = [row for row in listing.splitlines() if row.split()[1] == '*']
    assert len(active) == 1, listing
    match = re.search(r'WA:\s+(-?\d+),(-?\d+)\s+(\d+)x(\d+)', active[0])
    assert match, listing
    return active[0].split()[0], tuple(map(int, match.groups()))


def within(rect, area):
    x, y, w, h = rect
    ax, ay, aw, ah = area
    return w > 0 and h > 0 and ax <= x and ay <= y and x + w <= ax + aw and y + h <= ay + ah


def place_window(pid, title, node, size=None):
    desktop, area = work_area()
    window = wait(lambda: xwindow(pid, title))
    width, height = size or tuple(map(int, window[5:7]))
    ax, ay, aw, ah = area
    assert width + 40 <= aw and height + 40 <= ah, f'工作区不足：{area}, requested={width}x{height}'
    assert window[1] == desktop, f'自产窗口不在当前工作区：{window}'
    x, y = ax + (aw - width) // 2, ay + (ah - height) // 2
    # 窗口位置带足够余量，不依赖装饰边框、初始位置或截图裁剪。
    subprocess.run(['wmctrl', '-ir', window[0], '-e', f'0,{x},{y},{width},{height}'], check=True, timeout=5)

    def placed():
        current = xwindow(pid, title)
        node.clearCache()
        extents = tuple(node.queryComponent().getExtents(a.DESKTOP_COORDS))
        if current and current[0] == window[0] and current[1] == desktop:
            rect = tuple(map(int, current[3:7]))
            if rect[2:] == extents[2:] == (width, height) and within(rect, area) and within(extents, area):
                return current, extents, area
        return None

    return wait(placed)


def shot(pid, title, node, window, output):
    current = xwindow(pid, title)
    desktop, area = work_area()
    assert current and current[0] == window[0] and current[1] == desktop
    rect = tuple(map(int, current[3:7]))
    node.clearCache()
    extents = tuple(node.queryComponent().getExtents(a.DESKTOP_COORDS))
    assert within(rect, area) and within(extents, area) and rect[2:] == extents[2:]
    # 确认真实桌面可聚焦，屏保或焦点被其他进程占用时拒绝截图验收。
    subprocess.run(['xdotool', 'windowactivate', '--sync', window[0]], check=True, timeout=5)
    active = subprocess.check_output(['xdotool', 'getactivewindow'], text=True, timeout=5).strip()
    assert int(active) == int(window[0], 16), f'截图焦点不属于自产窗口：{active}'
    assert subprocess.check_output(['xdotool', 'getwindowpid', active], text=True, timeout=5).strip() == str(pid)
    subprocess.run(['import', '-window', window[0], str(output)], check=True, timeout=8)
    image_size = subprocess.check_output(['identify', '-format', '%wx%h', str(output)], text=True, timeout=5)
    assert image_size == f'{rect[2]}x{rect[3]}', f'截图裁剪：{image_size} != {rect[2:]}'
    return image_size


def actual_system():
    kv = {}
    for line in Path('/etc/os-release').read_text(encoding='utf-8').splitlines():
        if '=' in line:
            key, value = line.split('=', 1)
            kv[key] = value.strip('\"\'')
    values = {'操作系统': kv['PRETTY_NAME'], '系统版本': kv['VERSION_ID'],
              'CPU 架构': subprocess.check_output(['/usr/bin/uname', '-m'], text=True, timeout=5).strip(),
              'DEB 架构': subprocess.check_output(['/usr/bin/dpkg', '--print-architecture'], text=True, timeout=5).strip()}
    assert all(values.values()), values
    return values


def log_round(text, task_id):
    lines = text.splitlines()
    return len(lines) == 5 and all(f'[真实] [task_id={task_id}] ' in line for line in lines)


class Regression:
    def __init__(self, binary, output, size):
        self.binary = binary.resolve()
        self.output = output.resolve()
        self.size = size
        self.checks = []
        self.process = None
        self.phase = 'startup'
        self.binary_hash = None

    def record(self, test, ok, **evidence):
        item = dict(test=test, result='PASS' if ok else 'FAIL', **evidence)
        self.checks.append(item)
        print(json.dumps(item, ensure_ascii=False), flush=True)
        assert ok, test

    def press(self, node, precondition=None):
        assert node.get_process_id() == self.process.pid and enabled(node) and state(node, a.STATE_SHOWING), '非自产或非可用控件'
        offered = actions(node)
        assert offered.count('Press') == 1, offered
        # Cancel 等动作可能立即销毁节点，先取身份再执行。
        name, role = node.name, node.getRoleName()
        query = node.queryAction()
        if precondition is not None:
            precondition()
        result = query.doAction(offered.index('Press'))
        self.record('semantic_action', bool(result), node=name, role=role, action='Press', offered=offered)

    def key(self, window, target, key, owners=None):
        # 必须验证实际语义焦点，但发送目标始终为指定 XID，不由全局焦点决定。
        pid = self.process.pid
        title, role, name = window.name, target.getRoleName(), target.name
        assert self.process.poll() is None and window.get_process_id() == target.get_process_id() == pid
        assert state(target, a.STATE_FOCUSED) and state(target, a.STATE_SHOWING) and enabled(target), '语义焦点不在目标控件'
        row = xwindow(pid, title)
        assert row is not None, '目标 X11 窗口不存在'
        wid = int(row[0], 16)

        def xdo(*args):
            return subprocess.check_output(['xdotool', *args], text=True, timeout=5).strip()

        found = xdo('search', '--onlyvisible', '--all', '--pid', str(pid), '--name', '^' + re.escape(title) + '$')
        assert found.splitlines() == [str(wid)], '可见自产窗口不唯一'
        assert xdo('getwindowpid', str(wid)) == str(pid), '窗口 PID 不一致'
        assert state(window, a.STATE_ACTIVE) and state(target, a.STATE_FOCUSED), '语义活动窗口或焦点已改变'
        assert self.process.poll() is None
        # helper 独立期限；最终 XRes/active/raw-focus/selection 同一连接内检查，失败无发键。
        arguments = [sys.executable, '-E', str(Path(__file__).resolve()), '--window-key', str(pid), str(wid), key]
        if owners is not None:
            arguments += [json.dumps(owners)]
        subprocess.run(arguments, check=True, timeout=5)
        print(json.dumps(dict(key=key, pid=pid, window=wid, role=role, name=name,
                              method='targeted X11 keyboard event'), ensure_ascii=False), flush=True)

    def focus(self, node):
        assert node.get_process_id() == self.process.pid and enabled(node) and state(node, a.STATE_SHOWING)
        offered = actions(node)
        assert offered.count('SetFocus') == 1, offered
        assert node.queryAction().doAction(offered.index('SetFocus'))
        wait(lambda: state(node, a.STATE_FOCUSED))

    def export_dialog(self):
        current = app_for(self.process.pid)
        matches = [node for node in current if node and node.getRoleName() == 'dialog' and node.name == EXPORT_TITLE
                   and node.description == '选择日志保存位置'] if current else []
        assert len(matches) <= 1, '导出弹窗不唯一'
        return matches[0] if matches else None

    def open_export(self):
        self.press(unique(self.main_frame(), 'push button', name='导出日志'))
        dialog = wait(self.export_dialog)
        assert dialog.get_process_id() == self.process.pid and dialog.description == '选择日志保存位置'
        assert dialog.parent == app_for(self.process.pid)
        return dialog

    def dialog_nodes(self, dialog):
        # 文件模型异步变化，不遍历列表数据项；以 Table 查询行数和单元格。
        for node in dialog:
            assert node is not None
            node.clearCache()
            yield node
            if 'Table' not in node.get_interfaces():
                yield from self.dialog_nodes(node)

    def dialog_button(self, dialog, *names):
        buttons = [node for node in self.dialog_nodes(dialog) if node.getRoleName() == 'push button']
        matches = [node for node in buttons if node.name in names]
        assert len(matches) == 1, f'原生对话框按钮不唯一：{names}，现有={[node.name for node in buttons]}'
        return matches[0]

    def filename(self, dialog):
        fields = [node for node in self.dialog_nodes(dialog) if node.getRoleName() == 'text'
                  and node.name in ('File name:', '文件名：', '文件名:')]
        assert len(fields) == 1 and fields[0].get_process_id() == self.process.pid
        return fields[0]

    def enter_filename(self, dialog, name):
        node = self.filename(dialog)
        assert enabled(node) and state(node, a.STATE_EDITABLE)
        self.focus(node)
        assert node.queryEditableText().setTextContents(str(name))
        wait(lambda: read_text(self.filename(dialog)) == str(name))

    def save(self, dialog):
        self.press(self.dialog_button(dialog, 'Save', '保存'))

    @contextmanager
    def pending_save(self, dialog, path):
        # 原生覆盖/错误提示可能在 Press 内部运行嵌套事件循环；独立客户端发定向动作，
        # 本客户端继续查找并处理自产提示。退出时必须收到动作的实际返回，不能吞超时。
        pid = self.process.pid
        assert self.process.poll() is None and dialog == self.export_dialog()
        wait(lambda: state(dialog, a.STATE_ACTIVE))
        row = xwindow(pid, EXPORT_TITLE)
        assert row and read_text(self.filename(dialog)) == str(path)
        worker = subprocess.Popen([sys.executable, '-E', str(Path(__file__).resolve()),
                                   '--save-action', str(pid), row[0], str(path)])
        try:
            yield
            assert worker.wait(timeout=8) == 0, '定向保存动作未成功返回'
        finally:
            if worker.poll() is None:
                worker.kill()
                worker.wait(timeout=3)

    def close_export(self, dialog):
        self.press(self.dialog_button(dialog, 'Cancel', '取消'))
        wait(lambda: not xwindow(self.process.pid, EXPORT_TITLE) and not self.export_dialog())

    def export_feedback(self):
        return unique(self.main_frame(), 'label', description='导出结果')

    def assert_exported(self, path, expected):
        wait(lambda: not any(row[8] == EXPORT_TITLE for row in owned_windows(self.process.pid)) and not self.export_dialog())
        feedback = self.export_feedback()
        wait(lambda: state(feedback, a.STATE_SHOWING))
        data = path.read_bytes()
        self.record('native_export_utf8', data.decode('utf-8') == expected and data == expected.encode('utf-8')
                    and feedback.name == '日志已导出：' + str(path), path=str(path), bytes=len(data),
                    sha256=hashlib.sha256(data).hexdigest(), feedback=feedback.name)

    def file_list(self, dialog):
        # 同名的列表视图与详细视图只有一个处于 SHOWING 状态。
        matches = [node for node in self.dialog_nodes(dialog) if node.getRoleName() in ('list', 'tree')
                   and node.name == 'Files' and state(node, a.STATE_SHOWING)
                   and state(node.parent, a.STATE_SHOWING)]
        assert len(matches) == 1, '可见文件列表不唯一'
        return matches[0]

    def browse(self, dialog, directory, names):
        self.enter_filename(dialog, directory)
        # QFileDialog 输入已存在目录时保存按钮会变为 Open。
        self.press(self.dialog_button(dialog, 'Open', '打开'))
        wait(lambda: any(node.getRoleName() == 'combo box' and node.name == str(directory)
                         for node in self.dialog_nodes(dialog)))
        view = self.file_list(dialog)
        table = view.queryTable()
        wait(lambda: table.nRows == len(names))
        self.record('native_directory_listing', sorted(table.getAccessibleAt(i, 0).name for i in range(table.nRows)) == sorted(names),
                    directory=str(directory), entries=len(names), role=view.getRoleName())
        return view

    def extra_exports(self, expected):
        root = self.output / 'native-export'
        root.mkdir()
        empty = root / ('中文 空格长目录' * 4)
        single, many = root / 'single', root / 'many'
        for directory in (empty, single, many):
            directory.mkdir()
        sentinel = b'original isolated fixture\n'
        (single / '唯一 文件.txt').write_bytes(sentinel)
        filenames = [f'{i:03d} 中文文件.txt' for i in range(32)]
        for name in filenames:
            (many / name).write_bytes(sentinel)
        path = empty / ('日志 中文 ' * 6 + '.txt')
        dialog = self.open_export()
        self.browse(dialog, empty, [])
        self.enter_filename(dialog, path)
        assert path.resolve() == path and root in path.parents and not path.exists()
        self.save(dialog)
        self.assert_exported(path, expected)
        self.feedback_geometry('success')
        dialog = self.open_export()
        self.browse(dialog, single, ['唯一 文件.txt'])
        self.enter_filename(dialog, single / '唯一 文件.txt')
        self.close_export(dialog)
        feedback = self.export_feedback()
        self.record('native_cancel_existing_directory', (single / '唯一 文件.txt').read_bytes() == sentinel
                    and list(single.iterdir()) == [single / '唯一 文件.txt'] and not state(feedback, a.STATE_VISIBLE))
        dialog = self.open_export()
        view = self.browse(dialog, many, filenames)
        last = view.queryTable().getAccessibleAt(len(filenames) - 1, 0)
        assert last.name == filenames[-1] and not state(last, a.STATE_SHOWING), '末尾样本应超出视口'
        # 先验证实际文件视图的滚动与末尾选择，再编辑保存名称。
        assert view.get_process_id() == self.process.pid
        self.focus(self.filename(dialog))
        # Qt 表格没有 SetFocus/有效 grabFocus；经受保护的键盘焦点遍历到文件视图。
        self.key(dialog, self.filename(dialog), 'Shift+Tab')
        # 隐藏的同名 List View 也可能报告 FOCUSED；仅接受真实可见 Detail View 的焦点单元格。
        def focused_cell():
            matches = [node for _, node in walk(view) if state(node, a.STATE_FOCUSED) and state(node, a.STATE_SHOWING)]
            assert len(matches) <= 1, '可见视图的焦点不唯一'
            return matches[0] if matches else None
        self.key(dialog, wait(focused_cell), 'End')
        wait(lambda: state(last, a.STATE_SHOWING) and state(last, a.STATE_SELECTED))
        wait(lambda: read_text(self.filename(dialog)) == filenames[-1])
        self.record('native_last_file_scroll_select', True, file=filenames[-1], showing=True, selected=True)
        target = many / filenames[-2]
        assert target.resolve() == target and root in target.parents and target.read_bytes() == sentinel
        cell = view.queryTable().getAccessibleAt(len(filenames) - 2, 0)
        assert cell.name == target.name and cell.get_process_id() == self.process.pid and enabled(cell)
        assert state(cell, a.STATE_SHOWING) and not state(cell, a.STATE_SELECTED)
        offered = actions(cell)
        assert offered.count('Toggle') == 1, offered
        assert cell.queryAction().doAction(offered.index('Toggle'))
        wait(lambda: state(cell, a.STATE_SELECTED) and read_text(self.filename(dialog)) == target.name)
        self.record('native_file_semantic_select', True, action='Toggle', file=target.name)

        def request_overwrite(dialog):
            self.enter_filename(dialog, target)
            assert read_text(self.filename(dialog)) == str(target) and target.read_bytes() == sentinel
            return self.pending_save(dialog, target)

        def prompt():
            matches = [node for node in self.dialog_nodes(app_for(self.process.pid))
                       if node.getRoleName() in ('alert', 'dialog') and node.description != '选择日志保存位置'
                       and state(node, a.STATE_SHOWING)]
            assert len(matches) <= 1, '确认弹窗不唯一'
            return matches[0] if matches else None

        def overwrite_prompt():
            confirm = wait(prompt)
            assert confirm.get_process_id() == self.process.pid
            labels = [node.name for node in nodes(confirm, 'label')]
            assert any(target.name in text and ('already exists' in text or '存在' in text) for text in labels), '覆盖目标不匹配'
            return confirm

        with request_overwrite(dialog):
            confirm = overwrite_prompt()
            snapshot(confirm, self.output / 'overwrite-tree.json')
            self.press(self.dialog_button(confirm, 'No', '否'))
            wait(lambda: not prompt() and self.export_dialog() is not None)
        self.record('native_overwrite_request', True, action='AT-SPI Press', choice='No')
        self.record('native_overwrite_refused', all((many / name).read_bytes() == sentinel for name in filenames)
                    and not state(self.export_feedback(), a.STATE_VISIBLE))
        # 拒绝后取消本次选择，独立打开下一次保存以验证确认覆盖。
        self.close_export(self.export_dialog())
        dialog = self.open_export()
        with request_overwrite(dialog):
            confirm = overwrite_prompt()
            assert target.resolve() == target and target.read_bytes() == sentinel
            self.press(self.dialog_button(confirm, 'Yes', '是'))
        self.record('native_overwrite_request', True, action='AT-SPI Press', choice='Yes')
        self.assert_exported(target, expected)
        self.record('native_overwrite_confirmed', sorted(p.name for p in many.iterdir()) == filenames
                    and all((many / name).read_bytes() == sentinel for name in filenames if name != target.name))
        dialog = self.open_export()
        invalid = root / '不存在的父目录' / '失败.txt'
        self.enter_filename(dialog, invalid)
        # 部分 Qt 平台由 QFileDialog 拒绝，部分将路径交给 QSaveFile。
        def rejected():
            if not any(row[8] == EXPORT_TITLE for row in owned_windows(self.process.pid)) and not self.export_dialog():
                feedback = self.export_feedback()
                return feedback.name if state(feedback, a.STATE_SHOWING) and '日志导出失败' in feedback.name else None
            return prompt()
        with self.pending_save(dialog, invalid):
            result = wait(rejected)
            assert not invalid.parent.exists()
            if not isinstance(result, str):
                assert not state(self.export_feedback(), a.STATE_VISIBLE)
                snapshot(result, self.output / 'invalid-path-tree.json')
                message = [node.name for node in nodes(result, 'label')]
                self.record('native_invalid_parent_rejected', any(str(invalid) in text or str(invalid.parent) in text for text in message),
                            path=str(invalid), messages=message, gate='QFileDialog')
                self.press(self.dialog_button(result, 'OK', '确定'))
            else:
                self.record('native_invalid_parent_rejected', result.startswith('日志导出失败：'), path=str(invalid), feedback=result, gate='QSaveFile')
        if not isinstance(result, str):
            self.close_export(self.export_dialog())
        # 合法绝对路径、存在父目录、未存在目标；仅本轮自产目录禁止写入。
        denied = root / ('中文 只读目录' * 4)
        denied.mkdir(mode=0o700)
        failure = denied / ('日志 中文 ' * 6 + '.txt')
        dialog = self.open_export()
        self.enter_filename(dialog, failure)
        assert failure.resolve() == failure and root in failure.parents and not failure.exists()
        try:
            denied.chmod(0o500)
            assert not os.access(denied, os.W_OK) and os.access(denied, os.X_OK)
            self.save(dialog)
            wait(lambda: not self.export_dialog() and not xwindow(self.process.pid, EXPORT_TITLE))
            feedback = self.export_feedback()
            wait(lambda: state(feedback, a.STATE_SHOWING))
            self.record('native_qsavefile_failure', feedback.name.startswith('日志导出失败：')
                        and '请选择可写入的位置后重试。' in feedback.name and not list(denied.iterdir()),
                        path=str(failure), feedback=feedback.name, fixture='non-root, mode 0500')
            self.feedback_geometry('failure')
        finally:
            denied.chmod(0o700)
        self.record('native_export_log_unchanged', self.log() == expected)

    def feedback_geometry(self, kind):
        frame = self.main_frame()
        feedback = self.export_feedback()
        area = unique(frame, 'filler', name='驱动安装内容')
        # 内容布局改变后可能无需滚动；验收完整反馈可见性，而不是固定滚动范围。
        def visible():
            feedback.clearCache()
            rect = tuple(feedback.queryComponent().getExtents(a.DESKTOP_COORDS))
            viewport = tuple(area.queryComponent().getExtents(a.DESKTOP_COORDS))
            return (rect, viewport) if state(feedback, a.STATE_SHOWING) and within(rect, viewport) else None
        bars = [node for node in nodes(area, 'scroll bar') if state(node, a.STATE_SHOWING)
                and node.queryValue().maximumValue > 0 and node.parent.parent == area
                and node.queryComponent().getExtents(a.DESKTOP_COORDS)[3] > node.queryComponent().getExtents(a.DESKTOP_COORDS)[2]]
        assert len(bars) <= 1, '内容竖向滚动条不唯一'
        bar = bars[0].queryValue() if bars else None
        before_scroll = bar.currentValue if bar else 0
        if not visible() and bar:
            bar.currentValue = bar.maximumValue
        rect, viewport = wait(visible)
        row = xwindow(self.process.pid, TITLE)
        assert row is not None
        snapshot(app_for(self.process.pid), self.output / f'export-{kind}-tree.json')
        image = shot(self.process.pid, TITLE, frame, row, self.output / f'export-{kind}.png')
        self.record(f'native_export_feedback_{kind}', state(feedback, a.STATE_SHOWING) and within(rect, viewport),
                    feedback=feedback.name, rect=rect, viewport=viewport, scroll_before=before_scroll,
                    scroll_after=bar.currentValue if bar else 0, scroll_max=bar.maximumValue if bar else 0, image_size=image)

    def extra_copy(self, expected):
        # 仅复制组依赖空 selection；占用时不获取 Gtk clipboard、不发键。
        owner = SelectionOwner()
        try:
            occupied = [name for name in ('CLIPBOARD', 'PRIMARY') if owner.xid(name)]
            if occupied:
                for test in ('native_clipboard_precondition', 'native_ctrl_a_c_clipboard',
                             'native_semantic_copy', 'native_context_menu_action',
                             'native_context_copy_clipboard', 'native_copy_log_unchanged'):
                    item = dict(test=test, result='SKIP', reason='已有 selection，未读取或覆盖', selections=occupied)
                    self.checks.append(item)
                    print(json.dumps(item, ensure_ascii=False), flush=True)
                return
        finally:
            owner.close()
        # Gtk 是独立于产品 Qt 进程的真实 X11 selection 读者；测试期间须独占桌面。
        import gi
        gi.require_version('Gtk', '3.0')
        gi.require_version('Gdk', '3.0')
        from gi.repository import Gdk, Gtk, GLib

        display = Gdk.Display.get_default()
        assert display is not None and display.get_name() == os.environ['DISPLAY']
        owner = SelectionOwner()
        try:
            self.copy_with_empty_selection(expected, owner, Gtk, Gdk, GLib)
        finally:
            owner.close()

    def copy_with_empty_selection(self, expected, owner, Gtk, Gdk, GLib):
        pid = self.process.pid
        def check_owners(clipboard_pids, primary_pids):
            assert owner.pid('CLIPBOARD') in clipboard_pids and owner.pid('PRIMARY') in primary_pids, '拒绝覆盖非自产 X11 selection'
        for name in ('CLIPBOARD', 'PRIMARY'):
            self.record('native_clipboard_precondition', owner.pid(name) == 0, selection=name,
                        limitation='已有选择不能无损恢复，拒绝复制；独占专用桌面，不并发操作')
        clipboard = Gtk.Clipboard.get(Gdk.Atom.intern('CLIPBOARD', False))
        def copied(expected_text):
            selection_pid = owner.pid('CLIPBOARD')
            assert selection_pid in (0, pid), '拒绝读取非自产剪贴板'
            if selection_pid == 0:
                return False
            value = clipboard.wait_for_text()
            assert owner.pid('CLIPBOARD') == pid, '读取期间所有者变化'
            return value == expected_text
        frame = self.main_frame()
        log = unique(frame, 'text', name='完整执行日志')
        row = xwindow(self.process.pid, TITLE)
        assert row is not None
        subprocess.run(['xdotool', 'windowactivate', '--sync', row[0]], check=True, timeout=5)
        wait(lambda: state(frame, a.STATE_ACTIVE))
        self.focus(log)
        area = unique(frame, 'filler', name='驱动安装内容')
        bars = [node for node in nodes(area, 'scroll bar') if state(node, a.STATE_SHOWING)
                and node.queryValue().maximumValue > 0 and node.parent.parent == area]
        assert len(bars) == 1, '外层内容滚动条不唯一'
        value = bars[0].queryValue()
        value.currentValue = value.maximumValue
        wait(lambda: value.currentValue == value.maximumValue)
        def log_visible():
            x, y, w, h = log.queryComponent().getExtents(a.DESKTOP_COORDS)
            ax, ay, aw, ah = area.queryComponent().getExtents(a.DESKTOP_COORDS)
            return ax <= x and x+w <= ax+aw and ay <= y and y+h <= ay+ah
        wait(log_visible)
        try:
            check_owners((0,), (0,))
            self.key(frame, log, 'ctrl+a', owners=((0,), (0,)))
            text = log.queryText()
            wait(lambda: text.getNSelections() == 1 and text.getSelection(0) == (0, text.characterCount))
            check_owners((0,), (0, pid))
            self.key(frame, log, 'ctrl+c', owners=((0,), (0, pid)))
            wait(lambda: copied(expected))
            self.record('native_ctrl_a_c_clipboard', True, reader='Gtk/Gdk X11', characters=len(expected),
                        sha256=hashlib.sha256(expected.encode('utf-8')).hexdigest())
            # Qt 5.12 atspiadaptor.cpp 的 CopyText 位于 EditableText（只读日志也提供该接口）。
            # 单独验证语义复制，不将其混称 Ctrl+C；菜单复制使用与之不同的末段。
            prefix = expected.splitlines()[0]
            editable = log.queryEditableText()
            check_owners((pid,), (0, pid))
            editable.copyText(0, len(prefix))
            wait(lambda: copied(prefix))
            self.record('native_semantic_copy', True, action='EditableText.CopyText', characters=len(prefix))
            line = expected.splitlines()[-1]
            start = len(expected) - len(line)
            check_owners((pid,), (0, pid))
            assert text.setSelection(0, start, len(expected)), 'AT-SPI 设置不同选区失败'
            wait(lambda: text.getNSelections() == 1 and text.getSelection(0) == (start, len(expected)))
            observed = []
            def showing(event):
                if event.detail1 and event.source.get_process_id() == self.process.pid:
                    observed.append(event.source)
            event_name = 'object:state-changed:showing'
            a.Registry.registerEventListener(showing, event_name)
            try:
                self.key(frame, log, 'Menu', owners=((pid,), (0, pid)))
                def menu_copy():
                    context = GLib.MainContext.default()
                    while context.pending():
                        context.iteration(False)
                    matches = []
                    for root in [app_for(self.process.pid)] + observed:
                        for _, node in walk(root):
                            if (node.getRoleName() == 'menu item'
                                and node.name.split('\t')[0].replace('&', '') in ('Copy', '复制', 'Copy (C)', '复制(C)')
                                and state(node, a.STATE_SHOWING) and enabled(node) and node not in matches):
                                matches.append(node)
                    assert len(matches) <= 1, '原生复制菜单项不唯一'
                    return matches[0] if matches else None
                copy = wait(menu_copy, seconds=4)
                snapshot(copy.parent, self.output / 'context-menu-tree.json')
            finally:
                a.Registry.deregisterEventListener(showing, event_name)
                print(json.dumps(dict(menu_events=[(node.getRoleName(), node.name) for node in observed]),
                                 ensure_ascii=False), flush=True)
            self.record('native_context_menu_action', copy is not None, shortcut='Menu')
            check_owners((pid,), (0, pid))
            self.press(copy, precondition=lambda: check_owners((pid,), (0, pid)))
            wait(lambda: copied(line))
            self.record('native_context_copy_clipboard', True, reader='Gtk/Gdk X11', characters=len(line),
                        sha256=hashlib.sha256(line.encode('utf-8')).hexdigest())
            self.record('native_copy_log_unchanged', self.log() == expected)
        finally:
            # 不主动清空或恢复 selection，避免覆盖并发用户的选择；自产 owner 随 Popen 退出释放。
            print('selection cleanup: product exit releases its ownership; clipboard manager may retain copied test text', flush=True)

    def main_frame(self):
        app = app_for(self.process.pid)
        assert app is not None, '应用已注销'
        return unique(app, 'frame', name=TITLE)

    def log(self):
        node = unique(self.main_frame(), 'text', name='完整执行日志')
        assert state(node, a.STATE_READ_ONLY), '日志应为只读'
        return read_text(node)

    def verify_steady_state(self, expected):
        frame = self.main_frame()
        panel = unique(frame, 'panel', name='系统与驱动')
        plan = unique(frame, 'panel', name='包检测与安装计划')
        values = {key: field(panel, key) for key in ('操作系统', 'CPU 架构')}
        self.record('system_values', values == {key: expected[key] for key in values}, values=values, expected=expected, selector='Role+Description')
        table = unique(plan, 'table', name='驱动组件表格').queryTable()
        self.record('empty_component_table', table.nRows == 0 and table.nColumns == 4)
        fields = {'阻断原因': field(frame, '阻断原因'), '任务状态': field(frame, '任务状态')}
        self.record('state_and_reason', fields == {
            '阻断原因': '驱动包缺失、不唯一或不可读；期望文件：kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip。请核对发布目录后重新检测。 ',
            '任务状态': '无法安装'}, fields=fields)
        buttons = {name: unique(frame, 'push button', name=name) for name in ('重新检测', '导出日志', '开始安装', '检测详情')}
        info = {name: {'enabled': state(node, a.STATE_ENABLED), 'sensitive': state(node, a.STATE_SENSITIVE),
                       'actions': actions(node), 'description': node.description} for name, node in buttons.items()}
        self.record('button_states', enabled(buttons['重新检测']) and enabled(buttons['导出日志'])
                    and disabled(buttons['开始安装']) and enabled(buttons['检测详情'])
                    and info['开始安装']['description'] == '当前无法安装，请查看检测结果', buttons=info)
        self.press(buttons['检测详情'])
        dialog = wait(lambda: next(iter(nodes(app_for(self.process.pid), 'dialog', name='逐包计划')), None))
        diagnostic = read_text(unique(dialog, 'text', name='完整检测信息'))
        self.record('diagnostic_details', all(key + '：' + val in diagnostic for key, val in expected.items())
                    and 'GPU 运行验证：未知（本阶段不验证真实 GPU）' in diagnostic
                    and '安装包状态：待预检' in diagnostic and '计划摘要：暂无逐包计划。' in diagnostic)
        self.press(unique(dialog, 'push button', name='关闭详情'))
        wait(lambda: not xwindow(self.process.pid, '逐包计划')
             and not any(n and n.getRoleName() == 'dialog' and n.name == '逐包计划' for n in app_for(self.process.pid)))
        frame = self.main_frame()
        progress = unique(frame, 'progress bar', name='检测进度', description='不确定进度')
        query = progress.queryValue()
        visible, showing = state(progress, a.STATE_VISIBLE), state(progress, a.STATE_SHOWING)
        self.record('progress_hidden_indeterminate', not visible and not showing and query.minimumValue == query.maximumValue == 0
                    and query.currentValue == -1, visible=visible, showing=showing,
                    value=[query.minimumValue, query.maximumValue, query.currentValue])
        feedback = unique(frame, 'label', description='导出结果')
        self.record('feedback_hidden', not state(feedback, a.STATE_VISIBLE) and not state(feedback, a.STATE_SHOWING)
                    and feedback.name == '', name=feedback.name)

    def run(self):
        assert os.getuid() != 0 and os.environ.get('DISPLAY') and os.environ.get('DBUS_SESSION_BUS_ADDRESS'), '需要现有普通用户 X11/DBus 会话'
        self.binary_hash = hashlib.sha256(self.binary.read_bytes()).hexdigest()
        environment = dict(os.environ, QT_QPA_PLATFORM='xcb', QT_LINUX_ACCESSIBILITY_ALWAYS_ON='1')
        with (self.output / 'app.stdout').open('wb') as stdout, (self.output / 'app.stderr').open('wb') as stderr:
            self.process = subprocess.Popen([str(self.binary)], cwd=self.output, env=environment, stdout=stdout, stderr=stderr)
        pid = self.process.pid
        win = wait(lambda: xwindow(pid, TITLE))
        app = wait(lambda: app_for(pid))
        self.record('launch_and_pid', app.get_process_id() == pid and app.getRoleName() == 'application'
                    and app.description == str(self.binary) and pid != os.getpid(), pid=pid, client_pid=os.getpid(),
                    app=app.name, window=win[0], description=app.description, sha256=self.binary_hash)
        frame = self.main_frame()
        self.record('window_unique', frame.get_process_id() == pid and frame.description == '显卡维护工具主窗口',
                    role=frame.getRoleName(), name=frame.name, description=frame.description)
        self.phase = 'resize'
        self.record('default_size', tuple(map(int, win[5:7])) == (1000, 680), size=win[5:7])
        win, extents, area = place_window(pid, TITLE, frame, self.size)
        self.record('resize', True, x11=win, atspi_extents=extents, work_area=area)
        self.phase = 'initial_tree'

        def finished(task_id):
            frame = self.main_frame()
            return field(frame, '任务状态') == '无法安装' and enabled(unique(frame, 'push button', name='重新检测'))

        wait(lambda: finished(1))
        frame = self.main_frame()
        rows = snapshot(app_for(pid), self.output / 'main-tree.json')
        self.record('complete_tree', len(rows) > 30, nodes=len(rows))
        self.record('section_semantics', unique(frame, 'label', description='当前业务导航').name == '驱动安装'
                    and unique(frame, 'label', description='页面标题').name == '驱动安装'
                    and unique(frame, 'filler', name='功能导航') is not None
                    and unique(frame, 'filler', name='驱动安装页面') is not None
                    and unique(frame, 'filler', name='驱动安装内容') is not None)
        self.record('main_image', True, size=shot(pid, TITLE, frame, win, self.output / 'main.png'))
        self.phase = 'read_and_select'
        expected = actual_system()
        self.verify_steady_state(expected)
        toggle = next((n for _, n in walk(self.main_frame()) if n.name == '展开执行日志' and state(n, a.STATE_SHOWING)), None)
        assert toggle and toggle.get_process_id() == self.process.pid and enabled(toggle)
        self.record('log_default_collapsed', not any(state(n, a.STATE_SHOWING) for name in ('执行日志摘要', '完整执行日志')
                                                    for n in nodes(self.main_frame(), 'text', name=name)))
        offered = actions(toggle)
        action = 'Press' if 'Press' in offered else 'Toggle'
        assert offered.count(action) == 1
        self.record('log_expand_action', bool(toggle.queryAction().doAction(offered.index(action))))
        summary = wait(lambda: next((n for n in nodes(self.main_frame(), 'text', name='执行日志摘要') if state(n, a.STATE_SHOWING)), None))
        short_text = read_text(summary)
        self.record('log_summary_read', state(summary, a.STATE_READ_ONLY) and 'task_id=' not in short_text
                    and ' rc=' not in short_text and all(expected[k] in short_text for k in ('CPU 架构', 'DEB 架构'))
                    and all(re.match(r'^\[\d{2}:\d{2}:\d{2}\] ', line) for line in short_text.splitlines())
                    and not any(state(n, a.STATE_SHOWING) for n in nodes(self.main_frame(), 'text', name='完整执行日志')))
        (self.output / 'log-summary.txt').write_text(short_text, encoding='utf-8')
        full = unique(self.main_frame(), 'check box', name='查看完整日志')
        offered = actions(full)
        action = 'Press' if 'Press' in offered else 'Toggle'
        assert full.get_process_id() == pid and offered.count(action) == 1 and full.queryAction().doAction(offered.index(action))
        wait(lambda: any(state(n, a.STATE_SHOWING) for n in nodes(self.main_frame(), 'text', name='完整执行日志')))
        first = self.log()
        (self.output / 'log-before.txt').write_text(first, encoding='utf-8')
        self.record('log_read', log_round(first, 1) and all(expected[k] in first for k in ('CPU 架构', 'DEB 架构')),
                    characters=len(first), read_only=True)
        self.phase = 'refresh'
        self.press(unique(self.main_frame(), 'push button', name='重新检测'))
        observations = []

        def new_round():
            frame = self.main_frame()
            status = field(frame, '任务状态')
            observations.append({'status': status, 'refresh_enabled': enabled(unique(frame, 'push button', name='重新检测'))})
            if not finished(2):
                return None
            text = self.log()
            return text if '[task_id=2]' in text else None

        second = wait(new_round)
        (self.output / 'log-after.txt').write_text(second, encoding='utf-8')
        self.record('refresh_new_round', second.startswith(first + '\n') and log_round(second[len(first) + 1:], 2),
                    before=len(first), after=len(second), observations=observations, task2=second.count('[task_id=2]'))
        self.verify_steady_state(expected)
        snapshot(app_for(pid), self.output / 'refreshed-tree.json')
        # 真实检测可能在首轮跨进程查询前完成；瞬态由 QtTest 确定性断言。
        self.checks.append(dict(test='checking_transient', result='SKIP', reason='跨进程轮询非原子，不能证明完整 Checking 瞬态', observations=observations))
        self.phase = 'export'
        before_files = {path.name for path in self.output.iterdir()}
        self.press(unique(self.main_frame(), 'push button', name='导出日志'))

        def find_dialog():
            current = app_for(pid)
            matches = nodes(current, 'dialog', name=EXPORT_TITLE) if current else []
            assert len(matches) <= 1, '导出弹窗不唯一'
            return matches[0] if matches else None

        dialog = wait(find_dialog)
        dw, extents, area = place_window(pid, EXPORT_TITLE, dialog)
        self.record('dialog_identity', dialog.get_process_id() == pid and dialog.description == '选择日志保存位置'
                    and dialog.parent == app_for(pid), role=dialog.getRoleName(), name=dialog.name,
                    description=dialog.description, pid=dialog.get_process_id(), window=dw[0],
                    modal=state(dialog, a.STATE_MODAL), atspi_extents=extents, work_area=area)
        snapshot(app_for(pid), self.output / 'dialog-tree.json')
        self.record('dialog_image', True, size=shot(pid, EXPORT_TITLE, dialog, dw, self.output / 'dialog.png'))
        filenames = [node for node in nodes(dialog, 'text') if node.name in ('File name:', '文件名：', '文件名:')]
        self.record('dialog_filename', len(filenames) == 1 and read_text(filenames[0]) == 'gpu-maintenance-log.txt')
        cancels = [node for node in nodes(dialog, 'push button') if node.name in ('Cancel', '取消')]
        assert len(cancels) == 1, '取消按钮不唯一'
        self.press(cancels[0])
        wait(lambda: not xwindow(pid, EXPORT_TITLE) and find_dialog() is None)
        added = {path.name for path in self.output.iterdir()} - before_files
        frame = self.main_frame()
        feedback = unique(frame, 'label', description='导出结果')
        self.record('export_cancel', added == {'dialog-tree.json', 'dialog.png'} and self.log() == second
                    and enabled(unique(frame, 'push button', name='导出日志'))
                    and not state(feedback, a.STATE_VISIBLE) and feedback.name == '', added_files=sorted(added))
        if self.size == (1000, 680):
            self.phase = 'export_escape_focus'
            row = xwindow(pid, TITLE)
            assert row and row[0] == win[0]
            subprocess.run(['xdotool', 'windowactivate', '--sync', row[0]], check=True, timeout=5)
            wait(lambda: state(self.main_frame(), a.STATE_ACTIVE))
            export = unique(self.main_frame(), 'push button', name='导出日志')
            self.focus(export)
            self.key(self.main_frame(), export, 'space')
            dialog = wait(self.export_dialog)
            wait(lambda: state(dialog, a.STATE_ACTIVE))
            target = self.output / 'escape-no-write.txt'
            self.enter_filename(dialog, target)
            self.key(dialog, self.filename(dialog), 'Escape')
            wait(lambda: not xwindow(pid, EXPORT_TITLE) and not self.export_dialog())
            wait(lambda: state(self.main_frame(), a.STATE_ACTIVE) and state(export, a.STATE_FOCUSED))
            self.record('native_export_escape_focus', not target.exists() and self.log() == second
                        and enabled(export) and not state(self.export_feedback(), a.STATE_VISIBLE),
                        focused=export.name, active=True, canceled=True)
            self.phase = 'native_export'
            self.extra_exports(second)
            self.phase = 'native_copy'
            self.extra_copy(second)
        self.phase = 'close'
        current = xwindow(pid, TITLE)
        assert current and current[0] == win[0], '关闭目标身份变化'
        subprocess.run(['wmctrl', '-ic', current[0]], check=True, timeout=5)
        app_rc = self.process.wait(timeout=8)
        wait(lambda: app_for(pid) is None and not owned_windows(pid))
        self.record('normal_exit', app_rc == 0, exit_code=app_rc, close_method='X11 WM_DELETE_WINDOW', atspi_unregistered=True)
        self.record('binary_unchanged', hashlib.sha256(self.binary.read_bytes()).hexdigest() == self.binary_hash, sha256=self.binary_hash)

    def cleanup(self):
        # 失败时仅回收 Popen 自己尚存活的子进程，不计作正常退出。
        if self.process is not None and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=3)
            print('cleanup exit', self.process.returncode, flush=True)

    def execute(self):
        self.output.mkdir(exist_ok=False)
        rc = 1
        try:
            self.run()
            rc = 0
        except (Exception, KeyboardInterrupt) as error:
            traceback.print_exc()
            self.checks.append(dict(test=self.phase, result='FAIL', error=str(error)))
        finally:
            try:
                self.cleanup()
            except Exception as error:
                traceback.print_exc()
                self.checks.append(dict(test='cleanup', result='FAIL', error=str(error)))
                rc = 1
            (self.output / 'results.json').write_text(json.dumps(dict(mode='real', size=self.size,
                exit_code=rc, checks=self.checks), ensure_ascii=False, indent=2), encoding='utf-8')
        return rc


def save_action(pid, wid, filename):
    # 只接受同用户、自产产品的同一 XID、唯一语义保存窗及准确路径。
    from types import SimpleNamespace
    assert os.getuid() != 0 and Path(f'/proc/{pid}').stat().st_uid == os.getuid()
    probe = Regression(Path('.'), Path('.'), (1000, 680))
    probe.process = SimpleNamespace(pid=pid)
    dialog = wait(probe.export_dialog)
    row = xwindow(pid, EXPORT_TITLE)
    assert row and row[0] == wid and state(dialog, a.STATE_ACTIVE)
    assert read_text(probe.filename(dialog)) == filename
    probe.save(dialog)
    return 0


def grab_timeout_test():
    # 实际 X11 负例：仅短时 grab，无键盘/鼠标事件；模拟 helper 卡住并用和正式 helper
    # 相同的 subprocess.run 超时终止机制验证 X server 连接释放。只在专用真实桌面执行。
    code = ('import runpy,time; m=runpy.run_path(__import__("sys").argv[1]); '
            'c=m["WindowInput"](); c.x.XGrabServer(c.display); c.x.XSync(c.display,0); '
            'print("GRABBED",flush=True); time.sleep(30)')
    try:
        subprocess.run([sys.executable, '-E', '-c', code, str(Path(__file__).resolve())],
                       check=True, stdout=subprocess.PIPE, timeout=2)
    except subprocess.TimeoutExpired as error:
        assert b'GRABBED' in (error.stdout or b''), '未实际到达 server grab'
    else:
        raise AssertionError('超时负例未触发')
    subprocess.run(['xdpyinfo'], stdout=subprocess.DEVNULL, check=True, timeout=5)
    print('PASS X11 grab worker timeout and server connection released', flush=True)
    return 0


def self_test():
    # 纯内存断言：在最后一次身份读取之后焦点/owner 变化，禁止发送任何键；
    # 所有拒绝路径必须释放 grab。无需 X11、AT-SPI 或外部进程。
    from types import SimpleNamespace
    from unittest.mock import Mock, patch

    for fault in ('none', 'role-query-focus-race', 'active-race', 'xres-owner', 'clipboard-owner', 'query-error'):
        connection = WindowInput.__new__(WindowInput)
        connection.root, connection.display = 1, 1
        connection.x = Mock()
        connection.timestamp = Mock(return_value=123)
        connection.window_pid = Mock(return_value=99 if fault == 'xres-owner' else 17)
        connection.active_window = Mock(return_value=99 if fault == 'active-race' else 42)
        connection.focused_window = Mock(return_value=99 if fault == 'role-query-focus-race' else 42)
        if fault == 'query-error':
            connection.focused_window.side_effect = RuntimeError('query failed')
        connection.pid = Mock(side_effect=lambda name: 99 if fault == 'clipboard-owner' and name == 'CLIPBOARD' else 0)
        connection.send_key = Mock()
        if fault == 'none':
            connection.guarded_key(17, 42, 'Escape', ((0,), (0,)))
            connection.send_key.assert_called_once_with(42, 'Escape', 123)
        else:
            try:
                connection.guarded_key(17, 42, 'Escape', ((0,), (0,)))
            except (AssertionError, RuntimeError):
                pass
            else:
                raise AssertionError(f'未拒绝：{fault}')
            connection.send_key.assert_not_called()
        connection.x.XUngrabServer.assert_called_once_with(1)
        print(f'PASS target guard {fault}')

    # 实际调用 Regression.key，复现 CR-01 getRoleName 导致焦点变化；
    # helper 接收唯一 XID，不使用全局键，也不在发送后读取已销毁对象。
    probe = Regression(Path('.'), Path('.'), (1000, 680))
    probe.process = SimpleNamespace(pid=17, poll=lambda: None)
    frame = SimpleNamespace(name=TITLE, get_process_id=lambda: 17)
    focus = [42]
    def role():
        focus[0] = 99
        return 'text'
    target = SimpleNamespace(name='目标', getRoleName=role, get_process_id=lambda: 17)
    sent = []
    def child(args, **kwargs):
        assert args[3:6] == ['--window-key', '17', '42'] and args[6] == 'Escape'
        assert kwargs == {'check': True, 'timeout': 5}
        conn = WindowInput.__new__(WindowInput)
        conn.root, conn.display, conn.x = 1, 1, Mock()
        conn.timestamp = lambda: 123
        conn.window_pid = lambda _: 17
        conn.active_window = lambda: 42
        conn.focused_window = lambda: focus[0]
        conn.send_key = lambda *args: sent.append(args)
        conn.guarded_key(17, 42, 'Escape')
    def query(args, **kwargs):
        return '42' if args[1] == 'search' else '17'
    with patch.multiple(__name__, a=SimpleNamespace(STATE_ACTIVE=1, STATE_FOCUSED=2, STATE_SHOWING=3),
                        xwindow=lambda *_: ['0x2a'], state=lambda *_: True, enabled=lambda _: True), \
            patch.object(subprocess, 'check_output', query), patch.object(subprocess, 'run', child):
        try:
            probe.key(frame, target, 'Escape')
        except AssertionError as error:
            assert '实际焦点' in str(error), str(error)
        else:
            raise AssertionError('竞态未阻断')
    assert not sent
    print('PASS CR-01 role-query race (no X11, no key sent)')

    for occupied in ('CLIPBOARD', 'PRIMARY'):
        probe.checks.clear()
        owner = Mock()
        owner.xid.side_effect = lambda name: 99 if name == occupied else 0
        with patch.multiple(__name__, SelectionOwner=lambda: owner), \
                patch.object(probe, 'copy_with_empty_selection') as copy:
            probe.extra_copy('自产测试文本')
            copy.assert_not_called()
        owner.close.assert_called_once_with()
        assert len(probe.checks) == 6 and all(c['result'] == 'SKIP' for c in probe.checks)
        print(f'PASS clipboard group skip {occupied}')
    return 0


def on_timeout(_signum, _frame):
    raise TimeoutError('外层测试期限到达')


def main():
    if not __debug__:
        raise RuntimeError('禁止关闭测试断言')
    global a
    if sys.argv[1:] == ['--self-test']:
        return self_test()
    if sys.argv[1:] == ['--grab-timeout-test']:
        assert os.getuid() != 0 and os.environ.get('DISPLAY')
        return grab_timeout_test()
    if sys.argv[1:2] == ['--window-key']:
        assert len(sys.argv) in (5, 6)
        pid, wid, key = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
        window_key(pid, wid, key, json.loads(sys.argv[5]) if len(sys.argv) == 6 else None)
        return 0
    import pyatspi as a
    if sys.argv[1:2] == ['--save-action']:
        assert len(sys.argv) == 5
        return save_action(int(sys.argv[2]), sys.argv[3], sys.argv[4])
    parser = argparse.ArgumentParser()
    parser.add_argument('binary', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('size', choices=('800x560', '1000x680', '1200x760'))
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, on_timeout)
    return Regression(args.binary, args.output, tuple(map(int, args.size.split('x')))).execute()


if __name__ == '__main__':
    raise SystemExit(main())
