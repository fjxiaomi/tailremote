#include "WindowTarget.h"
#include "DesktopSync.h"
#include "../recovery/CurtainLayer.h"
#include <dwmapi.h>
#include <objbase.h>

namespace tv {
namespace {
// 仅读取进程的提升状态，不改变权限，也不把受保护进程一概判为可通过管理员模式共享。
bool queryElevation(HANDLE process, bool& elevated) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION info{};
    DWORD bytes = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &info, sizeof(info), &bytes) != FALSE;
    CloseHandle(token);
    if (ok) elevated = info.TokenIsElevated != 0;
    return ok;
}

WindowTarget::BindError accessError(DWORD pid, DWORD reason) {
    using Error = WindowTarget::BindError;
    if (reason != ERROR_ACCESS_DENIED) return Error::Unavailable;
    bool elevated = false;
    if (!queryElevation(GetCurrentProcess(), elevated) || elevated) return Error::AccessDenied;
    HANDLE target = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!target) return Error::AccessDenied;
    const bool higher = queryElevation(target, elevated) && elevated;
    CloseHandle(target);
    return higher ? Error::NeedsAdministrator : Error::AccessDenied;
}
}

std::shared_ptr<WindowTarget> WindowTarget::bind(HWND window, BindError* error) {
    return pin(window, nullptr, error);
}

std::shared_ptr<WindowTarget> WindowTarget::bindForShare(HWND window, BindError* error) {
    return pin(window, nullptr, error, nullptr, true);
}

bool WindowTarget::negotiationBounds(RECT& bounds) const {
    if (frame(bounds)) return true;
    if (parent_ || !valid() || !IsWindowVisible(window_) || !IsIconic(window_)) return false;
    WINDOWPLACEMENT placement{sizeof(placement)};
    if (!GetWindowPlacement(window_, &placement) || !valid()) return false;
    bounds = placement.rcNormalPosition;
    const auto w = int64_t(bounds.right) - bounds.left, h = int64_t(bounds.bottom) - bounds.top;
    return w >= 2 && h >= 2 && w <= 16384 && h <= 16384;
}

std::shared_ptr<WindowTarget> WindowTarget::pin(HWND window, HWND parent, BindError* error,
                                                const Identity* existing, bool allowMinimized) {
    if (error) *error = BindError::Unavailable;
    DWORD pid = 0;
    if (!window || localApproval(window) || !GetWindowThreadProcessId(window, &pid) || pid == GetCurrentProcessId() ||
        window == GetDesktopWindow() || window == GetShellWindow() || GetAncestor(window, GA_ROOT) != (parent ? parent : window) ||
        (parent && GetParent(window) != parent) ||
        !IsWindowVisible(window) || (!allowMinimized && IsIconic(window))) return {};
    // 独立监护进程的隐私窗口不是可授权应用；即使有人直接传入 HWND 也不得绑定或采集。
    wchar_t type[128]{};
    if (!GetClassNameW(window, type, ARRAYSIZE(type)) || _wcsicmp(type, recovery::curtainClass) == 0) return {};
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) {
        if (error) *error = accessError(pid, GetLastError());
        return {};
    }
    auto target = std::shared_ptr<WindowTarget>(new WindowTarget(window, pid, process));
    target->parent_ = parent;
    if (existing) {
        // 借用时绝不写回窗口属性。窗口销毁后即使原进程复用了同一 HWND，也必须拒绝。
        if (existing->pid != pid || existing->window != window || existing->marker[ARRAYSIZE(existing->marker)-1]) return {};
        target->marker_ = existing->marker;
        if (!target->marker_.starts_with(L"TailRemote.Window.{") || !target->valid()) return {};
        return target;
    }
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 40)) return {};
    target->marker_ = std::wstring(L"TailRemote.Window.") + name;
    RECT bounds{};
    // 不能用仅校验 PID 的方式绕过窗口标记。拒绝标记时也不能建立可控会话。
    if (!SetPropW(window, target->marker_.c_str(), HANDLE(1))) {
        if (error) *error = accessError(pid, GetLastError());
        return {};
    }
    target->ownsMarker_ = true;
    // 子窗口不支持 DWM 扩展边框查询，子窗口区域在组合授权中与承载窗口客户区核对。
    const bool usable = parent ? target->valid() :
        (allowMinimized ? target->negotiationBounds(bounds) : target->frame(bounds));
    if (!usable) {
        if (error && target->valid() && !IsIconic(window) && IsWindowVisible(window)) *error = BindError::NoFrame;
        return {};
    }
    if (error) *error = BindError::None;
    return target;
}

