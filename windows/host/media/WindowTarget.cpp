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

bool WindowTarget::frame(RECT& bounds) const {
    return valid() && IsWindowVisible(window_) && !IsIconic(window_) &&
        SUCCEEDED(DwmGetWindowAttribute(window_, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) &&
        bounds.right - bounds.left >= 2 && bounds.bottom - bounds.top >= 2;
}
}
