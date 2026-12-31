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
    # 触控笔及安全序列在桌面版通过动态查找调用，不在静态导入表中。
    binary = Path(sys.argv[2]).read_bytes()
    for name in (b'InjectSyntheticPointerInput\x00', b'CreateSyntheticPointerDevice\x00', b'SendSAS\x00'):
        if name in binary:
            raise RuntimeError(f'应用版不应包含该动态调用：{name!r}')
