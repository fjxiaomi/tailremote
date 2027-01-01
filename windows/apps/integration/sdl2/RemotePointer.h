#pragma once

#include <SDL.h>
#include <SDL_syswm.h>

namespace tailremote {

// 仅供拥有窗口的游戏在自己的 Win32 消息循环内调用，不访问其他进程，也不改变系统指针。
// 游戏负责切换远程控制状态；对象、窗口及消息循环须在同一 UI 线程，窗口最后销毁。
class RemotePointer final {
public:
    RemotePointer() = default;
    RemotePointer(const RemotePointer&) = delete;
    RemotePointer& operator=(const RemotePointer&) = delete;
    ~RemotePointer() { end(); }

    // 在游戏明确进入远程控制时调用，不接受外部 HWND。切换游戏窗口前必须结束旧会话。
    bool begin(SDL_Window* window) {
        if (!window || hwnd_) return false;
        SDL_SysWMinfo info{};
        SDL_VERSION(&info.version);
        if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) return false;
        HWND handle = info.info.win.window;
        DWORD pid{};
        if (!handle || GetWindowThreadProcessId(handle, &pid) != GetCurrentThreadId() ||
            pid != GetCurrentProcessId()) return false;
        hwnd_ = handle;
        return true;
    }

    // 仅在从本线程队列移除消息后、交给 SDL 之前调用。返回 true 表示本条不再分派。
    // 旧版 SDL 会在离开时从系统鼠标合成一次大幅移动。只延后离开，保留真实的按键和拖动。
    bool consume(const MSG& message) {
        if (!hwnd_ || message.hwnd != hwnd_ || message.message != WM_MOUSELEAVE) return false;
        deferred_ = true;
        return true;
    }

    // 停止共享、撤销游戏内授权或销毁窗口前调用。先恢复正常分派，再结清一次性的离开跟踪。
    void end() {
        HWND handle = hwnd_;
        hwnd_ = nullptr;
        if (!deferred_) return;
        deferred_ = false;
        if (!handle || GetWindowThreadProcessId(handle, nullptr) != GetCurrentThreadId()) return;
        // 重新登记后由系统判断指针是否仍在窗口中，不伪造离开坐标，也不移动本地鼠标。
        TRACKMOUSEEVENT tracking{sizeof(TRACKMOUSEEVENT), TME_LEAVE, handle, 0};
        TrackMouseEvent(&tracking);
    }

private:
    HWND hwnd_ = nullptr;   // 空值表示本地模式，所有消息都按原流程分派。
    bool deferred_ = false; // 已消费过离开通知时，结束会话须重新登记跟踪。
};

} // namespace tailremote
