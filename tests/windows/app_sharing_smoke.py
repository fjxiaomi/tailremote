"""在已登录、未锁屏的 Windows 桌面用两个浏览器页面验证独立画面和真实输入。"""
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


def test_apps(build):
    with contextlib.ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
        fixture = subprocess.Popen([build / 'app-share-fixture.exe'], stdout=subprocess.PIPE)
        stack.callback(stop, fixture)
        event = lines(fixture)
        _, editor, game = event('ready ').split()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        extra = []
        if '--sdl' in sys.argv:
            sdl = subprocess.Popen([sys.executable, '-B', Path(__file__).with_name('app_sharing_sdl.py')],
                                   stdout=subprocess.PIPE)
            stack.callback(stop, sdl)
            sdl_event = lines(sdl)
            sdl_hwnd = int(sdl_event('ready ').split()[1])
            extra = ['--share', f'sdl={sdl_hwnd}']
        host = subprocess.Popen([build / 'TailRemote.Apps.exe', '--port', str(port),
                                 '--share', 'editor='+editor, '--share', 'game='+game, *extra],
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
                return response.status
        request('/app/game/offer', 403)
        request('/app/editor/offer', 403, code=codes[1])
        request('/app/unknown/offer', 403)
        request('/app/editor/offer', 403, headers={'Origin':'https://invalid.test'})
        request('/app/editor', 403, method='GET', secure=False)
        for path in ('/api/offer','/api/clipboard','/api/files/upload','/api/displays','/api/sessions/x/display'):
            request(path, 404)
        print('PASS: TLS、跨应用授权、来源和桌面接口限制', flush=True)
        if '--auth-only' in sys.argv:
            # 仅验证真实 HTTPS 端口的授权边界，不发送有效 SDP、不启动采集。已锁屏必须拒绝会话。
            # 解锁后的正确凭据应通过授权并在解析无效 SDP 时失败，而不是误报密码错误。
            expected = request('/app/editor/offer', (400, 423))
            request('/app/game/offer', expected, code=codes[1])
            for _ in range(8):
                request('/app/editor/offer', 403, code=codes[1])
            request('/app/editor/offer', 429)
            request('/app/game/offer', expected, code=codes[1])
            request('/app/game/session', 403, 'DELETE', headers={'X-App-Lease':'wrong'})
            print(f'PASS: 各应用独立授权、失败限速及无会话时拒绝撤销，协商返回 {expected}', flush=True)
            return
        chrome, endpoint = launch_chrome(find_chrome(), tmp, extra_flags=[
            '--ignore-certificate-errors-spki-list='+pin, '--disable-background-timer-throttling',
            '--disable-backgrounding-occluded-windows', '--disable-renderer-backgrounding'])
        stack.callback(stop, chrome)
        cdp = CDPClient(endpoint)
        stack.callback(cdp.close)
        def launch(url, code, size=(640, 360)):
            target = cdp.call('Target.createTarget', {'url':'about:blank'})['targetId']
            session = cdp.call('Target.attachToTarget', {'targetId':target,'flatten':True})['sessionId']
            cdp.call('Page.enable', session_id=session)
            cdp.call('Page.navigate', {'url':url}, session)
            def js(expression):
                return cdp.evaluate(expression, session, user_gesture=True)
            wait_for(lambda: js('document.readyState === "complete" && !!document.querySelector("#join")'))
            js(f'document.querySelector("#code").value={json.dumps(code)}; document.querySelector("#join").click()')
            def frame():
                info = js('''[document.querySelector('#status').textContent,document.querySelector('#stage').hidden,
                    document.querySelector('video').videoWidth,document.querySelector('video').videoHeight]''')
                if not info[1]:
                    return info[2:]
                if not info[0].startswith('正在'):
                    raise AssertionError(info)
            actual = wait_for(frame, 25)
            assert tuple(actual) == size, (actual, size)
            return js, session
        edit_js, edit_sid = launch(urls[0], codes[0])
        game_js, game_sid = launch(urls[1], codes[1])
        pixel = '''(() => { const c=document.createElement('canvas').getContext('2d');
            c.drawImage(document.querySelector('video'),0,0); return [...c.getImageData(32,32,1,1).data]; })()'''
        green, blue = edit_js(pixel), game_js(pixel)
        assert green[1] > 100 and green[2] < 130 and blue[2] > 140 and blue[1] < 100, (green,blue)
        request('/app/game/offer', 409, code=codes[1])
        request('/app/game/session', 403, 'DELETE', headers={'X-App-Lease':'wrong'})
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
        time.sleep(.25)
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
