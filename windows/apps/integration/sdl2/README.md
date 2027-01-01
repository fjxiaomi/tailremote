# SDL2 游戏端：在远程选行时保留游戏指针

这是供**能修改游戏端消息循环的开发者**使用的源码示例，不是安装到第三方游戏的插件。共享主机和浏览器无需更新。示例不修改游戏文件，不注入进程，也不移动系统光标。

## 适用情形

Windows 上的 SDL 2.0.10 在收到 `WM_MOUSELEAVE` 时可能按本机鼠标的位置补发移动。如果玩家在手机上按住某行，而本机鼠标在游戏窗口外，这一次移动就可能让列表判定为拖动，即使远端按下、抬起的位置完全一致。

`RemotePointer.h` 让游戏只在自己明确开启的远程模式中，暂缓把**指定窗口**的离开消息交给 SDL；退出时重新登记离开跟踪。按下、抬起、真实移动、滚轮、键盘以及其他窗口的消息仍按原流程分派。不需要记录、转发本地鼠标坐标。

**限制**：仅解决这条离开消息导致的误拖动，不会替代游戏自行查询的系统鼠标状态。模式开启时同一游戏窗口的本地离开反馈也会暂缓；不要让本地和远程同时操作同一个游戏窗口。此示例没有自动感知 TailRemote 的连接状态，不提供网络入口，也不替代主机授权。游戏必须有自己的可撤销开关，或由已有的可信会话生命周期驱动。没有游戏源码或官方扩展接口时，不能直接用这份头文件修复已安装的游戏。

## 在自有程序中接入

1. 本示例限定于 Windows、SDL2、由应用自行分派 Win32 消息的程序。若 SDL 默认负责取消息，在 `SDL_Init` 前调用 `SDL_SetHint(SDL_HINT_WINDOWS_ENABLE_MESSAGELOOP, "0")` 并检查返回值。这个设置**影响整个进程**。必须接管线程中所有窗口的原有消息分派，不能仅复制这一行。已有框架若不允许接管消息循环，不应更改此设置。
2. `#include "RemotePointer.h"`。在创建游戏窗口的线程中为该窗口保留一个 `tailremote::RemotePointer pointer;`。只有本地用户在游戏内允许远程操作后才调用 `pointer.begin(window)`，检查返回值；`window` 是本游戏自己的 `SDL_Window*`，不是工作台父窗口。
3. 在每帧 `SDL_PollEvent` 之前，让自己的 Win32 消息循环在 `DispatchMessage` 前调用 `pointer.consume(msg)`。以下代码仅示意插入点，应用自己的退出、快捷键和对话框处理必须保留。

```cpp
MSG msg{};
while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_QUIT) {
        running = false;
        break;
    }
    if (pointer.consume(msg)) continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
}
// 接着按游戏原有方式轮询和处理 SDL 事件。
```

4. 浏览器选择“游戏直控”，保留跨帧的按下和抬起。断开、取消授权、切换目标或关闭游戏时，先让已有按键释放完成，再在同一线程调用 `pointer.end()`。必须在 `SDL_DestroyWindow` 之前结束该对象的作用域。普通本地模式不调用 `begin`。

## 独立对照测试

准备官方 SDL2 Visual C++ 开发包（测试版本 2.0.10，含 `include`、`lib/x86` 和 `lib/x64`）。在仓库根目录运行，`$sdk` 指向开发包根目录。测试只在生成目录里复制测试依赖，和共享主机的默认构建相互独立。

```powershell
$sdk = 'C:\SDK\SDL2-2.0.10'
foreach ($arch in 'Win32','x64') {
    $build = "$env:LOCALAPPDATA\TailRemoteBuild\sdl-pointer-$arch"
    cmake -S windows/apps/integration/sdl2 -B $build -A $arch "-DSDL2_SDK=$sdk"
    cmake --build $build --config Release
    ctest --test-dir $build -C Release -V
}
```

测试期间需要桌面解锁，保持本机鼠标在测试窗口外，不切换前台。测试程序创建自己的非激活 SDL 窗口，按“原生分派 → 游戏端远程模式 → 恢复原生分派”分别点选五行。每次按住约 95 毫秒，检查实际 SDL 事件、按住期间的 `SDL_GetMouseState` 和松手状态，另检查真实拖动仍可用。这里的“选中”表示测试列表按实际事件判断为同一行的按下和松开、期间无越界移动，不代表某个第三方游戏已经接入。

SDL 2.0.10 另做一组后台落点对照：不启用游戏端过滤，刻意在定位消息与按钮消息之间分派 18 毫秒事件。左右键各点五次，比较分步更新和同一条定位消息携带新按键状态时的按下、抬起坐标。这里只验证游戏接到的 SDL 按钮事件，不验证后续 `SDL_GetMouseState`、游戏寻路或列表滚动行为。
