"""在已登录、未锁屏的 Windows 桌面用多个浏览器页面验证独立画面、控制权交接和真实输入。"""
from __future__ import annotations

import contextlib
import ctypes
from ctypes import wintypes
import http.client
import json
from pathlib import Path
import queue
import secrets
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'e2e'))
from smoke.cdp import CDPClient
from smoke.web_harness import find_chrome, launch_chrome


def lines(proc):
    """异步读取测试程序的观测结果，任何等待均设置上限。"""
    messages = queue.Queue()
    def pump():
        for line in proc.stdout:
            messages.put(line.decode('utf-8', errors='replace').strip())
        messages.put('进程退出')
    threading.Thread(target=pump, daemon=True).start()
    def expect(prefix):
        line = messages.get(timeout=10)
        assert line.startswith(prefix), (prefix, line)
        return line
    return expect


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        proc.wait(timeout=8)


def wait_for(check, seconds=15):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(.08)
    raise AssertionError(f'等待超时: {check}')


def desktop_state():
    point = wintypes.POINT()
    foreground = ctypes.windll.user32.GetForegroundWindow()
    if not foreground or not ctypes.windll.user32.GetCursorPos(ctypes.byref(point)):
        return None
    return foreground, point.x, point.y


def tap(cdp, session, x, y):
    """由浏览器在屏幕坐标处派发一次轻触，不能用元素的 click() 绕过遮挡。"""
    cdp.call('Input.dispatchTouchEvent', {'type':'touchStart', 'touchPoints':[{'x':x,'y':y}]}, session)
    time.sleep(.09)
    cdp.call('Input.dispatchTouchEvent', {'type':'touchEnd', 'touchPoints':[]}, session)


def check_touch_layout(cdp, js, session):
    """按平板横屏和手机竖屏检查视频、画布与工具栏，再恢复原来的手机尺寸供坐标测试。"""
    def tap_control(selector):
        x, y = js(f"""(() => {{
            const r = document.querySelector('{selector}').getBoundingClientRect();
            return [r.left + r.width / 2, r.top + r.height / 2];
        }})()""")
        tap(cdp, session, x, y)

    for width, height in [(1440, 944), (390, 844)]:
        cdp.call('Emulation.setDeviceMetricsOverride', {
            'width': width, 'height': height, 'deviceScaleFactor': 2, 'mobile': True,
        }, session)
        wait_for(lambda: js('[innerWidth, innerHeight]') == [width, height])
        # 画布不接收事件，即便工具栏可见，也要检查下层视频是否占用了按钮的触控区。
        assert js("""(() => {
            const nav = document.querySelector('nav');
            const bar = nav.getBoundingClientRect();
            const fits = ['#screen', '#presentation'].every(selector => {
                const r = document.querySelector(selector).getBoundingClientRect();
                return r.top === 0 && r.left === 0 && r.width === bar.width && r.bottom === bar.top;
            });
            const stats = document.querySelector('#stats').getBoundingClientRect();
            const name = document.querySelector('#name').getBoundingClientRect();
            const mode = document.querySelector('#mode').getBoundingClientRect();
            const visible = name.width > 0 && name.right <= stats.left && stats.right <= innerWidth &&
                (stats.right <= mode.left || stats.bottom <= mode.top);
            return fits && visible && bar.bottom <= innerHeight && [...nav.querySelectorAll('select, button')].every(el => {
                const r = el.getBoundingClientRect();
                return el.contains(document.elementFromPoint(r.left + r.width / 2, r.top + r.height / 2));
            });
        })()"""), (width, height)
        for selector, hidden in [('#write', False), ('#cancel', True)]:
            tap_control(selector)
            wait_for(lambda: js('document.querySelector("#composer").hidden') == hidden, 3)
        # 网页内全屏不调用浏览器全屏接口，视频触控区和显示画布需同步填满视口。
        original = js('document.querySelector("#screen").getBoundingClientRect().height')
        tap_control('#pageFull')
        wait_for(lambda: js('document.querySelector("#toolbar").hidden'), 3)
        assert js("""!document.fullscreenElement && document.activeElement.matches('#screen') &&
            ['#screen', '#presentation'].every(selector => {
                const r = document.querySelector(selector).getBoundingClientRect();
                return r.top === 0 && r.left === 0 && r.width === innerWidth && r.height === innerHeight;
            })"""), (width, height)
        tap_control('#showToolbar')
        wait_for(lambda: js('document.querySelector("#showToolbar").hidden'), 3)
        assert js('document.querySelector("#screen").getBoundingClientRect().height') == original
    print('PASS: 横竖屏画面与触控区对齐，底栏可收起和恢复，所有控件均可命中', flush=True)