WindowTarget::Binding WindowTarget::binding() const {
    auto identity = [](const WindowTarget* part) {
        Identity result{};
        if (part) {
            result.window = part->window_;
            result.pid = part->pid_;
            wcscpy_s(result.marker, part->marker_.c_str());
        }
        return result;
    };
    return {identity(this), identity(layer_.get()), identity(game_.get()), follow_};
}

WindowTarget::~WindowTarget() {
    if (ownsMarker_ && GetPropW(window_, marker_.c_str()) == HANDLE(1))
        RemovePropW(window_, marker_.c_str());
    CloseHandle(process_);
}

bool WindowTarget::valid() const {
    DWORD pid = 0;
    return !localApproval(window_) && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT && GetWindowThreadProcessId(window_, &pid) &&
        pid == pid_ && GetAncestor(window_, GA_ROOT) == (parent_ ? parent_ : window_) &&
        (!parent_ || GetParent(window_) == parent_) && GetPropW(window_, marker_.c_str()) == HANDLE(1) &&
        (!layer_ || (layer_->valid() && game_ && game_->valid()));
}

bool WindowTarget::contains(HWND child) const {
    // 跨进程仅放行本机确认的那个游戏输入窗口，不包括其兄弟窗口、弹窗或其他进程。
    if (game_ && child == game_->handle()) return valid();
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
    if (hostsGames()) return true;
    struct Search { const WindowTarget* target; bool found; } search{this, false};
    if (valid()) EnumChildWindows(window_, [](HWND child, LPARAM data) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(data);
        if (IsWindowEnabled(child)) return TRUE;
        s.found = s.target->embeddedSurface(GetParent(child), child);
        return !s.found;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

bool WindowTarget::usesWinit() const {
    wchar_t name[64]{};
    if (!valid() || !GetClassNameW(window_, name, ARRAYSIZE(name)) || wcscmp(name, L"Window Class")) return false;
    // 主类名过于通用，必须同时确认同一 UI 线程拥有 Winit 的事件窗口。
    const auto thread = GetWindowThreadProcessId(window_, nullptr);
    bool found = false;
    if (thread) EnumThreadWindows(thread, [](HWND hwnd, LPARAM data) -> BOOL {
        wchar_t cls[64]{};
        if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) || wcscmp(cls, L"Winit Thread Event Target")) return TRUE;
        *reinterpret_cast<bool*>(data) = true;
        return FALSE;
    }, LPARAM(&found));
    return found;
}

bool WindowTarget::visualBounds(HWND window, RECT& bounds) {
    if (!window || !IsWindowVisible(window) || IsIconic(window)) return false;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) &&
        bounds.right - bounds.left >= 2 && bounds.bottom - bounds.top >= 2) return true;
    // 断开 RDP 后 DWM 可能不再提供扩展边框。离屏绘制和命中测试须同时使用原窗口外框，
    // 不能在正常桌面上将含透明边缘的外框误用作 WGC 尺寸。
    return currentProcessSessionState().connection == WTSDisconnected && GetWindowRect(window, &bounds) &&
           bounds.right - bounds.left >= 2 && bounds.bottom - bounds.top >= 2;
}

bool WindowTarget::frame(RECT& bounds) const {
    return valid() && visualBounds(window_, bounds);
}
}
