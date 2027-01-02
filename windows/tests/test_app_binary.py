"""验证应用版的最终链接结果，避免误用含系统注入能力的桌面版对象文件。"""
from pathlib import Path
import subprocess
import sys


if __name__ == '__main__':
    dll_imports = subprocess.check_output([sys.argv[1], '/dump', '/imports', sys.argv[2]])
    if b'PostMessageW' not in dll_imports:
        raise RuntimeError('没有发现窗口消息输入路径')
    for name in (b'SendInput', b'SetForegroundWindow', b'SetActiveWindow', b'SetFocus',
                 b'AttachThreadInput', b'ClipCursor', b'SetCursorPos', b'SetPhysicalCursorPos',
                 b'InjectTouchInput', b'keybd_event', b'mouse_event', b'BlockInput'):
        if name in dll_imports:
            raise RuntimeError(f'应用版不应导入系统输入函数：{name!r}')
    # 独立应用版只允许查询安全状态；服务启动、凭据登录、注销与会话切换不属于该进程。
    for name in (b'LogonUserW', b'LogonUserA', b'WTSConnectSession', b'WTSDisconnectSession',
                 b'WTSLogoffSession', b'LockWorkStation', b'CreateServiceW', b'StartServiceW', b'ExitWindowsEx'):
        if name in dll_imports:
            raise RuntimeError(f'应用版不应导入系统会话控制函数：{name!r}')
    # 触控笔及安全序列在桌面版通过动态查找调用，不在静态导入表中。
    binary = Path(sys.argv[2]).read_bytes()
    # 防止检查版重新要求启动另一套桌面程序；同时检查编译后的资源和 Win32 宽字符串。
    for name in ('TailRemote.exe', '完整版 TailRemote'):
        if any(name.encode(encoding) in binary for encoding in ('utf-8', 'utf-16-le')):
            raise RuntimeError(f'应用版不能依赖外部桌面程序：{name}')
    for name in (b'InjectSyntheticPointerInput\x00', b'CreateSyntheticPointerDevice\x00', b'SendSAS\x00'):
        if name in binary:
            raise RuntimeError(f'应用版不应包含该动态调用：{name!r}')
    # 监护组件是包内的独立进程。外层不能注册服务，内层不能新增网络监听或切换 Windows 身份。
    guard = Path(sys.argv[2]).with_name('TailRemote.Apps.Guard.exe')
    if guard.read_bytes() not in binary:
        raise RuntimeError('未内嵌匹配本次构建的 Apps 会话监护组件')
    imports = subprocess.check_output([sys.argv[1], '/dump', '/imports', str(guard)]).lower()
    for name in (b'startservicectrldispatcherw', b'createservicew', b'deleteservice', b'createnamedpipew'):
        if name not in imports:
            raise RuntimeError(f'缺少监护组件接口：{name!r}')
    for name in (b'ws2_32.dll', b'winhttp.dll', b'wininet.dll', b'sendinput', b'blockinput', b'logonuser',
                 b'wtsconnectsession', b'wtsdisconnectsession', b'switchdesktop', b'createprocessasuser'):
        if name in imports:
            raise RuntimeError(f'事件监护不允许使用该能力：{name!r}')
