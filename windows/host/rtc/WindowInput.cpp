#include "WindowInput.h"
#include <cstdlib>

namespace tv {
WindowInput::WindowInput(std::shared_ptr<WindowTarget> target)
    : owner_(std::move(target)), target_(owner_), winit_(owner_->usesWinit()) {
    if (owner_->hostsGames()) holdWorker_ = std::jthread([this](std::stop_token stop) { waitForHold(stop); });
}

// 长按不能依赖后续移动包，也不能在 WebRTC 收包线程中休眠。取消、换手势或退出均可唤醒等待。
void WindowInput::waitForHold(std::stop_token stop) {
    std::unique_lock lock(gestureMutex_);
    // 切换工作台客户端时，即使浏览器再也不发包，也要及时释放旧游戏中的拖动和按键。
    if (owner_->followsClients()) {
        while (!stop.stop_requested()) {
            syncClient();
            if (gamePress_ && gameMode_ == GameMode::Tap &&
                std::chrono::steady_clock::now() >= gamePress_->deadline) commitGamePress(false);
            gestureChanged_.wait_for(lock, stop, std::chrono::milliseconds(40), [] { return false; });
        }
        return;
    }
    // 列表模式只按位移判定拖动。用户停在某一行思考时，不能因计时到期而按住滚动条。
    while (gestureChanged_.wait(lock, stop, [this] { return gamePress_ && gameMode_ == GameMode::Tap; })) {
        const auto deadline = gamePress_->deadline;
        const bool changed = gestureChanged_.wait_until(lock, stop, deadline, [this, deadline] {
            return gameMode_ != GameMode::Tap || !gamePress_ || gamePress_->deadline != deadline;
        });
        if (stop.stop_requested()) return;
        if (!changed) commitGamePress(false);
    }
}

// 仅在持有 gestureMutex_ 时切换。原目标的标记、父子关系或 PID 失效时只清理本地状态，
// 不能把迟到的抬起、重复键或未完成的点击投给处在相同屏幕位置的另一个客户端。
void WindowInput::syncClient() {
    if (!owner_->followsClients()) return;
    auto next = owner_->currentClient();
    if (!next) next = owner_;
    if (next == target_) return;
    cancelGamePress();
    const HWND old = target_->gameInput();
    if (old) {
        if (drag_ == old) {
            auto release = [&](WORD mask, UINT message, WORD extra = 0) {
                if (!(buttons_ & mask)) return;
                buttons_ &= ~mask;
                post(old, message, MAKEWPARAM(buttons_, extra), lastGamePoint_);
            };
            release(MK_LBUTTON, WM_LBUTTONUP);
            release(MK_MBUTTON, WM_MBUTTONUP);
            release(MK_RBUTTON, WM_RBUTTONUP);
            release(MK_XBUTTON1, WM_XBUTTONUP, XBUTTON1);
            release(MK_XBUTTON2, WM_XBUTTONUP, XBUTTON2);
            drag_ = nullptr;
        }
        for (UINT slot = 0; slot < held_.size(); ++slot) {
            if (held_[slot] != old) continue;
            KEYBDINPUT key{};
            if (slot >= 256) key.wVk = WORD(slot - 256);
            else key.wScan = WORD(slot & 0x7f);
            key.dwFlags = KEYEVENTF_KEYUP | (slot < 256 && (slot & 0x80) ? KEYEVENTF_EXTENDEDKEY : 0);
            keyboard(key);
            ignoreRepeat_[slot] = true;
        }
        if (focused_ == old) {
            focused_ = nullptr;
            needClick_ = true;
        }
    }
    lastClick_ = {};
    target_ = std::move(next);
}

void WindowInput::setGameMode(GameMode mode) {
    if (!owner_->hostsGames()) return;
    std::lock_guard lock(gestureMutex_);
    cancelGamePress();
    gameMode_ = mode;
}

void WindowInput::cancelGamePress() {
    gamePress_.reset();
    gestureChanged_.notify_one();
}

// 旧版 SDL 在后台收到移入后可能用本地指针重新计算离开位置。若此时左键已按下，
// 列表会把这次偏移当作拖动。点选时按同一客户区坐标连续投递定位、按下、抬起，
// 中间不再插入带 MK_LBUTTON 的移动。超过阈值的拖动和长按则只补发起点，继续正常捕获。
bool WindowInput::commitGamePress(bool tap) {
    const auto press = *gamePress_;
    cancelGamePress();
    HWND game = target_->gameInput();
    RECT area{};
    if (!interactive(game) || !target_->inputGameArea(area) || !EqualRect(&area, &press.area)) return false;
    const LPARAM position = MAKELPARAM(press.client.x, press.client.y);
    const UINT down = clickMessage(game, WM_LBUTTONDOWN, MK_LBUTTON, press.client);
    if (!target_->contains(game) || !PostMessageW(game, WM_MOUSEMOVE, press.modifiers, position) ||
        !PostMessageW(game, down, press.modifiers | MK_LBUTTON, position)) return false;
    if (tap && gameMode_ == GameMode::List) {
        // 旧 SDL 以最近一次移动的位置解释按钮，并会在移动时同步按钮状态。两个空消息
        // 给逐条取消息的事件循环留下采样机会，不休眠、不重复按键，也不保证跨越游戏帧。
        // 最后在原位以松开状态定位，避免另一次带左键的移动被列表当作拖动。
        PostMessageW(game, WM_NULL, 0, 0);
        PostMessageW(game, WM_NULL, 0, 0);
        PostMessageW(game, WM_MOUSEMOVE, press.modifiers, position);
    }
    const bool released = tap && PostMessageW(game, WM_LBUTTONUP, press.modifiers, position);
    focused_ = game;
    needClick_ = false;
    lastGamePoint_ = position;
    if (!released) {
        buttons_ |= MK_LBUTTON;
        drag_ = game;
    }
    return !tap || released;
}

// 返回 true 表示本条输入已消费。游戏层移动、失效或断开时丢弃候选，不能转投工作台。
bool WindowInput::handlePendingGamePress(DWORD flags, POINT screen) {
    const bool up = (flags & MOUSEEVENTF_LEFTUP) != 0;
    if (up && !(flags & MOUSEEVENTF_MOVE)) {
        cancelGamePress();
        return true;
    }
    const auto& press = *gamePress_;
    POINT client = screen;
    if (!ScreenToClient(target_->gameInput(), &client)) {
        cancelGamePress();
        return true;
    }
    // 容忍触摸和鼠标的轻微抖动，按下时的行才是要选择的行。
    const int slop = gameMode_ == GameMode::List ? 12 : 5;
    const bool move = (flags & ~(MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK)) == MOUSEEVENTF_MOVE;
    if ((up || move) && PtInRect(&press.area, screen) && std::abs(client.x - press.client.x) <= slop &&
        std::abs(client.y - press.client.y) <= slop) {
        if (!up) return true;
        // 若投递抬起时队列已满，保留原始捕获供正常释放路径再尝试一次。
        return commitGamePress(true) || !(buttons_ & MK_LBUTTON);
    }
    return !commitGamePress(false);
}

void WindowInput::receive(void* context, UINT count, const INPUT* events) {
    auto& self = *static_cast<WindowInput*>(context);
    std::lock_guard lock(self.gestureMutex_);
    self.syncClient();
    for (UINT i = 0; i < count; ++i) {
        if (events[i].type == INPUT_MOUSE) self.mouse(events[i].mi);
        if (events[i].type == INPUT_KEYBOARD) self.keyboard(events[i].ki);
    }
}

// 被模态对话框禁用或隐藏的控件不能接受新操作。已按下的键和按钮仍需向原目标释放。
bool WindowInput::interactive(HWND dest) const {
    if (!target_->contains(dest) || IsIconic(target_->handle()) || !IsWindowVisible(dest)) return false;
    if (dest == target_->gameInput()) {
        RECT area{};
        return target_->inputGameArea(area) && !IsRectEmpty(&area) && IsWindowEnabled(dest) &&
               IsWindowEnabled(target_->gameLayer()) && IsWindowEnabled(target_->handle());
    }
    for (int depth = 0; dest && depth < 32; ++depth) {
        if (!IsWindowEnabled(dest)) return false;
        if (dest == target_->handle()) return true;
        dest = GetParent(dest);
    }
    return false;
}

bool WindowInput::post(HWND dest, UINT message, WPARAM w, LPARAM l) const {
    return target_->contains(dest) && PostMessageW(dest, message, w, l);
}

// 只在指定窗口子树内命中测试。桌面上的遮挡窗口、标题栏及其他进程的控件不是可操作区域。
HWND WindowInput::hit(POINT screen) const {
    // 托管游戏实际是另一个顶层窗口。只把合成区域内的操作送往本机批准的 SDL 窗口，
    // 其他位置仍由工作台原有的命中测试处理；未出首帧时不点击下方工作台。
    if (target_->gameInput()) {
        RECT area{};
        if (!target_->inputGameArea(area)) return nullptr;
        if (PtInRect(&area, screen)) return target_->gameInput();
    }
    HWND parent = target_->handle();
    for (int depth = 0; depth < 32; ++depth) {
        POINT client = screen;
        RECT bounds{};
        if (!ScreenToClient(parent, &client) || !GetClientRect(parent, &bounds) || !PtInRect(&bounds, client)) return nullptr;
        HWND child = ChildWindowFromPointEx(parent, client, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (child == parent) return parent;
        // 输入命中禁用的嵌入式渲染层时，由已授权的同进程父容器接收；不能直接向
        // 其他进程发送消息。后续鼠标坐标按父容器客户区换算，按键也跟随这次点击。
        if (!target_->contains(child)) return target_->embeddedSurface(parent, child) ? parent : nullptr;
        parent = child;
    }
    return nullptr;
}

HWND WindowInput::keyboardTarget() const {
    // 子控件销毁后不把原本给它的按键改投其他窗口，等待下一次明确点击。
    if (needClick_) return nullptr;
    if (focused_) return target_->contains(focused_) ? focused_ : nullptr;
    GUITHREADINFO gi{sizeof(gi)};
    const DWORD thread = GetWindowThreadProcessId(target_->handle(), nullptr);
    if (thread && GetGUIThreadInfo(thread, &gi) && target_->contains(gi.hwndFocus)) return gi.hwndFocus;
    return target_->handle();
}

void WindowInput::keyboard(const KEYBDINPUT& key) {
    const bool up = (key.dwFlags & KEYEVENTF_KEYUP) != 0;
    if (!up && gamePress_ && !commitGamePress(false)) return;
    if (key.dwFlags & KEYEVENTF_UNICODE) {
        if (up) return;
        HWND dest = keyboardTarget();
        if (interactive(dest)) post(dest, WM_CHAR, key.wScan, 1);
        return;
    }
    const bool extended = (key.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0;
    const UINT vk = key.wVk ? key.wVk : MapVirtualKeyW(key.wScan | (extended ? 0xe000 : 0), MAPVK_VSC_TO_VK);
    if (!vk || vk > 255 || key.wScan > 127 || vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS || vk == VK_MENU) return;
    const UINT slot = key.wVk ? 256 + vk : key.wScan | (extended ? 0x80u : 0u);
    if (ignoreRepeat_[slot]) {
        if (up) ignoreRepeat_[slot] = false;
        return;
    }
    HWND& held = held_[slot];
    if (up && !held) return;
    HWND dest = held ? held : keyboardTarget();
    if (!up && !interactive(dest)) return;
    const LPARAM bits = 1 | (LPARAM(key.wScan) << 16) | (extended ? 1 << 24 : 0) |
                        (held ? 1 << 30 : 0) | (up ? 0x80000000u : 0);
    const bool sent = post(dest, up ? WM_KEYUP : WM_KEYDOWN, vk, bits);
    if (up || sent) held = up ? nullptr : dest;
}

// 仅模拟注册了 CS_DBLCLKS 的控件所期望的第二次按下，不改变全局双击设置。
UINT WindowInput::clickMessage(HWND dest, UINT down, WORD mask, POINT point) {
    const ULONGLONG now = GetTickCount64();
    const bool paired = lastClick_.window == dest && lastClick_.button == mask &&
        now - lastClick_.time <= GetDoubleClickTime() &&
        std::abs(point.x - lastClick_.position.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
        std::abs(point.y - lastClick_.position.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2 &&
        (GetClassLongPtrW(dest, GCL_STYLE) & CS_DBLCLKS);
    if (!paired) {
        lastClick_ = {dest, mask, point, now};
        return down;
    }
    lastClick_ = {};
    switch (down) {
    case WM_LBUTTONDOWN: return WM_LBUTTONDBLCLK;
    case WM_RBUTTONDOWN: return WM_RBUTTONDBLCLK;
    case WM_MBUTTONDOWN: return WM_MBUTTONDBLCLK;
    case WM_XBUTTONDOWN: return WM_XBUTTONDBLCLK;
    default: return down;
    }
}

void WindowInput::mouse(const MOUSEINPUT& event) {
    const DWORD flags = event.dwFlags;
    if (flags & MOUSEEVENTF_MOVE) point_ = {event.dx, event.dy};
    RECT frame{};
    const bool visible = target_->frame(frame);
    POINT screen{frame.left + MulDiv(point_.x, frame.right - frame.left - 1, 65535),
                 frame.top + MulDiv(point_.y, frame.bottom - frame.top - 1, 65535)};
    if (gamePress_ && handlePendingGamePress(flags, screen)) return;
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
    // 触屏端可能把按下、抬起合并在一个网络批次。给前一次跟踪产生的离开通知留出
    // 最多 2 毫秒的处理间隔，然后重新校验目标。正常点击、断线释放及游戏输入不等待。
    if (up && (flags & MOUSEEVENTF_MOVE) && winit_ && dest == target_->handle()) {
        const auto earliest = lastWorkbenchPress_ + std::chrono::milliseconds(2);
        if (std::chrono::steady_clock::now() < earliest) std::this_thread::sleep_until(earliest);
    }
    if (!up && (!visible || !interactive(dest))) return;
    if (up && !target_->contains(dest)) return;
    // 只读取该会话的左右 Ctrl 和 Shift 扫描码，不借用本机键盘的实时状态。
    const bool control = held_[0x1d] || held_[0x9d];
    const bool shift = held_[0x2a] || held_[0x36];
    WORD state = buttons_ | (up ? 0 : mask) | (control ? MK_CONTROL : 0) | (shift ? MK_SHIFT : 0);
    // 只有滚轮消息要求屏幕坐标，其余鼠标消息使用命中控件客户区坐标。
    POINT client = screen;
    if (msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL && !ScreenToClient(dest, &client)) return;
    if (gameMode_ != GameMode::Direct && msg == WM_LBUTTONDOWN && !buttons_ && dest == target_->gameInput()) {
        RECT area{};
        if (!target_->inputGameArea(area) || !PtInRect(&area, screen)) return;
        gamePress_ = GamePress{client, area, WORD(state & ~MK_LBUTTON),
                               std::chrono::steady_clock::now() + std::chrono::milliseconds(500)};
        gestureChanged_.notify_one();
        return;
    }
    if (mask && !up) msg = clickMessage(dest, msg, mask, client);
    const LPARAM location = MAKELPARAM(client.x, client.y);
    // 目标已隐藏或被对话框禁用时，仍应允许原按键抬起，但不能继续发送移动。
    const bool moveBeforeButton = mask && (flags & MOUSEEVENTF_MOVE) && (!up || (visible && interactive(dest)));
    bool flushBatch = false;
    if (moveBeforeButton) {
        // Winit 过滤相同位置的移动；本地光标在别处时，离开通知又会清掉界面的悬停位置。
        // 仅对主客户区先补一个相邻像素的移动，再回到按钮精确位置。游戏和普通控件
        // 仍只收到一次真实移动。连发期间不重复执行窗口树查询，不改变系统指针及焦点。
        RECT bounds{};
        flushBatch = winit_ && dest == target_->handle() && GetClientRect(dest, &bounds) &&
                     bounds.right > 1 && PtInRect(&bounds, client);
        const WORD before = up ? state | mask : state & ~mask;
        if (!target_->contains(dest)) return;
        if (flushBatch) {
            // 先结束上一次悬停的消息批次，避免它的离开通知与本次按键混在一起。
            PostMessageW(dest, WM_PAINT, 0, 0);
            const LONG adjacent = client.x > 0 ? client.x - 1 : 1;
            PostMessageW(dest, WM_MOUSEMOVE, before, MAKELPARAM(adjacent, client.y));
        }
        if (!PostMessageW(dest, WM_MOUSEMOVE, before, location) && !up) return;
    } else if (!target_->contains(dest)) return;
    if (!PostMessageW(dest, msg, MAKEWPARAM(state, event.mouseData), location)) return;
    // Iced 在一批消息结束时才用最后的指针位置判断按钮命中。后台窗口会收到异步
    // WM_MOUSELEAVE，若它与按钮同批处理，按下和抬起都会被丢弃。紧跟一个重绘消息
    // 让 Winit 提交当前批次，不重发点击、不改变窗口几何，也不等待对方 UI 线程。
    if (flushBatch) {
        PostMessageW(dest, WM_PAINT, 0, 0);
        if (!up) lastWorkbenchPress_ = std::chrono::steady_clock::now();
    }
    if (dest == target_->gameInput() && msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL) lastGamePoint_ = location;
    if (mask && !up) {
        needClick_ = false;
        buttons_ |= mask;
        focused_ = drag_ = dest;
    }
}
}
