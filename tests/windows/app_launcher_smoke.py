"""无参数启动真实应用共享面板，只操作测试进程自己的控件和回环端口。"""
import contextlib
import ctypes as c
from ctypes import wintypes as w
import http.client
import json
from pathlib import Path
import secrets
import shutil
import socket
import ssl
import subprocess
import sys
import time
import tempfile

from app_sharing_smoke import CDPClient, find_chrome, launch_chrome, lines, stop, wait_for

user = c.windll.user32
user.GetDlgItem.argtypes = [w.HWND, c.c_int]
user.GetDlgItem.restype = w.HWND
user.GetWindow.restype = w.HWND
user.SendMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
user.SendMessageW.restype = w.LPARAM
user.IsWindowEnabled.argtypes = [w.HWND]
user.IsWindowVisible.argtypes = [w.HWND]
user.GetWindowRect.argtypes = [w.HWND, c.POINTER(w.RECT)]
user.GetWindowThreadProcessId.argtypes = [w.HWND, c.POINTER(w.DWORD)]
WINDOWS, REFRESH, ALIAS, CODE, ADD, SHARES, REMOVE, ADDRESS, PORT, TOGGLE, LINK, COPY, NOTICE, PIN, OPEN_ADMIN = range(1001, 1016)


def hold_game_key(stack, link, pin, code, event):
    """在回环地址打开真实 WebRTC 会话，保持画面和按键，不能先让浏览器主动断开。"""
    profile = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
    fingerprint = pin.replace('-', '+').replace('_', '/') + '='
    chrome, endpoint = launch_chrome(find_chrome(), profile,
        extra_flags=['--ignore-certificate-errors-spki-list=' + fingerprint])
    stack.callback(stop, chrome)
    cdp = CDPClient(endpoint)
    stack.callback(cdp.close)
    target = cdp.call('Target.createTarget', {'url': 'about:blank'})['targetId']
    session = cdp.call('Target.attachToTarget', {'targetId': target, 'flatten': True})['sessionId']
    cdp.call('Page.navigate', {'url': link}, session)
    def js(expr):
        return cdp.evaluate(expr, session, user_gesture=True)
    wait_for(lambda: js('document.readyState === "complete" && !!document.querySelector("#join")'))
    js(f'document.querySelector("#code").value={json.dumps(code)};document.querySelector("#join").click()')
    def connected():
        hidden, status = js('[document.querySelector("#stage").hidden,document.querySelector("#status").textContent]')
        if hidden and not status.startswith('正在'):
            raise AssertionError(status)
        return not hidden
    wait_for(connected, 25)
    x, y = js('''(() => {const r=document.querySelector('video').getBoundingClientRect();
                   return [r.left+r.width/2, r.top+r.height/2]})()''')
    for kind, buttons in [('mousePressed', 1), ('mouseReleased', 0)]:
        cdp.call('Input.dispatchMouseEvent', {'type': kind, 'x': x, 'y': y, 'button': 'left',
                                             'buttons': buttons, 'clickCount': 1}, session)
    event('render-click ')
    js("document.querySelector('video').dispatchEvent(new KeyboardEvent('keydown',{code:'KeyD',key:'d'}))")
    event('render-down')


