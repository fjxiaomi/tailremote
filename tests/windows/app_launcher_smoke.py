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
WINDOWS, REFRESH, ALIAS, CODE, ADD, SHARES, REMOVE, ADDRESS, PORT, TOGGLE, LINK, COPY, NOTICE, PIN, OPEN_ADMIN, ALLOW_LOCKED = range(1001, 1017)


def session_locked():
    """独立读取 WTSINFOEX 第一级前缀，只有确实锁定时才走权限拒绝用例。"""
    class SessionPrefix(c.Structure):
        # 第一级联合体包含 LARGE_INTEGER，Windows 下按 8 字节对齐。
        _fields_ = [('level', w.DWORD), ('padding', w.DWORD), ('session', w.DWORD),
                    ('connection', c.c_int), ('flags', w.LONG)]

    api = c.windll.wtsapi32
    buf = c.c_void_p()
    size = w.DWORD()
    assert api.WTSQuerySessionInformationW(None, -1, 25, c.byref(buf), c.byref(size))
    try:
        assert size.value >= c.sizeof(SessionPrefix)
        info = SessionPrefix.from_address(buf.value)
        assert info.level == 1 and info.session and info.flags in (0, 1)
        return info.flags == 0
    finally:
        api.WTSFreeMemory(buf)


def start_test_browser(stack, chrome_path, pin):
    """两轮启停复用同一个隔离浏览器，避免为同一测试反复初始化临时配置。"""
    profile = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
    fingerprint = pin.replace('-', '+').replace('_', '/') + '='
    chrome, endpoint = launch_chrome(chrome_path, profile,
        extra_flags=['--ignore-certificate-errors-spki-list=' + fingerprint])
    stack.callback(stop, chrome)
    cdp = CDPClient(endpoint)
    stack.callback(cdp.close)
    return cdp


