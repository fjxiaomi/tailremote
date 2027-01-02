"""手动锁屏回归：只共享本次启动的测试窗口，不替用户锁屏、解锁或改变电源设置。"""
import contextlib
import ctypes
import os
import http.client
import json
from pathlib import Path
import secrets
import socket
import ssl
import subprocess
import sys
import tempfile
import time

from app_sharing_smoke import CDPClient, find_chrome, launch_chrome, lines, stop, wait_for


def require_local_console():
    """只允许在物理控制台执行手动测试；RDP 及会话切换期间不提示用户锁屏。"""
    kernel = ctypes.WinDLL('kernel32')
    kernel.WTSGetActiveConsoleSessionId.restype = ctypes.c_uint32
    session = ctypes.c_uint32()
    console = kernel.WTSGetActiveConsoleSessionId()
    if (console == 0xffffffff or not kernel.ProcessIdToSessionId(os.getpid(), ctypes.byref(session))
            or session.value != console):
        raise SystemExit('已取消：当前不在本机物理控制台。请保留现有远程桌面连接，不要远程锁屏测试。')


def test_lock(build):
    require_local_console()
    chrome_path = find_chrome()
    with contextlib.ExitStack() as stack:
        profile = Path(stack.enter_context(tempfile.TemporaryDirectory(ignore_cleanup_errors=True)))
        fixture = subprocess.Popen([build / 'app-share-fixture.exe'], stdout=subprocess.PIPE)
        stack.callback(stop, fixture)
        event = lines(fixture)
        _, editor, game = event('ready ').split()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        host = subprocess.Popen([build / 'TailRemote.Apps.exe', '--port', str(port), '--share', 'editor=' + editor,
                                 '--share-locked', 'game=' + game], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        stack.callback(stop, host)
        codes = {name: secrets.token_hex(16) for name in ('editor', 'game')}
        host.stdin.write(('\n'.join(codes.values()) + '\n').encode())
        host.stdin.close()
        output = lines(host)
        output(editor)
        output(game)
        pin = output('TLS SPKI').split()[-1].replace('-', '+').replace('_', '/') + '='
        urls = {name: output('https://') for name in codes}
        chrome, endpoint = launch_chrome(chrome_path, profile, extra_flags=[
            '--ignore-certificate-errors-spki-list=' + pin, '--disable-background-timer-throttling',
            '--disable-backgrounding-occluded-windows', '--disable-renderer-backgrounding'])
        stack.callback(stop, chrome)
        cdp = CDPClient(endpoint)
        stack.callback(cdp.close)
        target = cdp.call('Target.createTarget', {'url': 'about:blank'})['targetId']
        sid = cdp.call('Target.attachToTarget', {'targetId': target, 'flatten': True})['sessionId']
        cdp.call('Page.navigate', {'url': urls['game']}, sid)

        def js(expr):
            return cdp.evaluate(expr, sid, user_gesture=True)

        def probe(name):
            # 未授权锁屏的窗口只应返回 423；伪造客户端选项不能扩大授权，也不能建立有效会话。
            conn = http.client.HTTPSConnection('127.0.0.1', port, context=ssl._create_unverified_context(), timeout=5)
            with contextlib.closing(conn):
                conn.request('POST', f'/app/{name}/offer', json.dumps({
                    'code': codes[name], 'sdp': 'invalid', 'allowLocked': True}), {'Content-Type': 'application/json'})
                return conn.getresponse().status

        def join():
            js(f'document.querySelector("#code").value={json.dumps(codes["game"])};document.querySelector("#join").click()')
            def ready():
                hidden, status = js('[document.querySelector("#stage").hidden,document.querySelector("#status").textContent]')
                if hidden and not status.startswith('正在'):
                    raise AssertionError(status)
                return not hidden
            wait_for(ready, 25)
            js('document.querySelector("#mode").value="game"')

        def check_motion():
            # 校验浏览器解码后的实际像素和目标窗口的按键回执，不能只看连接状态或编码器重发帧数。
            def paddle():
                return js('''(() => {
                    const v = document.querySelector('video');
                    if (v.readyState < 2 || v.paused) return -1;
                    const c = document.createElement('canvas'); c.width = 640; c.height = 1;
                    const ctx = c.getContext('2d'); ctx.drawImage(v,0,295,640,1,0,0,640,1);
                    const p = ctx.getImageData(0,0,640,1).data;
                    for (let i=0;i<640;i++) if(p[i*4]>180 && p[i*4+1]>180) return i;
                    return -1;
                })()''')
            time.sleep(1)
            before = paddle()
            assert before >= 0, '未收到测试游戏画面'
            js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keydown",{code:"KeyD",key:"d"}))')
            event('start ')
            wait_for(lambda: (x := paddle()) >= 0 and abs(x - before) > 20, 5)
            js('document.querySelector("video").dispatchEvent(new KeyboardEvent("keyup",{code:"KeyD",key:"d"}))')
            event('stop ')

        wait_for(lambda: js('document.readyState === "complete" && !!document.querySelector("#join")'))
        assert probe('editor') == 400
        join()
        check_motion()
        require_local_console()
        print('请在 60 秒内手动按 Win+L，保持锁屏约 30 秒后自行解锁。', flush=True)
        wait_for(lambda: probe('editor') == 423, 60)
        assert probe('game') == 409, '锁屏时原连接未保留'
        check_motion()
        js('document.querySelector("#quit").click()')
        wait_for(lambda: probe('game') == 400)
        join()
        check_motion()
        assert probe('editor') == 423, '已提前解锁，无法确认锁屏期间的输入和画面'
        print('PASS: 默认窗口拒绝访问，授权窗口锁屏后可继续控制、重连并传回变化的画面。', flush=True)
        wait_for(lambda: probe('editor') == 400, 120)
        check_motion()
        print('PASS: 解锁后原连接恢复操作。', flush=True)


if __name__ == '__main__':
    test_lock(Path(sys.argv[1]).resolve())