def launch_test(build, exe, live=False, stalled=False, follow=False):
    with contextlib.ExitStack() as stack:
        app = build / 'app-share-fixture.exe'
        if follow:
            # 在临时目录内复现工作台进程名，窗口仍通过夹具 PID 和测试标题精确匹配。
            folder = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
            app = shutil.copyfile(app, folder / 'jz-desktop.exe')
        fixture = subprocess.Popen([app, '--workbench'], stdout=subprocess.PIPE,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        stack.callback(stop, fixture)
        event = lines(fixture)
        _, editor, _ = event('ready ').split()
        layer = w.HWND(int(event('hosted ').split()[1]))
        user.ShowWindow(layer, 0)
        # 模拟从资源管理器打开，不能依赖工作目录、外部 Web 文件或终端输入。
        host = subprocess.Popen([exe], stdin=subprocess.DEVNULL, cwd=build.parent,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        stack.callback(stop, host)
        found = []

        @c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
        def visit(hwnd, _):
            pid = w.DWORD()
            user.GetWindowThreadProcessId(hwnd, c.byref(pid))
            if pid.value == host.pid and user.IsWindowVisible(hwnd) and user.GetDlgItem(hwnd, WINDOWS):
                found.append(hwnd)
                return False
            return True

        def panel_ready():
            assert host.poll() is None, f'无参数启动意外退出，退出码 {host.returncode}'
            user.EnumWindows(visit, 0)
            return found

        dialog = wait_for(panel_ready, 8)[0]
        def control(index):
            return user.GetDlgItem(dialog, index)

        def send(index, message, param=0, arg=0):
            return user.SendMessageW(control(index), message, param, arg)

        def read(index):
            buffer = c.create_unicode_buffer(512)
            send(index, 0x000D, len(buffer), c.addressof(buffer))
            return buffer.value

        def write(index, value):
            buffer = c.create_unicode_buffer(value)
            assert send(index, 0x000C, 0, c.addressof(buffer))

        def press(index):
            assert user.IsWindowEnabled(control(index)), (index, read(NOTICE))
            user.SendMessageW(dialog, 0x0111, index, control(index))

        def choose(title):
            # 用测试进程的 PID 精确定位，不能选择用户已打开的同名应用。
            name = c.create_unicode_buffer(f'TailRemote · {title}   [{fixture.pid}]')
            row = send(WINDOWS, 0x0158, -1, c.addressof(name))
            assert row > 0, '未找到测试窗口'
            assert send(WINDOWS, 0x014E, row) == row
            user.SendMessageW(dialog, 0x0111, WINDOWS | (1 << 16), control(WINDOWS))

        def confirm_game(answer, expected='同时共享托管游戏？'):
            # 模态对话框会阻塞同步发送。异步触发添加后只操作本次面板拥有的确认框。
            assert user.PostMessageW(dialog, 0x0111, ADD, control(ADD))
            def question():
                popup = user.GetWindow(dialog, 6)
                title = c.create_unicode_buffer(80)
                pid = w.DWORD()
                if not popup or popup == dialog or user.GetWindow(popup, 4) != dialog:
                    return None
                user.GetWindowThreadProcessId(popup, c.byref(pid))
                user.GetWindowTextW(popup, title, len(title))
                if pid.value == host.pid and title.value == expected and user.IsWindowVisible(popup):
                    return popup
            popup = wait_for(question, 5)
            assert user.GetDlgItem(popup, answer)
            user.SendMessageW(popup, 0x0111, answer, user.GetDlgItem(popup, answer))
            wait_for(lambda: user.IsWindowEnabled(dialog))

        def bounds(index):
            box = w.RECT()
            assert user.GetWindowRect(control(index), c.byref(box))
            return box

        def check_state(has_rows, live):
            # 仅展示当前阶段可用的列表及链接，不能把旧会话的输出留在配置页面上。
            for item, shown in [(SHARES,has_rows), (REMOVE,has_rows and not live),
                                (LINK,live), (COPY,live), (PIN,live)]:
                assert bool(user.IsWindowVisible(control(item))) == shown, (item, read(NOTICE))
            if live:
                assert bounds(SHARES).bottom <= bounds(LINK).top
                assert bounds(LINK).right < bounds(COPY).left
                assert bounds(COPY).bottom < bounds(PIN).top

        time.sleep(.3)
        assert host.poll() is None and read(PORT) == '7450'
        assert '127.0.0.1' in read(ADDRESS) and not user.IsWindowEnabled(control(TOGGLE))
        assert not read(LINK) and not read(PIN)
        check_state(False, False)
        # 不依赖固定像素值，验证双栏相对位置及系统重设字体后的下拉框高度。
        assert bounds(ALIAS).right < bounds(CODE).left
        assert bounds(WINDOWS).bottom < bounds(ALIAS).top < bounds(ADD).top
        assert bounds(ADDRESS).right < bounds(PORT).left
        assert bounds(ADDRESS).top <= bounds(PORT).top < bounds(PORT).bottom <= bounds(ADDRESS).bottom
        assert bounds(TOGGLE).bottom < bounds(WINDOWS).top
        # 模拟选择列表中已失效的窗口；不得提示管理员权限或在此时接受授权码。
        assert not user.IsWindowVisible(control(OPEN_ADMIN))
        user.ShowWindow(w.HWND(int(editor)), 0)
        try:
            choose('Editor')
            assert not user.IsWindowEnabled(control(CODE)) and not user.IsWindowEnabled(control(ADD))
            assert not user.IsWindowVisible(control(OPEN_ADMIN)) and '刷新' in read(NOTICE)
            user.SendMessageW(dialog, 0x0111, ADD, control(ADD))
            assert '刷新' in read(NOTICE) and send(SHARES, 0x018B) == 0
        finally:
            user.ShowWindow(w.HWND(int(editor)), 4)
        press(REFRESH)
        choose('Editor')
        assert user.IsWindowEnabled(control(CODE)) and not user.IsWindowVisible(control(OPEN_ADMIN))
        write(CODE, 'bad')
        press(ADD)
        assert '8' in read(NOTICE) and send(SHARES, 0x018B) == 0
        codes = [secrets.token_hex(12), secrets.token_hex(12)]
        user.ShowWindow(layer, 4)
        for i, title in enumerate(['Editor', 'Game']):
            choose(title)
            write(ALIAS, title.lower())
            write(CODE, codes[i])
            if i == 0:
                confirm_game(2)  # 取消不会修改共享列表。
                assert send(SHARES, 0x018B) == 0
            if follow and i == 1:
                # 即使工作台尚无可见客户端，也要显式询问未来的共享范围。
                user.ShowWindow(layer, 0)
                confirm_game(2, '跟随工作台客户端？')
                assert send(SHARES, 0x018B) == 1
                confirm_game(6, '跟随工作台客户端？')
            else:
                confirm_game(7 if i == 0 else 6)  # 编辑器拒绝，游戏窗口确认。
            assert send(SHARES, 0x018B) == i + 1, read(NOTICE)
            label = c.create_unicode_buffer(600)
            assert send(SHARES, 0x0189, i, c.addressof(label)) > 0
            expected = '[跟随客户端]' if follow else '[含托管游戏]'
            assert (expected in label.value) == (i == 1)
        print('PASS: 托管游戏本机确认、取消、拒绝及组合共享标记')
        check_state(True, False)
        assert bounds(ADD).right < bounds(SHARES).left
        print('PASS: 无参数启动、双栏布局、窗口选择、短码拒绝、添加两个应用')
        with socket.socket() as occupied:
            occupied.bind(('127.0.0.1', 0))
            occupied.listen()
            port = occupied.getsockname()[1]
            write(PORT, str(port))
            press(TOGGLE)
            wait_for(lambda: '无法监听' in read(NOTICE))
            assert not read(LINK) and user.IsWindowEnabled(control(ADD))
        press(TOGGLE)
        base = f'https://127.0.0.1:{port}/app/'
        wait_for(lambda: read(LINK) == base + 'game')
        check_state(True, True)
        assert read(PIN) and not user.IsWindowEnabled(control(REMOVE))
        assert send(SHARES, 0x0186, 0) == 0
        user.SendMessageW(dialog, 0x0111, SHARES | (1 << 16), control(SHARES))
        assert read(LINK) == base + 'editor'
        # 对每个别名分别尝试另一应用的授权码；正确授权也不能借无效 SDP 建立会话。
        for i, name in enumerate(['editor', 'game']):
            for j, code in enumerate(codes):
                conn = http.client.HTTPSConnection('127.0.0.1', port, context=ssl._create_unverified_context(), timeout=4)
                with contextlib.closing(conn):
                    conn.request('POST', f'/app/{name}/offer', json.dumps({'code':code,'sdp':'invalid'}),
                                 {'Content-Type':'application/json'})
                    assert conn.getresponse().status in ((400, 423) if i == j else (403,))
        print('PASS: 占用端口提示、重试、独立链接和授权码')
        if live:
            hold_game_key(stack, base + 'game', read(PIN), codes[1], event)
        # 模拟浏览器预连接及尚未完成握手的连接，检查停止不会等待客户端超时。
        for pending in (b'', b'\x16'):
            conn = stack.enter_context(socket.create_connection(('127.0.0.1', port), timeout=3))
            if pending:
                conn.sendall(pending)
        time.sleep(.1)
        started = time.monotonic()
        press(TOGGLE)
        wait_for(lambda: user.IsWindowEnabled(control(REMOVE)), 5)
        assert ('停止超时' in read(NOTICE)) == stalled, read(NOTICE)
        if live:
            event('render-up')
        print(f'PASS: 保留连接时停止共享耗时 {time.monotonic()-started:.2f} 秒', flush=True)
        assert not read(LINK) and not read(PIN)
        check_state(True, False)
        press(REMOVE)
        assert send(SHARES, 0x018B) == 1
        press(TOGGLE)
        wait_for(lambda: read(LINK) == base + 'game')
        if live:
            hold_game_key(stack, base + 'game', read(PIN), codes[1], event)
        # 复现点击停止后马上关窗，期间重复的关闭消息不应延后退出。
        started = time.monotonic()
        press(TOGGLE)
        for _ in range(3):
            if stalled:
                time.sleep(.7)
            user.PostMessageW(dialog, 0x0010, 0, 0)
        assert host.wait(timeout=5) == 0
        assert fixture.poll() is None and user.IsWindow(layer), '不能连带关闭被共享程序'
        if stalled:
            assert 2.4 <= time.monotonic() - started < 4.5
        if live:
            event('render-up')
        print(f'PASS: 停止后立即关闭耗时 {time.monotonic()-started:.2f} 秒', flush=True)
        with socket.socket() as probe:
            probe.settimeout(1)
            assert probe.connect_ex(('127.0.0.1', port)) != 0
        print('PASS: 停止、移除、重新启动及关闭窗口后释放端口')


if __name__ == '__main__':
    folder = Path(sys.argv[1]).resolve()
    exe = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 and not sys.argv[2].startswith('--') else folder / 'TailRemote.Apps.exe'
    launch_test(folder, exe, '--live' in sys.argv, '--stalled' in sys.argv, '--follow' in sys.argv)
