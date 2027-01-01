#include "WindowInput.h"
#include "GamePress.h"
#include "media/WindowMenu.h"
#include <cstdlib>

namespace tv {
WindowInput::WindowInput(std::shared_ptr<WindowTarget> target)
    : owner_(std::move(target)), target_(owner_), stoneAge_(owner_->isStoneAge()), winit_(owner_->usesWinit()) {
    if (owner_->hostsGames() || stoneAge_) holdWorker_ = std::jthread([this](std::stop_token stop) { waitForHold(stop); });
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
    beforeRight_.clear();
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
    stoneAge_ = target_->isStoneAge();
    nextGameHover_ = 0;
}

void WindowInput::setGameMode(GameMode mode) {
    std::lock_guard lock(gestureMutex_);
    if (!owner_->hostsGames() && !stoneAge_) return;
    cancelGamePress();
    gameMode_ = mode;
    nextGameHover_ = 0;
}

void WindowInput::cancelGamePress() {
    gamePress_.reset();
    gestureChanged_.notify_one();
}

HWND WindowInput::gestureWindow() const {
    if (target_->gameInput()) return target_->gameInput();
    return stoneAge_ ? target_->handle() : nullptr;
}

// 托管窗口必须与已合成的游戏层一致。独立窗口只取客户区，标题栏和窗口边框不属于游戏。
bool WindowInput::gestureArea(RECT& screen) const {
    if (target_->gameInput()) return target_->inputGameArea(screen);
    POINT origin{};
    const HWND game = gestureWindow();
    if (!game || !GetClientRect(game, &screen) || !ClientToScreen(game, &origin)) return false;
    OffsetRect(&screen, origin.x, origin.y);
    return !IsRectEmpty(&screen);
}

// 从实际投递的客户区点反算到共享画面。回执只表示窗口消息入队，不代表游戏业务已处理。
void WindowInput::rememberGamePoint(POINT client) {
    RECT root{}, area{};
    if (!target_->frame(root) || !gestureArea(area) || !ClientToScreen(gestureWindow(), &client) ||
        !PtInRect(&area, client)) return;
    // 九州按完整画幅取像素，回显该像素中心；其他游戏保留首末像素对齐的原有坐标约定。
    const auto normalized = [this](LONG pixel, LONG extent) {
        return stoneAge_ ? MulDiv(2 * pixel + 1, 65535, 2 * extent) : MulDiv(pixel, 65535, extent - 1);
    };
    gamePoint_ = POINT{normalized(client.x - root.left, root.right - root.left),
                       normalized(client.y - root.top, root.bottom - root.top)};
}

std::optional<POINT> WindowInput::takeGamePoint() {
    std::lock_guard lock(gestureMutex_);
    const auto point = gamePoint_;
    gamePoint_.reset();
    return point;
}

// 保持消息批次紧凑，避免在两个按键边沿之间等待客户端线程或再次遍历窗口树。
bool WindowInput::commitGamePress(bool tap) {
    const auto press = *gamePress_;
    cancelGamePress();
    const HWND game = gestureWindow();
    RECT area{};
    if (!interactive(game) || !gestureArea(area) || !EqualRect(&area, &press.area)) return false;
    const LPARAM position = MAKELPARAM(press.client.x, press.client.y);
    const bool right = press.button == MK_RBUTTON;
    const UINT down = clickMessage(game, right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN, press.button, press.client);
    const auto kind = stoneAge_ ? (tap ? GamePressKind::FrameTap : GamePressKind::FrameHold)
                                : (tap ? GamePressKind::Tap : GamePressKind::Hold);
    if (!target_->contains(game)) return false;
    const auto result = postGamePress(game, down, press.button, press.modifiers, press.client, kind);
    if (result == GamePressResult::Failed) return false;
    const bool released = result == GamePressResult::Released;
    focused_ = game;
    needClick_ = false;
    lastGamePoint_ = position;
    if (released) {
        rememberGamePoint(press.client);
        if (right) target_->requestMenu(game, press.client, std::move(beforeRight_));
    } else {
        buttons_ |= press.button;
        drag_ = game;
    }
    return !tap || released;
}

// 返回 true 表示本条输入已消费。游戏层移动、失效或断开时丢弃候选，不能转投工作台。
bool WindowInput::handlePendingGamePress(DWORD flags, POINT screen) {
    const WORD button = gamePress_->button;
    const bool up = (flags & (button == MK_RBUTTON ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP)) != 0;
    if (up && !(flags & MOUSEEVENTF_MOVE)) {
        cancelGamePress();
        return true;
    }
    const auto& press = *gamePress_;
    POINT client = screen;
    if (!ScreenToClient(gestureWindow(), &client)) {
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
        return commitGamePress(true) || !(buttons_ & button);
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

// 菜单位于工作台和游戏之上。右键开关开启时也能单击菜单选项；点击菜单外只取消，不穿透。
bool WindowInput::menuInput(DWORD flags, POINT relative) {
    auto menu = target_->menu();
    if (pressedMenu_) {
        if (flags & menuRelease_) {
            auto pressed = std::move(pressedMenu_);
            menuRelease_ = 0;
            if (pressed == menu && (flags & MOUSEEVENTF_MOVE)) menu->select(*target_, relative);
        }
        return true;
    }
    if (!menu || drag_ || gamePress_) return false;
    if (!menu->valid(*target_)) return true;
    if (flags & (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTDOWN)) {
        if (PtInRect(&menu->shown, relative)) {
            pressedMenu_ = menu;
            menuRelease_ = flags & MOUSEEVENTF_LEFTDOWN ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_RIGHTUP;
        } else menu->dismiss(*target_);
    } else if (flags & MOUSEEVENTF_MOVE) menu->hover(*target_, relative);
    return true;
}

void WindowInput::mouse(const MOUSEINPUT& event) {
    const DWORD flags = event.dwFlags;
    if (flags & MOUSEEVENTF_MOVE) point_ = {event.dx, event.dy};
    RECT frame{};
    const bool visible = target_->frame(frame);
    POINT screen{frame.left + MulDiv(point_.x, frame.right - frame.left - 1, 65535),
                 frame.top + MulDiv(point_.y, frame.bottom - frame.top - 1, 65535)};
    if (menuInput(flags, {screen.x-frame.left, screen.y-frame.top})) return;
    if (stoneAge_ && visible) {
        // 用整个采集帧还原像素，不能把工作台内的游戏另行拉伸。菜单和工作台其余部分仍走原映射。
        const POINT pixel{frame.left + gamePixel(point_.x, frame.right - frame.left),
                          frame.top + gamePixel(point_.y, frame.bottom - frame.top)};
        RECT area{};
        if (gamePress_ || drag_ == gestureWindow() ||
            (gestureArea(area) && (PtInRect(&area, pixel) || PtInRect(&area, screen)))) screen = pixel;
    }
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
    if (stoneAge_ && dest == gestureWindow() && msg == WM_MOUSEMOVE && !buttons_) {
        // 客户端每轮只取一条移动，后台离开还会再产生一条。限流空闲悬停，避免旧轨迹把点击堵在队尾。
        // 按钮包自带精确位置，不依赖最后一次悬停；直控也只限制空闲移动，拖动、滚轮和按键边沿不丢弃。
        const auto now = GetTickCount64();
        if (now < nextGameHover_) return;
        nextGameHover_ = now + 100;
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
    if (msg == WM_RBUTTONDOWN) beforeRight_ = WindowMenu::visiblePopups(dest);
    const bool gameButton = dest == gestureWindow() && (mask == MK_LBUTTON || mask == MK_RBUTTON);
    if (gameButton && !up && !buttons_) {
        // 在同一帧内核对命中点、当前游戏层和实际客户区。切换或移动途中不使用旧屏幕坐标。
        RECT area{}, live{}, bounds{};
        if (!gestureArea(area) || !target_->frame(live) || !EqualRect(&live, &frame) ||
            !PtInRect(&area, screen) || !GetClientRect(dest, &bounds) || !PtInRect(&bounds, client)) return;
        if (gameMode_ != GameMode::Direct) {
            gamePress_ = GamePress{client, area, mask, WORD(state & ~mask),
                                   std::chrono::steady_clock::now() + std::chrono::milliseconds(500)};
            gestureChanged_.notify_one();
            return;
        }
    }
    if (mask && !up) msg = clickMessage(dest, msg, mask, client);
    const LPARAM location = MAKELPARAM(client.x, client.y);
    // 目标已隐藏或被对话框禁用时，仍应允许原按键抬起，但不能继续发送移动。
    const bool moveBeforeButton = mask && (flags & MOUSEEVENTF_MOVE) && (!up || (visible && interactive(dest)));
    // 直控的按下、跨帧长按和拖动的松手都可能单独到达。仅保护真实游戏按键，
    // 取消操作、断开和切换客户端时补发的释放不带位置，不得为其合成新的移动。
    const bool anchor = stoneAge_ && gameButton && moveBeforeButton && canFrameGamePoint(dest, client);
    bool flushBatch = false;
    if (moveBeforeButton) {
        // Winit 过滤相同位置的移动；本地光标在别处时，离开通知又会清掉界面的悬停位置。
        // 工作台只在按键前补一个相邻像素的移动，与游戏按键后的分帧处理互斥。
        // 连发期间不重复执行窗口树查询，不改变系统指针及焦点。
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
        // 直控与组合按键使用同样的 SDL 定位规则，普通应用仍先移动再切换按键状态。
        if (!PostMessageW(dest, WM_MOUSEMOVE, gameButton ? state : before, location) && !up) return;
    } else if (!target_->contains(dest)) return;
    if (!PostMessageW(dest, msg, MAKEWPARAM(state, event.mouseData), location)) {
        if (gameButton && !up && moveBeforeButton)
            post(dest, mask == MK_LBUTTON ? WM_LBUTTONUP : WM_RBUTTONUP, state & ~mask, location);
        return;
    }
    if (anchor) anchorGameEdge(dest, state, client);
    if (msg == WM_RBUTTONUP && moveBeforeButton) target_->requestMenu(dest, client, std::move(beforeRight_));
    if (gameButton && up && moveBeforeButton) rememberGamePoint(client);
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
