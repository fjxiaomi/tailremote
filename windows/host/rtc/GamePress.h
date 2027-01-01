#pragma once
#include <windows.h>

namespace tv {
// 浏览器按内容宽高归一化，而不是按末像素下标。把半个量化单位的舍入误差加回后取整，
// 不让右半屏的整像素点击偏左一格。输入是协议的无符号 16 位坐标，长度必须来自有效帧。
inline LONG gamePixel(LONG value, LONG extent) {
    const auto pixel = (2LL * value + 1) * extent / (2 * 65535);
    return pixel < extent ? LONG(pixel) : extent - 1;
}

// 点选一次投递完整按键，按住只投递按下；分帧策略不改变长按、拖动的释放时机。
enum class GamePressKind { Hold, Tap, FrameHold, FrameTap };
// Held 也表示抬起投递失败，调用方须保留原窗口捕获，在释放路径中补发。
enum class GamePressResult { Failed, Held, Released };

// 只在已核验的游戏客户区内设置分帧点，拖出窗口后的释放不能顺带移动到其他位置。
inline bool canFrameGamePoint(HWND game, POINT point) {
    RECT bounds{};
    return GetClientRect(game, &bounds) && bounds.right >= 2 && PtInRect(&bounds, point);
}

// 按钮事件本身坐标正确，但游戏在同轮读到下一次移动后才按当前指针计算地图落点。
// SDL 过滤同点移动，因此在按键边沿后立即插入同一行的相邻像素，再以相同键位回原点。
// 调用方须在发送按键前核验位置，不能在消息之间等待或查询窗口，否则离开事件可能抢先入队。
inline void anchorGameEdge(HWND game, WORD state, POINT point) {
    const LPARAM neighbor = MAKELPARAM(point.x > 0 ? point.x - 1 : 1, point.y);
    if (PostMessageW(game, WM_MOUSEMOVE, state, neighbor))
        PostMessageW(game, WM_MOUSEMOVE, state, MAKELPARAM(point.x, point.y));
}

// 调用前须验证授权、可见区域和客户区坐标。只向该窗口连续投递，不等待消息循环或改变系统指针。
inline GamePressResult postGamePress(HWND game, UINT down, WORD button, WORD modifiers, POINT client,
                                     GamePressKind kind) {
    const LPARAM position = MAKELPARAM(client.x, client.y);
    const WORD pressed = modifiers | button;
    const UINT up = button == MK_RBUTTON ? WM_RBUTTONUP : WM_LBUTTONUP;
    const bool split = kind == GamePressKind::FrameTap || kind == GamePressKind::FrameHold;
    if (split && !canFrameGamePoint(game, client)) return GamePressResult::Failed;

    // SDL 2.0.10 先更新位置，再按移动消息的键位生成按钮事件。标准按键消息使用同一状态，
    // 不能等到下一条消息才切换键位，否则后台离开通知可能先把位置改回本机光标。
    if (!PostMessageW(game, WM_MOUSEMOVE, pressed, position)) return GamePressResult::Failed;
    if (!PostMessageW(game, down, pressed, position)) {
        // 首条移动可能已经产生按下，队列满时也必须保留补发释放的机会。
        return PostMessageW(game, up, modifiers, position) ? GamePressResult::Failed : GamePressResult::Held;
    }
    if (split) anchorGameEdge(game, pressed, client);
    if (kind == GamePressKind::Hold || kind == GamePressKind::FrameHold) return GamePressResult::Held;

    // 在原点切换键位；即使前一轮定位已被处理，松手也不依赖上一次的悬停坐标。
    PostMessageW(game, WM_MOUSEMOVE, modifiers, position);
    if (!PostMessageW(game, up, modifiers, position)) return GamePressResult::Held;
    if (split) anchorGameEdge(game, modifiers, client);
    return GamePressResult::Released;
}
}
