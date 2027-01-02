"""通过真实 WebRTC 连接验证工作台客户端生命周期，只使用本次启动的私有测试窗口。"""
import contextlib
import ctypes
import json
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import time

from app_sharing_smoke import CDPClient, find_chrome, launch_chrome, lines, stop, wait_for


def check_menus(js, click, toggle_right, event):
    """在解码后的视频里测量菜单像素，不能仅凭主机看到弹窗判定远端可见。"""
    def color(x, y):
        return js(f"""(() => {{
            const c=document.createElement('canvas').getContext('2d');
            c.drawImage(document.querySelector('video'),{x},{y},1,1,0,0,1,1);
            return [...c.getImageData(0,0,1,1).data].slice(0,3);
        }})()""")

    def blue(x, y):
        r, g, b = color(x, y)
        return b > max(r, g)+65

    def green(x, y):
        r, g, b = color(x, y)
        return g > max(r, b)+65

    toggle_right(True)
    click(140, 100)
    event('right')
    _, x, y = event('menu-item ').split()
    x, y = int(x), int(y)
    wait_for(lambda: not blue(x, y), 4)
    click(x, y)
    assert event('native-end ') == 'native-end 102'
    wait_for(lambda: blue(x, y), 4)
    print('PASS: 原生右键菜单可见、点选第二项、关闭后静止背景恢复', flush=True)
    click(310, 140)
    event('right')
    event('other-menu')
    time.sleep(.5)
    assert blue(345, 180), '错误地采集了另一个窗口的菜单'
    click(610, 310)
    event('right')
    event('owned-menu')
    wait_for(lambda: green(540, 275), 4)
    click(540, 275)
    _, x, y = event('menu-click ').split()
    assert abs(int(x)-44)<=2 and abs(int(y)-39)<=2, (x,y)
    wait_for(lambda: blue(540, 275), 4)
    click(440, 105)
    event('right')
    event('owned-menu')
    wait_for(lambda: green(480, 155), 4)
    click(180, 95)
    event('menu-dismissed')
    wait_for(lambda: blue(480, 155), 4)
    toggle_right(False)
    click(360, 110)
    event('click ')
    print('PASS: 独立菜单边缘合成、坐标还原、外点不穿透、拒绝非所属菜单', flush=True)