def check_embedded(cdp, js, session, event, mobile, hosted=None):
    """对独立渲染层验证真实画面持续变化、坐标还原及输入路由，不能把解码帧数当动画。"""
    wait_for(lambda: js('document.querySelector("#mode").value === "game"'))
    if hosted:
        assert js('document.querySelector("#mode").selectedOptions[0].textContent') == '游戏点选'
        assert js("!!document.querySelector('#mode option[value=direct]')")
    else:
        assert not js("!!document.querySelector('#mode option[value=direct]')")
    # 等待真实解码和第二次采样，不能把占位符或浏览器自身刷新率当作会话统计。
    def read_stats():
        return js("""['fps','speed','traffic'].map(id => document.getElementById(id).textContent)""")
    def stats_ready():
        fps, speed, traffic = read_stats()
        return fps.isdigit() and int(fps) > 0 and speed.endswith('B/s') and traffic.endswith('B')
    wait_for(stats_ready, 6)
    fps, speed, traffic = read_stats()
    assert float(speed.split()[0]) > 0 and float(traffic.split()[0]) > 0, (fps, speed, traffic)
    if mobile:
        wait_for(lambda: js('!document.querySelector("#presentation").hidden'))
        assert js('document.documentElement.scrollWidth <= innerWidth')
        check_touch_layout(cdp, js, session)
    # 直接读正在显示的图层，连续观察超过六秒，包括一次手动重建 WGC 帧池。
    def color():
        return js('''(() => {
            const layer = document.querySelector('#presentation');
            const source = layer.hidden ? document.querySelector('video') : layer;
            const ctx = document.createElement('canvas').getContext('2d');
            ctx.drawImage(source,0,0,32,18);
            const [r,g,b] = ctx.getImageData(16,9,1,1).data;
            return r > b+80 ? 1 : b > r+80 ? -1 : 0;
        })()''')
    for period in range(2):
        last, changes = 0, 0
        deadline = time.monotonic()+3.3
        while time.monotonic() < deadline:
            value = color()
            if value and last and value != last:
                changes += 1
            if value:
                last = value
            time.sleep(.075)
        assert changes >= 6, (period, changes)
        print('PASS: 屏幕颜色切换次数', changes, flush=True)
        if period == 0:
            js('document.querySelector("#refresh").click()')
    assert read_stats()[2] != traffic, '画面刷新后本次流量没有更新'
    print('PASS: 实时帧率、接收速度和本次累计流量', read_stats(), flush=True)
    def click(fx, fy, prefix, expected_x, expected_y):
        # 用实际视频矩形换算，触屏竖屏下存在大量上下留白，不能直接拿浏览器宽高定位。
        left, top, width, height = js("""(() => {
            const v=document.querySelector('video'), r=v.getBoundingClientRect();
            const s=Math.min(r.width/v.videoWidth,r.height/v.videoHeight);
            const w=v.videoWidth*s,h=v.videoHeight*s;
            return [r.left+(r.width-w)/2,r.top+(r.height-h)/2,w,h];
        })()""")
        x, y = left + width*fx, top + height*fy
        if mobile:
            tap(cdp, session, x, y)
        else:
            cdp.call('Input.dispatchMouseEvent', {'type':'mouseMoved','x':x,'y':y},session)
            time.sleep(.06)
            for kind, buttons in [('mousePressed',1), ('mouseReleased',0)]:
                cdp.call('Input.dispatchMouseEvent', {'type':kind,'x':x,'y':y,'button':'left','buttons':buttons,'clickCount':1},session)
                time.sleep(.09)
        _, cx, cy = event(prefix).split()
        assert abs(int(cx)-expected_x) <= 3 and abs(int(cy)-expected_y) <= 3, (cx,cy,expected_x,expected_y)

    def press_key(down, up):
        for action, expected in [('keydown',down), ('keyup',up)]:
            js(f"document.querySelector('video').dispatchEvent(new KeyboardEvent('{action}',{{code:'KeyD',key:'d'}}))")
            event(expected)

    if hosted:
        # 触控中断后不能误选中第一行，紧随其后的五次正常抬起应分别命中原始行。
        js("""(() => {
            const v=document.querySelector('video'),r=v.getBoundingClientRect();
            const opts={isPrimary:true, pointerId:7, button:0, buttons:1,
                clientX:r.x+r.width/2, clientY:r.y+r.height/2};
            v.dispatchEvent(new PointerEvent('pointerdown', opts));
            v.dispatchEvent(new PointerEvent('pointercancel', opts));
        })()""")
        for y in (30, 70, 110, 150, 190):
            click(.5, (366+y)/952, 'render-click ', 180, y)
        print('PASS: 取消触摸不选行，五行逐一选中且没有误滚动', flush=True)
    click(.5, .5, 'render-click ', *((180, 110) if hosted else (659, 344)))
    press_key('render-down', 'render-up')
    if hosted:
        # 先在工作台侧栏同一点连点，再点上方标签，检验键盘也能从游戏切到工作台再切回。
        def sidebar_active():
            return js("""(() => {
                const p = document.querySelector('#presentation');
                const ctx = document.createElement('canvas').getContext('2d');
                ctx.drawImage(p.hidden ? document.querySelector('video') : p,0,0,64,36);
                return ctx.getImageData(5,9,1,1).data[0] > 180;
            })()""")
        assert not sidebar_active()
        for fx, fy, active in [(.08,.25,True), (.08,.25,False), (.56,.14,True)]:
            click(fx, fy, 'click ', round(fx*1661), round(fy*951))
            wait_for(lambda: sidebar_active() == active, 4)
        press_key('start ', 'stop ')
        click(.5, .5, 'render-click ', 180, 110)
        press_key('render-down', 'render-up')
        print('PASS: 工作台侧栏重复点击、标签切换和游戏间的键鼠路由', flush=True)
        # 移动独立层后旧区域应恢复为工作台的蓝色背景；关闭游戏后不再接受新连接。
        layer, canvas = hosted
        assert ctypes.windll.user32.SetWindowPos(layer, 0, 45, 60, 360, 220, 0x14)
        def sample():
            return js("""(() => {
                const p = document.querySelector('#presentation');
                const ctx = document.createElement('canvas').getContext('2d');
                ctx.drawImage(p.hidden ? document.querySelector('video') : p,0,0,64,36);
                return [[6,4],[32,18]].map(([x,y])=>{const [r,g,b]=ctx.getImageData(x,y,1,1).data;return r-b;});
            })()""")
        wait_for(lambda: (v:=sample())[0] > 80 and v[1] < -80)
        assert ctypes.windll.user32.PostMessageW(canvas, 0x10, 0, 0)
        wait_for(lambda: not ctypes.windll.user32.IsWindow(canvas))
        print('PASS: 游戏层独立刷新、移动后恢复旧区域、关闭游戏', flush=True)
    print('PASS: 嵌入渲染层下的点击和按键', '手机触摸' if mobile else '电脑鼠标', flush=True)


