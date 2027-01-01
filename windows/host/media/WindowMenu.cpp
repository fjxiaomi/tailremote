#include "WindowMenu.h"
#include <algorithm>
#include <dwmapi.h>
#include <string_view>

namespace tv {
// 识别范围只限于这次远程右击新产生的菜单，排除之前已经显示的同类工具窗。
std::vector<HWND> WindowMenu::visiblePopups(HWND source) {
    std::vector<HWND> result;
    const DWORD thread = GetWindowThreadProcessId(source, nullptr);
    if (thread) EnumThreadWindows(thread, [](HWND h, LPARAM context) -> BOOL {
        if (IsWindowVisible(h) && (GetWindowLongPtrW(h, GWL_STYLE) & WS_POPUP))
            reinterpret_cast<std::vector<HWND>*>(context)->push_back(h);
        return TRUE;
    }, LPARAM(&result));
    return result;
}

void WindowTarget::requestMenu(HWND source, POINT client, std::vector<HWND> existing) {
    RECT frameNow{};
    if (!contains(source) || !frame(frameNow) || !ClientToScreen(source, &client) || !PtInRect(&frameNow, client)) return;
    std::lock_guard lock(layoutMutex_);
    menuRequest_ = {source, client, GetTickCount64() + 1800, std::move(existing)};
}

WindowTarget::MenuRequest WindowTarget::menuRequest() const {
    std::lock_guard lock(layoutMutex_);
    return GetTickCount64() <= menuRequest_.until ? menuRequest_ : MenuRequest{};
}

void WindowTarget::publishMenu(std::shared_ptr<const WindowMenu> menu) {
    std::lock_guard lock(layoutMutex_);
    if (menu && menu->request.until == menuRequest_.until) menuRequest_ = {};
    menu_.swap(menu);
}

std::shared_ptr<const WindowMenu> WindowTarget::menu() const {
    std::lock_guard lock(layoutMutex_);
    return menu_;
}

namespace {
// 系统菜单没有常规所有者，必须向目标 UI 线程核对活动菜单的真正所有者。
// Chromium 等框架则要求无标题栏的菜单窗口确实归属于这一次共享的主窗口。
bool matches(const WindowTarget& target, const WindowTarget::MenuRequest& request, HWND hwnd, bool& native) {
    DWORD sourcePid{}, pid{};
    const DWORD tid = GetWindowThreadProcessId(request.source, &sourcePid);
    if (!tid || GetWindowThreadProcessId(hwnd, &pid) != tid || sourcePid != pid ||
        hwnd == target.handle() || hwnd == request.source || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (!(style & WS_POPUP) || (style & (WS_CHILD | WS_THICKFRAME | WS_DLGFRAME | WS_SYSMENU))) return false;
    wchar_t name[128]{};
    if (!GetClassNameW(hwnd, name, ARRAYSIZE(name))) return false;
    const std::wstring_view cls(name);
    native = cls == L"#32768";
    const HWND root = request.source == target.gameInput() ? request.source : target.handle();
    const auto belongs = [&](HWND owner) {
        return owner && (owner == root || (root != target.gameInput() && IsChild(root, owner))) && target.contains(owner);
    };
    if (native) {
        GUITHREADINFO info{sizeof(info)};
        if (!GetGUIThreadInfo(tid, &info) || !(info.flags & GUI_INMENUMODE) || !belongs(info.hwndMenuOwner)) return false;
    } else {
        const auto ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        const bool menuClass = cls.starts_with(L"Chrome_WidgetWin_") || cls.starts_with(L"WindowsForms10.") ||
            (cls.starts_with(L"Qt") && cls.find(L"Popup") != cls.npos) || cls.starts_with(L"HwndWrapper[");
        if (!menuClass || !(ex & WS_EX_TOOLWINDOW) || (ex & WS_EX_APPWINDOW) || !belongs(GetWindow(hwnd, GW_OWNER))) return false;
        // 不采集同属主窗口的其他工具面板；无边框菜单应在右击点附近弹出。
        RECT box{};
        if (!GetWindowRect(hwnd, &box)) return false;
        const int margin = MulDiv(48, GetDpiForWindow(hwnd), 96);
        InflateRect(&box, margin, margin);
        if (!PtInRect(&box, request.anchor)) {
            // Chromium 有时按宿主指针而非消息位置放置菜单；仅放行确实持有捕获的同属菜单。
            GUITHREADINFO info{sizeof(info)};
            if (!cls.starts_with(L"Chrome_WidgetWin_") || !GetGUIThreadInfo(tid, &info) || info.hwndCapture != hwnd) return false;
        }
    }
    DWORD cloaked{};
    return target.contains(request.source) && IsWindowVisible(request.source) &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && !cloaked;
}
} // namespace

std::shared_ptr<WindowMenu> WindowMenu::find(const WindowTarget& target) {
    const auto request = target.menuRequest();
    RECT base{};
    if (!request.source || GetTickCount64() > request.until || !target.contains(request.source) || !target.frame(base)) return {};
    struct Search {
        const WindowTarget& target;
        const WindowTarget::MenuRequest& request;
        HWND found{};
    } search{target, request};
    // 只枚举右击接收者自己的线程，不扫描桌面像素或以进程名扩大共享范围。
    const DWORD thread = GetWindowThreadProcessId(request.source, nullptr);
    if (!thread) return {};
    EnumThreadWindows(thread, [](HWND hwnd, LPARAM param) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(param);
        bool native{};
        if (std::find(s.request.existing.begin(), s.request.existing.end(), hwnd) != s.request.existing.end() ||
            !matches(s.target, s.request, hwnd, native)) return TRUE;
        s.found = hwnd;
        return FALSE;
    }, LPARAM(&search));
    if (!search.found) return {};
    auto m = std::make_shared<WindowMenu>();
    m->popup = WindowTarget::bind(search.found);
    m->request = request;
    if (!m->popup || !m->popup->frame(m->actual) || !matches(target, request, search.found, m->native)) return {};
    const LONG width = std::min(base.right-base.left, m->actual.right-m->actual.left);
    const LONG height = std::min(base.bottom-base.top, m->actual.bottom-m->actual.top);
    // 在主画面边缘弹出时整体平移，超大菜单仅保留能放入画面的部分。命中时做相反的变换。
    RECT nearby = m->actual;
    const int margin = MulDiv(48, GetDpiForWindow(search.found), 96);
    InflateRect(&nearby, margin, margin);
    const bool anchored = PtInRect(&nearby, request.anchor);
    const LONG left = std::clamp(anchored ? m->actual.left : request.anchor.x, base.left, base.right-width) - base.left;
    const LONG top = std::clamp(anchored ? m->actual.top : request.anchor.y, base.top, base.bottom-height) - base.top;
    m->shown = {left, top, left+width, top+height};
    return m;
}

bool WindowMenu::valid(const WindowTarget& target) const {
    RECT live{}, root{};
    bool systemMenu{};
    if (!target.frame(root) || shown.right > root.right-root.left || shown.bottom > root.bottom-root.top ||
        !popup->frame(live) || !EqualRect(&live, &actual)) return false;
    return matches(target, request, popup->handle(), systemMenu) && systemMenu == native;
}

void WindowMenu::dismiss(const WindowTarget& target) const {
    if (!valid(target)) return;
    PostMessageW(popup->handle(), WM_KEYDOWN, VK_ESCAPE, 1);
    if (!native && valid(target)) PostMessageW(popup->handle(), WM_KEYUP, VK_ESCAPE, 0xc0000001u);
}

void WindowMenu::hover(const WindowTarget& target, POINT point) const {
    if (native || !PtInRect(&shown, point) || !valid(target)) return;
    POINT local{actual.left + point.x - shown.left, actual.top + point.y - shown.top};
    if (ScreenToClient(popup->handle(), &local))
        PostMessageW(popup->handle(), WM_MOUSEMOVE, 0, MAKELPARAM(local.x, local.y));
}

void WindowMenu::select(const WindowTarget& target, POINT point) const {
    if (!PtInRect(&shown, point) || !valid(target)) return;
    POINT local{actual.left + point.x - shown.left, actual.top + point.y - shown.top};
    if (native) return selectNative(target, local);
    HWND hwnd = popup->handle();
    RECT bounds{};
    if (!ScreenToClient(hwnd, &local) || !GetClientRect(hwnd, &bounds) || !PtInRect(&bounds, local)) return;
    const LPARAM pos = MAKELPARAM(local.x, local.y);
    if (PostMessageW(hwnd, WM_MOUSEMOVE, 0, pos) && PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, pos))
        PostMessageW(hwnd, WM_LBUTTONUP, 0, pos);
}

