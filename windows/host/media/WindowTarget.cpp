#include "WindowTarget.h"
#include <dwmapi.h>
#include <objbase.h>

namespace tv {
std::shared_ptr<WindowTarget> WindowTarget::bind(HWND window) {
    DWORD pid = 0;
    if (!window || !GetWindowThreadProcessId(window, &pid) || pid == GetCurrentProcessId() ||
        window == GetDesktopWindow() || window == GetShellWindow() || GetAncestor(window, GA_ROOT) != window ||
        !IsWindowVisible(window) || IsIconic(window)) return {};
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return {};
    auto target = std::shared_ptr<WindowTarget>(new WindowTarget(window, pid, process));
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 40)) return {};
    target->marker_ = std::wstring(L"TailRemote.Window.") + name;
    RECT bounds{};
    if (!SetPropW(window, target->marker_.c_str(), HANDLE(1)) || !target->frame(bounds)) return {};
    return target;
}

WindowTarget::~WindowTarget() {
    if (!marker_.empty() && GetPropW(window_, marker_.c_str()) == HANDLE(1))
        RemovePropW(window_, marker_.c_str());
    CloseHandle(process_);
}

bool WindowTarget::valid() const {
    DWORD pid = 0;
    return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT && GetWindowThreadProcessId(window_, &pid) &&
        pid == pid_ && GetAncestor(window_, GA_ROOT) == window_ && GetPropW(window_, marker_.c_str()) == HANDLE(1);
}

bool WindowTarget::contains(HWND child) const {
    DWORD pid = 0;
    return child && valid() && GetWindowThreadProcessId(child, &pid) && pid == pid_ &&
        (child == window_ || IsChild(window_, child));
}

bool WindowTarget::embeddedSurface(HWND host, HWND surface) const {
    DWORD pid = 0;
    if (host == window_ || !contains(host) || !surface || GetParent(surface) != host ||
        !GetWindowThreadProcessId(surface, &pid) || pid == pid_ || IsWindowEnabled(surface) ||
        !IsWindowVisible(surface) || !(GetWindowLongPtrW(surface, GWL_STYLE) & WS_CHILD)) return false;
    // 模拟器经常将一个禁用的跨进程渲染窗口完整铺在输入容器上。只识别覆盖整个
    // 客户区的表面，普通禁用按钮、局部控件和可交互的跨进程窗口仍然不允许穿透。
    RECT client{}, child{};
    if (!GetClientRect(host, &client) || IsRectEmpty(&client) || !GetWindowRect(surface, &child)) return false;
    POINT origin{};
    if (!ClientToScreen(host, &origin)) return false;
    OffsetRect(&client, origin.x, origin.y);
    return EqualRect(&client, &child);
}

bool WindowTarget::hasEmbeddedSurface() const {
    struct Search { const WindowTarget* target; bool found; } search{this, false};
    if (valid()) EnumChildWindows(window_, [](HWND child, LPARAM data) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(data);
        if (IsWindowEnabled(child)) return TRUE;
        s.found = s.target->embeddedSurface(GetParent(child), child);
        return !s.found;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

bool WindowTarget::frame(RECT& bounds) const {
    return valid() && IsWindowVisible(window_) && !IsIconic(window_) &&
        SUCCEEDED(DwmGetWindowAttribute(window_, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) &&
        bounds.right - bounds.left >= 2 && bounds.bottom - bounds.top >= 2;
}
}