def hold_game_key(cdp, link, code, event):
    """每轮使用独立页面，保持画面和按键，不能先让浏览器主动断开。"""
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
    chrome_path = find_chrome() if live else None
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

        def control_icons():
            # 读取自绘列表用于选择图标的行数据，不依赖显示器缩放或当前选中行。
            return [send(SHARES, 0x0199, i) for i in range(send(SHARES, 0x018B))]  # LB_GETITEMDATA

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
        # 打开独立的本机检查器。无窗口、未启动、无控制时不得开始记录或触发任何系统操作。
        assert bounds(1017).right < bounds(TOGGLE).left
        press(1017)
        check = wait_for(lambda: user.GetWindow(dialog, 6), 3)
        assert check != dialog and user.GetWindow(check, 4) == dialog
        assert user.GetDlgItem(check, 1020) and user.GetDlgItem(check, 1025)
        assert not user.IsWindowEnabled(user.GetDlgItem(check, 1025))
        prompt = c.create_unicode_buffer(256)
        user.SendMessageW(user.GetDlgItem(check, 1020), 0x000D, len(prompt), c.addressof(prompt))
        assert 'Apps 当前会话' in prompt.value and '物理控制台' in prompt.value, prompt.value
        user.SendMessageW(user.GetDlgItem(check, 1026), 0x000D, len(prompt), c.addressof(prompt))
        assert prompt.value.startswith('显示输出：') and '已遮挡' not in prompt.value, prompt.value
        # 这里只查看本机状态，不触发安装、启动、卸载或 UAC 确认。
        user.SendMessageW(user.GetDlgItem(check, 1027), 0x000D, len(prompt), c.addressof(prompt))
        assert prompt.value.startswith('会话监护：'), prompt.value
        assert user.GetDlgItem(check, 1028) and user.GetDlgItem(check, 1029)
        user.SendMessageW(user.GetDlgItem(check, 1030), 0x000D, len(prompt), c.addressof(prompt))
        assert '未配对' in prompt.value and all(not user.IsWindowEnabled(user.GetDlgItem(check, item))
                                               for item in (1031, 1032)), prompt.value
        if session_locked():
            assert all(not user.IsWindowEnabled(user.GetDlgItem(check, item)) for item in (1028, 1029))
        user.SendMessageW(check, 0x0010, 0, 0)
        assert host.poll() is None and not user.IsWindowEnabled(control(TOGGLE))
        print('PASS: 本机恢复检查只读状态与缺少前提时禁止开始')
        # 不依赖固定像素值，验证双栏相对位置及系统重设字体后的下拉框高度。
        assert bounds(ALIAS).right < bounds(CODE).left
        assert bounds(WINDOWS).bottom < bounds(ALIAS).top < bounds(ADD).top
        assert bounds(ALLOW_LOCKED).right < bounds(ADD).left
        assert not user.IsWindowEnabled(control(ALLOW_LOCKED)) and not send(ALLOW_LOCKED, 0x00F0)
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
        # 锁屏授权只属于当前选择，重新选窗后不得继承。
        send(ALLOW_LOCKED, 0x00F5)
        assert send(ALLOW_LOCKED, 0x00F0) == 1 and '锁屏' in read(NOTICE)
        choose('Editor')
        assert not send(ALLOW_LOCKED, 0x00F0)
        write(CODE, 'bad')
        press(ADD)
        assert '8' in read(NOTICE) and send(SHARES, 0x018B) == 0
        codes = [secrets.token_hex(12), secrets.token_hex(12)]
        user.ShowWindow(layer, 4)
        locked = session_locked()
        for i, title in enumerate(['Editor', 'Game']):
            choose(title)
            if i == 1:
                send(ALLOW_LOCKED, 0x00F5)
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
            if i == 1 and locked:
                # 真实锁屏时不能为此夹具新增后台权限。先明确验证拒绝，再单独测试普通共享。
                wait_for(lambda: '不能新增锁屏控制权限' in read(NOTICE), 3)
                assert send(SHARES, 0x018B) == 1 and session_locked()
                assert send(ALLOW_LOCKED, 0x00F0) == 1
                send(ALLOW_LOCKED, 0x00F5)
                assert not send(ALLOW_LOCKED, 0x00F0)
                confirm_game(6, '跟随工作台客户端？' if follow else '同时共享托管游戏？')
                print('PASS: 已锁屏时拒绝新增后台权限，重新确认普通共享')
            # 模态框返回时父窗口会先恢复可用，校验值派生及列表更新可能尚未完成。
            # 等待当前选择已清空且条目数准确后再读标签，避免在两次窗口消息之间抢读旧列表。
            wait_for(lambda: send(SHARES, 0x018B) == i + 1 and not user.IsWindowEnabled(control(ALLOW_LOCKED)), 5)
            assert send(SHARES, 0x018B) == i + 1, read(NOTICE)
            label = c.create_unicode_buffer(600)
            assert send(SHARES, 0x0189, i, c.addressof(label)) > 0
            expected = '[跟随客户端]' if follow else '[含托管游戏]'
            assert (expected in label.value) == (i == 1)
            # 锁屏与 RDP 断开后的范围应和用户实际勾选的文案一致，不得向默认项扩散。
            rdp = 'RDP' in read(ALLOW_LOCKED)
            assert ('[锁屏可控]' in label.value) == (i == 1 and not locked and not rdp)
            assert ('[锁屏/RDP断开可控]' in label.value) == (i == 1 and not locked and rdp)
            assert not send(ALLOW_LOCKED, 0x00F0)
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
                    status = conn.getresponse().status
                    expected = (423,) if locked else (400, 423)
                    assert status in (expected if i == j else (403,)), (name, i, j, status)
        assert control_icons() == [0, 0], '仅开始监听或无效协商不能标成受控'
        print('PASS: 占用端口提示、重试、独立链接和授权码')
        if live:
            pin = read(PIN)
            cdp = start_test_browser(stack, chrome_path, pin)
            hold_game_key(cdp, base + 'game', codes[1], event)
            wait_for(lambda: control_icons() == [0, 1], 3)
            assert read(LINK) == base + 'editor', '未选中行的连接不能切换复制链接'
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
        assert control_icons() == [0, 0], '停止共享后不能保留受控图标'
        press(REMOVE)
        assert send(SHARES, 0x018B) == 1
        press(TOGGLE)
        wait_for(lambda: read(LINK) == base + 'game')
        assert control_icons() == [0]
        if live:
            assert read(PIN) == pin, '重启后测试主机身份发生变化'
            hold_game_key(cdp, base + 'game', codes[1], event)
            wait_for(lambda: control_icons() == [1], 3)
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