void WindowMenu::selectNative(const WindowTarget& target, POINT screen) const {
    const HWND hwnd = popup->handle();
    DWORD_PTR result{};
    if (!SendMessageTimeoutW(hwnd, MN_GETHMENU, 0, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG, 30, &result)) return;
    const auto menu = reinterpret_cast<HMENU>(result);
    const int count = GetMenuItemCount(menu);
    if (count < 1 || count > 128) return;
    int wanted = -1;
    for (int i = 0; i < count; ++i) {
        RECT item{};
        if (!GetMenuItemRect(nullptr, menu, UINT(i), &item) || !PtInRect(&item, screen)) continue;
        const UINT state = GetMenuState(menu, i, MF_BYPOSITION);
        if (state == UINT(-1) || (state & (MF_DISABLED | MF_GRAYED | MF_SEPARATOR))) return;
        wanted = i;
        break;
    }
    if (wanted < 0) return;
    const auto highlighted = [&] {
        for (int i = 0; i < count; ++i) {
            const UINT state = GetMenuState(menu, i, MF_BYPOSITION);
            if (state != UINT(-1) && (state & MF_HILITE)) return i;
        }
        return -1;
    };
    // 菜单由独立的模态循环取消息。每次只向这扇已核验的菜单投一个方向键，
    // 等高亮变化后再继续；超时、菜单重建或位置不符时绝不发送确认键。
    const auto deadline = GetTickCount64() + 100;
    for (int steps = 0; steps <= count && valid(target); ++steps) {
        const int current = highlighted();
        if (current == wanted) {
            RECT item{};
            if (GetMenuItemRect(nullptr, menu, UINT(wanted), &item) && PtInRect(&item, screen) && valid(target))
                PostMessageW(hwnd, WM_KEYDOWN, VK_RETURN, 1);
            return;
        }
        if (GetTickCount64() >= deadline || !PostMessageW(hwnd, WM_KEYDOWN, VK_DOWN, 1)) return;
        while (GetTickCount64() < deadline && highlighted() == current) Sleep(1);
    }
}
} // namespace tv