def check(build, mobile, menus=False):
    """从没有客户端开始，检查画面和点击同时切换，过程中不刷新网页或重新登录。"""
    chrome_path = find_chrome()
    with contextlib.ExitStack() as stack:
        fixture = subprocess.Popen([build / 'app-share-fixture.exe', '--menus' if menus else '--follow'], stdout=subprocess.PIPE)
        stack.callback(stop, fixture)
        event = lines(fixture)
        game = event('ready ').split()[2]
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        host = subprocess.Popen([build / 'TailRemote.Apps.exe', '--port', str(port),
                                 '--share' if menus else '--share-workbench', 'desk='+game], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        stack.callback(stop, host)
        code = secrets.token_hex(12)
        host.stdin.write((code+'\n').encode())
        host.stdin.close()
        output = lines(host)
        output(game)
        pin = output('TLS SPKI').split()[-1].replace('-', '+').replace('_', '/') + '='
        url = output('https://')
        assert url == f'https://127.0.0.1:{port}/app/desk'
        temp = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
        chrome, endpoint = launch_chrome(chrome_path, temp, extra_flags=['--ignore-certificate-errors-spki-list='+pin])
        stack.callback(stop, chrome)
        cdp = CDPClient(endpoint)
        stack.callback(cdp.close)
        page = cdp.call('Target.createTarget', {'url': 'about:blank'})['targetId']
        sid = cdp.call('Target.attachToTarget', {'targetId': page, 'flatten': True})['sessionId']
        if mobile:
            cdp.call('Emulation.setDeviceMetricsOverride', {
                'width':390, 'height':844, 'deviceScaleFactor':2, 'mobile':True}, sid)
            cdp.call('Emulation.setTouchEmulationEnabled', {'enabled':True, 'maxTouchPoints':5}, sid)
        cdp.call('Page.navigate', {'url': url}, sid)

        def js(expr):
            return cdp.evaluate(expr, sid, user_gesture=True)

        wait_for(lambda: js('!!document.querySelector("#login")?.onsubmit'))
        js(f'document.querySelector("#code").value={json.dumps(code)};document.querySelector("#join").click()')
        def connected():
            hidden, status, width = js('[document.querySelector("#stage").hidden,document.querySelector("#status").textContent,document.querySelector("video").videoWidth]')
            if hidden and not status.startswith('正在'):
                raise AssertionError(status)
            return not hidden and width == 640

        wait_for(connected, 25)
        if not menus:
            assert js('!!document.querySelector("#mode option[value=direct]")')
        js('window.followStream=document.querySelector("video").srcObject')

        def frame(index):
            # 蓝色代表纯工作台，红色和绿色分别是两个独立的 SDL 测试窗口。此断言也检查流未被替换。
            def probe():
                value = js("""(() => {
                    const v=document.querySelector('video'), p=document.querySelector('#presentation');
                    if (v.srcObject!==window.followStream || document.querySelector('#stage').hidden) return -1;
                    const ctx=document.createElement('canvas').getContext('2d');
                    ctx.drawImage(p.hidden?v:p,0,0,32,18);
                    const [r,g,b]=ctx.getImageData(16,9,1,1).data;
                    return r>g+80 && r>b+80 ? 1 : g>r+80 && g>b+80 ? 2 : b>r+80 && b>g+80 ? 0 : 3;
                })()""")
                assert value != -1, '工作台原有连接断开'
                return value == index
            wait_for(probe, 9)

        def click(x, y, drift=0):
            """把测试画面上的位置换算成浏览器坐标，工具栏控件则直接使用其中心点。"""
            left, top, scale = js("""(() => {
                const r=document.querySelector('video').getBoundingClientRect(), s=Math.min(r.width/640,r.height/360);
                return [r.left+r.width/2-320*s,r.top+r.height/2-180*s,s];
            })()""")
            point = left+x*scale, top+y*scale
            click_viewport(*point, drift=drift)
            return point

        def click_viewport(x, y, drift=0):
            point = {'x':x, 'y':y}
            if mobile:
                cdp.call('Input.dispatchTouchEvent', {'type':'touchStart','touchPoints':[point]}, sid)
                if drift:
                    cdp.call('Input.dispatchTouchEvent', {'type':'touchMove', 'touchPoints':[{'x':x, 'y':y+drift}]}, sid)
                time.sleep(.08)
                cdp.call('Input.dispatchTouchEvent', {'type':'touchEnd','touchPoints':[]}, sid)
            else:
                for kind, buttons in [('mousePressed',1), ('mouseReleased',0)]:
                    cdp.call('Input.dispatchMouseEvent', {**point,'button':'left','type':kind,
                                                        'buttons':buttons,'clickCount':1}, sid)
                    time.sleep(.07)

        def sidebar(y, index):
            click(60, y)
            event('click ')
            if index:
                canvas = int(event(f'active {index} ').split()[-1])
            else:
                event('empty')
                canvas = None
            return canvas

        def canvas_click(index, x=180, y=110, right=False, drift=0):
            """交替命中相距较远的点；分开核对游戏子窗收到的坐标与主机回执在浏览器上的投影。"""
            frame(index)
            js("window.previousPoint=document.querySelector('.game-point')")
            expected = click(140+x, 70+y, drift=drift)
            for action in (('right-down', 'right-up') if right else ('client-click',)):
                response = event(f'{action} {index} ').split()
                assert abs(int(response[2])-x)<=2 and abs(int(response[3])-y)<=2, (response, x, y)
            shown = wait_for(lambda: js("""(() => {
                const p=document.querySelector('.game-point');
                if (!p || p===window.previousPoint || getComputedStyle(p).pointerEvents!=='none') return null;
                const r=p.getBoundingClientRect();
                return [r.left+r.width/2, r.top+r.height/2];
            })()"""), 2)
            assert all(abs(a-b)<3 for a,b in zip(expected, shown)), (expected, shown)

        def toggle_right(enabled):
            """用真实点击切换，检查按钮在窄屏上没有被视频或其他控件遮住。"""
            x, y = js("""(() => {
                const r=document.querySelector('#rightMode').getBoundingClientRect();
                return [r.left+r.width/2,r.top+r.height/2];
            })()""")
            click_viewport(x, y)
            wait_for(lambda: js("document.querySelector('#rightMode').getAttribute('aria-checked')") == str(enabled).lower(), 3)

        frame(0)
        if menus:
            check_menus(js, click, toggle_right, event)
            js('document.querySelector("#quit").click()')
            with contextlib.suppress(Exception):
                cdp.call('Browser.close', timeout=2)
            return
        first = sidebar(35, 1)
        canvas_click(1)
        if mobile:
            # 小屏上不足 4 个屏幕像素的漂移已经超过游戏的 5 像素阈值，仍应按起点点击。
            canvas_click(1, 155, 83, drift=3.9)
            # 真正的拖动仍须到达游戏；等待对应的回执，不能将它当成下一次点击的落点。
            js("window.previousPoint=document.querySelector('.game-point')")
            click(320, 180, drift=22)
            event('render-scroll')
            wait_for(lambda: js("!!document.querySelector('.game-point') && document.querySelector('.game-point')!==window.previousPoint"), 2)
        # 客户区左上、右下、右上、左下，覆盖缩放、上下留黑及客户端内的非中心点。
        for mode in ('game', 'list', 'direct'):
            js(f"document.querySelector('#mode').value='{mode}';document.querySelector('#mode').dispatchEvent(new Event('change'))")
            canvas_click(1, 62, 42)
            canvas_click(1, 274, 165)
            toggle_right(True)
            canvas_click(1, 324, 30, right=True)
            canvas_click(1, 27, 194, right=True)
            toggle_right(False)
        js("document.querySelector('#mode').value='game';document.querySelector('#mode').dispatchEvent(new Event('change'))")
        canvas_click(1)
        print('PASS: 三种模式左右键远距离切换，游戏坐标和主机落点回执均正确', '触屏' if mobile else '鼠标', flush=True)
        # 按住旧客户端的按键再换窗，释放必须送给原目标，不能传给新目标。
        js("document.querySelector('video').dispatchEvent(new KeyboardEvent('keydown',{code:'KeyD',key:'d'}))")
        event('render-down')
        click(60, 100)
        event('click ')
        # 旧游戏线程释放按键与工作台启动第二个进程并行，两条回执顺序不固定。
        receipts = [event(''), event('')]
        assert 'render-up' in receipts and any(line.startswith('active 2 ') for line in receipts), receipts
        second = int(next(line for line in receipts if line.startswith('active 2 ')).split()[-1])
        js("document.querySelector('video').dispatchEvent(new KeyboardEvent('keyup',{code:'KeyD',key:'d'}))")
        canvas_click(2)
        assert sidebar(35, 1) == first
        canvas_click(1)
        print('PASS: 空工作台启动 A、启动 B、切回 A，画面、按键和点击均跟随', flush=True)
        sidebar(180, 0)
        wait_for(lambda: not ctypes.windll.user32.IsWindow(first))
        frame(0)
        assert sidebar(100, 2) == second
        canvas_click(2)
        sidebar(250, 0)
        frame(0)
        # 即使窗口和进程拓扑都匹配，其他工作台的显示标记也不能获得画面和控制权。
        sidebar(320, 2)
        time.sleep(.7)
        frame(0)
        click(320, 180)
        event('click ')
        assert sidebar(100, 2) == second
        canvas_click(2)
        sidebar(180, 0)
        wait_for(lambda: not ctypes.windll.user32.IsWindow(second))
        frame(0)
        sidebar(35, 1)
        canvas_click(1)
        print('PASS: 关闭、隐藏、拒绝错误归属、关闭最后一个客户端再新建，原连接保持', flush=True)
        js('document.querySelector("#quit").click()')
        with contextlib.suppress(Exception):
            cdp.call('Browser.close', timeout=2)


if __name__ == '__main__':
    check(Path(sys.argv[1]), '--mobile' in sys.argv, '--menus' in sys.argv)