def iced_window(stack, exe):
    """只连接本次创建的 Iced 实例，不枚举或操作实际工作台的内容。"""
    user = ctypes.windll.user32
    user.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    proc = subprocess.Popen([exe], stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
    stack.callback(stop, proc)
    found = []
    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def visit(hwnd, _):
        pid = wintypes.DWORD()
        user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value == proc.pid:
            title = ctypes.create_unicode_buffer(128)
            user.GetWindowTextW(hwnd, title, len(title))
            if title.value == 'TailRemote Iced Regression':
                found.append(hwnd)
                return False
        return True
    def ready():
        assert proc.poll() is None
        user.EnumWindows(visit, 0)
        return found
    hwnd = wait_for(ready)[0]
    # 让物理鼠标留在窗口外，触发 Winit 的异步离开通知，不主动改变焦点或鼠标位置。
    cursor = wintypes.POINT()
    assert user.GetCursorPos(ctypes.byref(cursor)), '请在已解锁的交互桌面运行浏览器测试'
    rect = wintypes.RECT()
    assert user.GetWindowRect(hwnd, ctypes.byref(rect))
    span = rect.right - rect.left
    left = 10 if cursor.x > span+20 else max(cursor.x+32, user.GetSystemMetrics(0)-span-10)
    assert user.SetWindowPos(hwnd, 0, left, 32, 0, 0, 0x11)
    user.ShowWindow(hwnd, 4)
    wait_for(lambda: user.IsWindowVisible(hwnd))
    return hwnd, lines(proc)


def check_iced(cdp, js, session, hwnd, event, mobile):
    """检查真正由 Iced 按钮触发的回调，而不以窗口收到了鼠标消息作为成功依据。"""
    user = ctypes.windll.user32
    bounds, origin = wintypes.RECT(), wintypes.POINT()
    assert ctypes.windll.dwmapi.DwmGetWindowAttribute(hwnd, 9, ctypes.byref(bounds), ctypes.sizeof(bounds)) == 0
    assert user.ClientToScreen(hwnd, ctypes.byref(origin))
    dpi = user.GetDpiForWindow(hwnd) / 96
    width, height = bounds.right - bounds.left, bounds.bottom - bounds.top
    left, top, vw, vh = js("""(() => {
        const v=document.querySelector('video'), r=v.getBoundingClientRect();
        const scale=Math.min(r.width/v.videoWidth,r.height/v.videoHeight);
        const w=v.videoWidth*scale,h=v.videoHeight*scale;
        return [r.left+(r.width-w)/2,r.top+(r.height-h)/2,w,h];
    })()""")
    for i, index in enumerate([0,1,2,2,1,0]*3, start=1):
        pt = wintypes.POINT()
        assert user.GetForegroundWindow() != hwnd and user.GetCursorPos(ctypes.byref(pt))
        assert not user.PtInRect(ctypes.byref(bounds), pt), '测试时本地鼠标应位于夹具窗口外'
        x = left + (origin.x - bounds.left + (110+190*index)*dpi) * vw/width
        y = top + (origin.y - bounds.top + 55*dpi) * vh/height
        if mobile:
            cdp.call('Input.dispatchTouchEvent', {'type':'touchStart','touchPoints':[{'x':x,'y':y}]},session)
            time.sleep(.08)
            cdp.call('Input.dispatchTouchEvent', {'type':'touchEnd','touchPoints':[]},session)
        else:
            cdp.call('Input.dispatchMouseEvent', {'type':'mouseMoved','x':x,'y':y},session)
            time.sleep(.04)
            for kind, buttons in [('mousePressed',1), ('mouseReleased',0)]:
                cdp.call('Input.dispatchMouseEvent', {'type':kind,'x':x,'y':y,'button':'left','buttons':buttons,'clickCount':1},session)
                time.sleep(.06)
        button = ['Add', 'Details', 'Logs'][index]
        assert event('clicked ') == f'clicked {button} {i}', (button, i)
    print('PASS: 后台 Iced 三个真实按钮的 18 次回调', '触屏' if mobile else '鼠标', flush=True)


def test_apps(build):
    # 纯授权回归无需浏览器。实际画面测试须在启动夹具和监听端口之前检查环境。
    auth_only = '--auth-only' in sys.argv
    chrome_path = None if auth_only else find_chrome()
    with contextlib.ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
        workbench = '--workbench' in sys.argv
        args = ['--workbench'] if workbench else []
        fixture = subprocess.Popen([build / 'app-share-fixture.exe', *args], stdout=subprocess.PIPE)
        stack.callback(stop, fixture)
        event = lines(fixture)
        _, editor, game = event('ready ').split()
        hosted = tuple(map(int, event('hosted ').split()[1:])) if workbench else None
        if hosted:
            # 使用实际工作台的物理像素尺寸，防止小夹具掩盖视频协商造成的缩放。
            assert ctypes.windll.user32.SetWindowPos(int(game), 0, 40, 50, 1662, 952, 0x14)
            assert ctypes.windll.user32.SetWindowPos(hosted[0], 0, 691, 416, 360, 220, 0x14)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        embedded = '--embedded' in sys.argv
        mobile = '--mobile' in sys.argv
        iced = '--iced' in sys.argv
        if iced:
            assert not embedded and not workbench
            hwnd, iced_event = iced_window(stack, Path(sys.argv[sys.argv.index('--iced')+1]).resolve())
            game = str(hwnd)
        if embedded:
            assert ctypes.windll.user32.SetWindowPos(int(game), 0, 20, 20, 1321, 756, 0x14)
            assert ctypes.windll.user32.PostMessageW(int(game), 0x8005, 1, 0)
            renderer = event('renderer ').split()[1]
            surface = subprocess.Popen([build/'app-share-fixture.exe', '--surface', str(fixture.pid), renderer],
                                       stdout=subprocess.PIPE)
            stack.callback(stop, surface)
            lines(surface)('surface-ready')
        extra = []
        if '--sdl' in sys.argv:
            sdl = subprocess.Popen([sys.executable, '-B', Path(__file__).with_name('app_sharing_sdl.py')],
                                   stdout=subprocess.PIPE)
            stack.callback(stop, sdl)
            sdl_event = lines(sdl)
            sdl_hwnd = int(sdl_event('ready ').split()[1])
            extra = ['--share', f'sdl={sdl_hwnd}']
        host = subprocess.Popen([build / 'TailRemote.Apps.exe', '--port', str(port),
                                 '--share', 'editor='+editor, '--share-game' if workbench else '--share', 'game='+game, *extra],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        stack.callback(stop, host)
        aliases = ['editor', 'game'] + (['sdl'] if extra else [])
        codes = [secrets.token_hex(12) for _ in aliases]
        host.stdin.write(('\n'.join(codes)+'\n').encode())
        host.stdin.close()
        output = lines(host)
        output(editor)
        output(game)
        if extra:
            output(str(sdl_hwnd))
        pin = output('TLS SPKI').split()[-1].replace('-', '+').replace('_', '/') + '='
        urls = [output('https://') for _ in aliases]
        assert urls == [f'https://127.0.0.1:{port}/app/{name}' for name in aliases]

        # 仅在回环地址测试临时会话；浏览器只豁免本次进程打印的公钥。
        def request(path, status, method='POST', code=codes[0], secure=True, headers=None):
            args = ('127.0.0.1', port)
            conn = (http.client.HTTPSConnection(*args, timeout=5, context=ssl._create_unverified_context())
                    if secure else http.client.HTTPConnection(*args, timeout=5))
            with contextlib.closing(conn):
                body = json.dumps({'code':code,'sdp':'invalid','displayID':'desktop'}) if method == 'POST' else None
                conn.request(method, path, body, {'Content-Type':'application/json', **(headers or {})})
                response = conn.getresponse()
                acceptable = (status,) if isinstance(status, int) else status
                assert response.status in acceptable, (path, status, response.status)
                data = response.read()
                assert all(secret.encode() not in data for secret in codes)
                assert 'Set-Cookie' not in response.headers
                if response.status in (400, 403, 404, 429):
                    assert 'X-App-Recovery' not in response.headers
                # 未在本机明确配对时，正确应用授权也不能取得设备挑战。
                assert 'X-App-Device-Check' not in response.headers
                if response.status == 429:
                    assert 1 <= int(response.getheader('Retry-After', '0')) <= 60
                    assert 'X-App-Window-State' not in response.headers
                if response.status == 423:
                    assert response.getheader('X-App-Recovery') in ('locked', 'disconnected', 'unknown')
                assert bool(response.getheader('X-App-Takeover')) == (response.status == 409)
                return response
        request('/app/game/offer', 403)
        request('/app/editor/offer', 403, code=codes[1])
        request('/app/unknown/offer', 403)
        # 授权码、无效租约和未绑定别名都不能直接发起机主设备配对。
        request('/app/editor/device', 403, headers={'X-App-Lease':codes[0]})
        request('/app/unknown/device', 403)
        request('/owner-device.js', 200, method='GET')
        request('/app/editor/offer', 403, headers={'Origin':'https://invalid.test'})
        request('/app/editor', 403, method='GET', secure=False)
        for path in ('/api/offer','/api/clipboard','/api/files/upload','/api/displays','/api/sessions/x/display'):
            request(path, 404)
        print('PASS: TLS、跨应用授权、来源和桌面接口限制', flush=True)
        if auth_only:
            # 仅验证真实 HTTPS 端口的授权边界，不发送有效 SDP、不启动采集。已锁屏必须拒绝会话。
            # 解锁后的正确凭据应通过授权并在解析无效 SDP 时失败，而不是误报密码错误。
            # 即使窗口最小化，授权失败或 SDP 无效的请求都不能改变本机窗口状态。
            hwnd = wintypes.HWND(int(editor))
            ctypes.windll.user32.ShowWindow(hwnd, 7)
            assert ctypes.windll.user32.IsIconic(hwnd)
            request('/app/editor/offer', 403, code=codes[1])
            expected = request('/app/editor/offer', (400, 423)).status
            assert ctypes.windll.user32.IsIconic(hwnd)
            request('/app/game/offer', expected, code=codes[1])
            for _ in range(8):
                request('/app/editor/offer', 403, code=codes[1])
            request('/app/editor/offer', 429)
            request('/app/game/offer', expected, code=codes[1])
            request('/app/game/session', 403, 'DELETE', headers={'X-App-Lease':'wrong'})
            print(f'PASS: 各应用独立授权、失败限速及无会话时拒绝撤销，协商返回 {expected}', flush=True)
            return
        chrome, endpoint = launch_chrome(chrome_path, tmp, extra_flags=[
            '--ignore-certificate-errors-spki-list='+pin, '--disable-background-timer-throttling',
            '--disable-backgrounding-occluded-windows', '--disable-renderer-backgrounding'])
        stack.callback(stop, chrome)
        cdp = CDPClient(endpoint)
        stack.callback(cdp.close)
        def open_viewer(url):
            target = cdp.call('Target.createTarget', {'url':'about:blank'})['targetId']
            session = cdp.call('Target.attachToTarget', {'targetId':target,'flatten':True})['sessionId']
            cdp.call('Page.enable', session_id=session)
            if mobile:
                cdp.call('Emulation.setDeviceMetricsOverride', {'width':390,'height':844,'deviceScaleFactor':2,'mobile':True},session)
                cdp.call('Emulation.setTouchEmulationEnabled', {'enabled':True,'maxTouchPoints':5},session)
            cdp.call('Page.navigate', {'url':url}, session)
            def js(expression):
                return cdp.evaluate(expression, session, user_gesture=True)
            wait_for(lambda: js('document.readyState === "complete" && !!document.querySelector("#join")'))
            return js, session

        def login(js, code):
            js(f'document.querySelector("#code").value={json.dumps(code)}; document.querySelector("#join").click()')

        def wait_frame(js, size):
            def frame():
                info = js('''[document.querySelector('#status').textContent,document.querySelector('#stage').hidden,
                    document.querySelector('video').videoWidth,document.querySelector('video').videoHeight]''')
                if not info[1]:
                    return info[2:]
                if not info[0].startswith('正在'):
                    raise AssertionError(info)
            actual = wait_for(frame, 25)
            if size:
                assert tuple(actual) == size, (actual, size)
            elif mobile and not iced:
                assert 0 < actual[0] <= 960 and 0 < actual[1] <= 540, actual

        def launch(url, code, size=(640, 360)):
            js, session = open_viewer(url)
            login(js, code)
            wait_frame(js, size)
            return js, session

        def prompt(js):
            """用正确授权码等待占用提示，默认焦点必须是取消，避免按回车误断线。"""
            login(js, codes[1])
            wait_for(lambda: js('document.querySelector("#takeover").open'))
            assert js('document.activeElement.matches("#takeover [value=cancel]")')
            assert js('document.querySelector("#takeoverApp").textContent') == 'game'

        def take_over(old_js, size, hold_key=False):
            """在新页面确认接管，随后由现有画面和输入检查验证新连接确实可用。"""
            js, sid = open_viewer(urls[1])
            prompt(js)
            if hold_key:
                # 新页面已获取焦点，此时让旧页面发出按下，避免切换标签时的失焦先释放按键。
                old_js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keydown",{code:"KeyD",key:"d"}))')
                event('start ')
            if mobile:
                x, y = js("""(() => {
                    const r = document.querySelector('#takeover [value=confirm]').getBoundingClientRect();
                    return [r.left + r.width/2, r.top + r.height/2];
                })()""")
                tap(cdp, sid, x, y)
            else:
                js('document.querySelector("#takeover [value=confirm]").click()')
            if hold_key:
                event('stop ')
            wait_frame(js, size)
            wait_for(lambda: old_js('document.querySelector("#stage").hidden && !document.querySelector("#join").disabled'))
            return js, sid

        if iced:
            js, sid = launch(urls[1], codes[1], None)
            check_iced(cdp, js, sid, hwnd, iced_event, mobile)
            js('document.querySelector("#quit").click()')
            with contextlib.suppress(Exception):
                cdp.call('Browser.close', timeout=2)
            return
        if embedded or workbench:
            js, sid = launch(urls[1], codes[1], (1662, 952) if hosted else None)
            if hosted:
                js, sid = take_over(js, (1662, 952))
                print('PASS: 接管后浏览器实际解码 1662×952 工作台画面', flush=True)
            check_embedded(cdp, js, sid, event, mobile, hosted)
            if hosted:
                # 允许清理线程结束正在关闭的旧会话，但绝不能再协商到新窗口。
                wait_for(lambda: request('/app/game/offer', (409, 410, 429), code=codes[1]).status == 410, 5)
                request('/app/editor/offer', 400)
                print('PASS: 关闭游戏使组合授权失效，不影响另一个共享', flush=True)
            js('document.querySelector("#quit").click()')
            assert js("[...document.querySelectorAll('#stats b')].every(el => el.textContent === '—')")
            with contextlib.suppress(Exception):
                cdp.call('Browser.close', timeout=2)
            return
        edit_js, edit_sid = launch(urls[0], codes[0])
        game_js, game_sid = launch(urls[1], codes[1])
        pixel = '''(() => { const c=document.createElement('canvas').getContext('2d');
            c.drawImage(document.querySelector('video'),0,0); return [...c.getImageData(32,32,1,1).data]; })()'''
        green, blue = edit_js(pixel), game_js(pixel)
        assert green[1] > 100 and green[2] < 130 and blue[2] > 140 and blue[1] < 100, (green,blue)
        # 接管标识不能代替授权码、撤销租约或跨应用使用。无效协商不能踢掉现有控制者。
        token = request('/app/game/offer', 409, code=codes[1]).getheader('X-App-Takeover')
        takeover = {'X-App-Takeover': token}
        request('/app/game/session', 403, 'DELETE', headers={'X-App-Lease': token})
        request('/app/game/offer', 403, headers=takeover)
        request('/app/editor/offer', 409, headers=takeover)
        request('/app/game/offer', 400, code=codes[1], headers=takeover)
        print('PASS: 同时解码两个不同的 WGC 窗口，遮挡不串画面，控制权独占', flush=True)
        if extra:
            sdl_js, sdl_sid = launch(urls[2], codes[2])
            sdl_js('document.querySelector("#mode").value="game"')
        before = desktop_state()
        assert ctypes.windll.user32.PostMessageW(int(game), 0x8001, 0, 0)
        event('observing')
        def click(js, sid):
            x,y = js('''(() => {const r=document.querySelector('video').getBoundingClientRect();
                return [r.left+r.width/2, r.top+r.height/2]})()''')
            for kind, buttons in [('mousePressed',1),('mouseReleased',0)]:
                cdp.call('Input.dispatchMouseEvent', {'type':kind, 'button':'left','x':x,'y':y,
                                                     'buttons':buttons,'clickCount':1}, sid)
        click(edit_js, edit_sid)
        edit_js('''document.querySelector('video').dispatchEvent(new KeyboardEvent('keydown',{code:'KeyA',key:'a'}));
            document.querySelector('#write').click();document.querySelector('#composer input').value='远程';
            document.querySelector('#composer').requestSubmit()''')
        event('text-ok')
        # 真正检查解码后的画面变化，单看网络帧数无法判断服务端是否只在重发同一张图。
        def paddle_x():
            return game_js('''(() => {
                const v = document.querySelector('video');
                if (v.readyState < 2 || v.paused) return -1;
                const canvas = document.createElement('canvas');
                canvas.width = 640; canvas.height = 1;
                const ctx = canvas.getContext('2d');
                ctx.drawImage(v,0,295,640,1,0,0,640,1);
                const px = ctx.getImageData(0,0,640,1).data;
                for(let i=0; i<640; ++i) if(px[4*i]>180 && px[4*i+1]>180) return i;
                return -1;
            })()''')
        # 回到游戏页面，检查暂停后的播放恢复及用户手动刷新。
        cdp.call('Page.bringToFront', session_id=game_sid)
        game_js('document.querySelector("video").pause()')
        wait_for(lambda: not game_js('document.querySelector("video").paused'), 4)
        game_js('document.querySelector("#refresh").click()')
        wait_for(lambda: abs(paddle_x()-40) <= 3, 5)
        game_js('document.querySelector("#mode").value="game"')
        click(game_js, game_sid)
        _, x, y = event('click ').split()
        assert abs(int(x)-320) <= 1 and abs(int(y)-180) <= 1
        game_js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keydown",{code:"KeyD",key:"d"}))')
        event('start 40')
        # 不向系统注入任何事件。游戏持续按键时，要求本地对照控件及另一个浏览器会话同时响应。
        assert ctypes.windll.user32.PostMessageW(int(game), 0x8004, 0, 0)
        event('local-ok')
        edit_js('''document.querySelector('#write').click();document.querySelector('#composer input').value='B';
            document.querySelector('#composer').requestSubmit()''')
        event('concurrent-ok')
        wait_for(lambda: paddle_x() > 65, 4)
        print('PASS: 暂停恢复、手动刷新及浏览器实际视频中可见球拍移动', flush=True)
        time.sleep(.20)
        game_js('window.dispatchEvent(new Event("blur"))')
        assert int(event('stop ').split()[-1]) != 40
        if extra:
            sdl_js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keydown",{code:"KeyD",key:"d"}))')
            sdl_event('start 36')
            time.sleep(.3)
            sdl_js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keyup",{code:"KeyD",key:"d"}))')
            assert int(sdl_event('stop ').split()[-1]) > 36
            print('PASS: 第三个独立进程 SDL 游戏持续读取按键并移动球拍', flush=True)
            assert ctypes.windll.user32.PostMessageW(sdl_hwnd, 0x10, 0, 0)
            assert sdl.wait(timeout=5) == 0
        after = desktop_state()
        print('PASS: 后台编辑框文字、游戏连续按键与释放、坐标', flush=True)
        assert ctypes.windll.user32.PostMessageW(int(game), 0x8002, 0, 0)
        _, state, samples = event('observer ').split()
        if before is not None and after is not None:
            assert before == after, (before, after)
        assert state == 'stable' and int(samples) >= 5, (state, samples)
        print(f'PASS: 窗口线程连续观测 {samples} 次，本地焦点及光标位置未变', flush=True)
        # 两个页面同时请求接管：取消不打断原操作，迟到的确认也不能撤销刚建立的新连接。
        pending, pending_sid = open_viewer(urls[1])
        prompt(pending)
        pending('document.querySelector("#takeover [value=cancel]").click()')
        wait_for(lambda: pending('!document.querySelector("#join").disabled'))
        assert not game_js('document.querySelector("#stage").hidden')
        prompt(pending)
        game_js, game_sid = take_over(game_js, (640, 360), hold_key=True)
        cdp.call('Page.bringToFront', session_id=pending_sid)
        pending('document.querySelector("#takeover [value=confirm]").click()')
        wait_for(lambda: pending('document.querySelector("#takeover").open && document.querySelector("#takeoverMessage").textContent.includes("更换")'))
        pending('document.querySelector("#takeover [value=cancel]").click()')
        wait_for(lambda: pending('!document.querySelector("#join").disabled'))
        cdp.call('Page.bringToFront', session_id=game_sid)
        assert edit_js(pixel)[1] > 100 and game_js(pixel)[2] > 140
        print('PASS: 取消保留原连接、确认接管释放旧按键、迟到确认需重新询问，其他应用不受影响', flush=True)
        assert ctypes.windll.user32.SetWindowPos(int(game), 0, 100, 150, 800, 480, 0x14)
        wait_for(lambda: game_js('document.querySelector("video").videoWidth===800'))
        click(game_js, game_sid)
        _, x, y = event('click ').split()
        assert abs(int(x)-400) <= 1 and abs(int(y)-240) <= 1
        assert ctypes.windll.user32.PostMessageW(int(editor), 0x10, 0, 0)
        time.sleep(.6)
        request('/app/editor/offer', 410)
        # 同一应用重复试错应限速，不能连带中断另一应用或阻止它再次连接。
        for _ in range(8):
            request('/app/editor/offer', 403, code=codes[1])
        request('/app/editor/offer', 429, code=codes[1])
        assert game_js(pixel)[2] > 140
        game_js('document.querySelector("#quit").click()')
        time.sleep(.6)
        launch(urls[1], codes[1], (800, 480))
        assert ctypes.windll.user32.PostMessageW(int(game), 0x10, 0, 0)
        assert host.wait(timeout=10) == 0
        print('PASS: 位置和分辨率变更、关闭单窗、释放后重连、所有窗口关闭后退出')
        with contextlib.suppress(Exception):
            cdp.call('Browser.close', timeout=2)


if __name__ == '__main__':
    test_apps(Path(sys.argv[1]).resolve())
