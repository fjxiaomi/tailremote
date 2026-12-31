#include "WindowInput.h"

namespace tv {
void WindowInput::receive(void* context, UINT count, const INPUT* events) {
    auto& self = *static_cast<WindowInput*>(context);
    for (UINT i = 0; i < count; ++i) {
        if (events[i].type == INPUT_MOUSE) self.mouse(events[i].mi);
        if (events[i].type == INPUT_KEYBOARD) self.keyboard(events[i].ki);
    }
}

bool WindowInput::post(HWND dest, UINT message, WPARAM w, LPARAM l) const {
    return target_->contains(dest) && PostMessageW(dest, message, w, l);
}

// 只在指定窗口子树内命中测试。桌面上的遮挡窗口、标题栏及其他进程的控件不是可操作区域。
HWND WindowInput::hit(POINT screen) const {
    HWND parent = target_->handle();
    for (int depth = 0; depth < 32; ++depth) {
        POINT client = screen;
        RECT bounds{};
        if (!ScreenToClient(parent, &client) || !GetClientRect(parent, &bounds) || !PtInRect(&bounds, client)) return nullptr;
        HWND child = ChildWindowFromPointEx(parent, client, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (child == parent) return parent;
        if (!target_->contains(child)) return nullptr;
        parent = child;
    }
    return nullptr;
}

HWND WindowInput::keyboardTarget() const {
    // 子控件销毁后不把原本给它的按键改投其他窗口，等待下一次明确点击。
    if (focused_) return target_->contains(focused_) ? focused_ : nullptr;
    GUITHREADINFO gi{sizeof(gi)};
    const DWORD thread = GetWindowThreadProcessId(target_->handle(), nullptr);
    if (thread && GetGUIThreadInfo(thread, &gi) && target_->contains(gi.hwndFocus)) return gi.hwndFocus;
    return target_->handle();
}

void WindowInput::keyboard(const KEYBDINPUT& key) {
    const bool up = (key.dwFlags & KEYEVENTF_KEYUP) != 0;
    if (!up && (IsIconic(target_->handle()) || !IsWindowVisible(target_->handle()))) return;
    if (key.dwFlags & KEYEVENTF_UNICODE) {
        if (!up) post(keyboardTarget(), WM_CHAR, key.wScan, 1);
        return;
    }
    const bool extended = (key.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0;
    const UINT vk = key.wVk ? key.wVk : MapVirtualKeyW(key.wScan | (extended ? 0xe000 : 0), MAPVK_VSC_TO_VK);
    if (!vk || vk >= held_.size() || vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS || vk == VK_MENU) return;
    HWND& held = held_[vk];
    if (up && !held) return;
    HWND dest = held ? held : keyboardTarget();
    const LPARAM bits = 1 | (LPARAM(key.wScan) << 16) | (extended ? 1 << 24 : 0) |
                        (held ? 1 << 30 : 0) | (up ? 0x80000000u : 0);
    const bool sent = post(dest, up ? WM_KEYUP : WM_KEYDOWN, vk, bits);
    if (up || sent) held = up ? nullptr : dest;
}

void WindowInput::mouse(const MOUSEINPUT& event) {
    const DWORD flags = event.dwFlags;
    if (flags & MOUSEEVENTF_MOVE) point_ = {event.dx, event.dy};
    RECT frame{};
    const bool visible = target_->frame(frame);
    POINT screen{frame.left + MulDiv(point_.x, frame.right - frame.left - 1, 65535),
                 frame.top + MulDiv(point_.y, frame.bottom - frame.top - 1, 65535)};
    // 按住期间模拟会话自己的捕获，不调用系统 SetCapture。即使窗口缩小也要清理原来的按下状态。
    HWND dest = drag_ ? drag_ : (visible ? hit(screen) : nullptr);
    WORD mask = 0;
    UINT msg = WM_MOUSEMOVE;
    bool up = false;
    if (flags & (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_LEFTUP)) {
        mask = MK_LBUTTON; up = (flags & MOUSEEVENTF_LEFTUP) != 0; msg = up ? WM_LBUTTONUP : WM_LBUTTONDOWN;
    } else if (flags & (MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_RIGHTUP)) {
        mask = MK_RBUTTON; up = (flags & MOUSEEVENTF_RIGHTUP) != 0; msg = up ? WM_RBUTTONUP : WM_RBUTTONDOWN;
    } else if (flags & (MOUSEEVENTF_MIDDLEDOWN | MOUSEEVENTF_MIDDLEUP)) {
        mask = MK_MBUTTON; up = (flags & MOUSEEVENTF_MIDDLEUP) != 0; msg = up ? WM_MBUTTONUP : WM_MBUTTONDOWN;
    } else if (flags & (MOUSEEVENTF_XDOWN | MOUSEEVENTF_XUP)) {
        mask = event.mouseData == XBUTTON1 ? MK_XBUTTON1 : MK_XBUTTON2;
        up = (flags & MOUSEEVENTF_XUP) != 0; msg = up ? WM_XBUTTONUP : WM_XBUTTONDOWN;
    } else if (flags & MOUSEEVENTF_WHEEL) msg = WM_MOUSEWHEEL;
    else if (flags & MOUSEEVENTF_HWHEEL) msg = WM_MOUSEHWHEEL;
    if (up) {
        if (!(buttons_ & mask)) return;
        buttons_ &= ~mask;
        if (!buttons_) drag_ = nullptr;
    }
    if ((!visible && !up) || !target_->contains(dest)) return;
    WORD state = buttons_ | (up ? 0 : mask) | (held_[VK_CONTROL] ? MK_CONTROL : 0) | (held_[VK_SHIFT] ? MK_SHIFT : 0);
    // 只有滚轮消息要求屏幕坐标，其余鼠标消息使用命中控件客户区坐标。
    POINT client = screen;
    if (msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL && !ScreenToClient(dest, &client)) return;
    if (post(dest, msg, MAKEWPARAM(state, event.mouseData), MAKELPARAM(client.x, client.y)) && mask && !up) {
        buttons_ |= mask;
        focused_ = drag_ = dest;
    }
}
}
