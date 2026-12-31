#include "WindowTarget.h"
#include <dwmapi.h>
#include <tlhelp32.h>

namespace tv {
namespace {
// 工作台把游戏嵌到另一个进程的无边框顶层窗口里。只接受同一工作台直接启动的
// 辅助进程和游戏；不按窗口标题、屏幕重叠或进程名称单独推断授权关系。
bool relatedProcesses(DWORD root, DWORD helper, DWORD game) {
    if (!root || !helper || !game || root == helper || game == helper || game == root) return false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{sizeof(entry)};
    bool foundHelper = false, foundGame = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ParentProcessID != root) continue;
        if (entry.th32ProcessID == helper) foundHelper = true;
        if (entry.th32ProcessID == game) foundGame = true;
    }
    CloseHandle(snapshot);
    if (!foundHelper || !foundGame) return false;
    auto image = [](DWORD pid, FILETIME& created) {
        std::wstring path(32768, L'\0');
        DWORD n = DWORD(path.size());
        FILETIME exit{}, kernel{}, user{};
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) return std::wstring{};
        bool ok = QueryFullProcessImageNameW(proc, 0, path.data(), &n) && GetProcessTimes(proc, &created, &exit, &kernel, &user);
        CloseHandle(proc);
        path.resize(ok ? n : 0);
        return path;
    };
    FILETIME start{}, helperStart{}, gameStart{};
    const auto mainImage = image(root, start);
    const auto hostImage = image(helper, helperStart);
    return !mainImage.empty() && _wcsicmp(mainImage.c_str(), hostImage.c_str()) == 0 &&
           !image(game, gameStart).empty() && CompareFileTime(&start, &helperStart) <= 0 &&
           CompareFileTime(&start, &gameStart) <= 0;
}

bool classIs(HWND hwnd, const wchar_t* expected) {
    wchar_t name[128]{};
    return GetClassNameW(hwnd, name, ARRAYSIZE(name)) && _wcsicmp(name, expected) == 0;
}

// 辅助窗口必须完全落在工作台内，且游戏独占它的可见区域。脱离、替换或隐藏时不再合成。
bool placement(HWND host, HWND canvas, const RECT& root, RECT& area) {
    if (!IsWindowVisible(host) || IsIconic(host) || !IsWindowVisible(canvas) || GetParent(canvas) != host) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(host, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT child{}, intersection{};
    if (FAILED(DwmGetWindowAttribute(host, DWMWA_EXTENDED_FRAME_BOUNDS, &area, sizeof(area))) ||
        !GetWindowRect(canvas, &child) || !EqualRect(&child, &area) || !IntersectRect(&intersection, &root, &area) ||
        !EqualRect(&intersection, &area)) return false;
    HWND sibling{};
    while ((sibling = FindWindowExW(host, sibling, nullptr, nullptr)))
        if (sibling != canvas && IsWindowVisible(sibling)) return false;
    return true;
}
}

bool WindowTarget::gameFrame(RECT& workbench, RECT& layer) const {
    return game_ && frame(workbench) && placement(gameLayer(), gameInput(), workbench, layer);
}

void WindowTarget::publishGameArea(std::optional<RECT> relative) {
    std::lock_guard lock(layoutMutex_);
    paintedArea_ = relative;
}

bool WindowTarget::inputGameArea(RECT& screen) const {
    RECT root{};
    if (!game_ || !frame(root)) return false;
    if (!placement(gameLayer(), gameInput(), root, screen)) screen = {};
    RECT relative = screen;
    if (!IsRectEmpty(&relative)) OffsetRect(&relative, -root.left, -root.top);
    // 窗口在两个采集周期之间移动或隐藏时，不能把原本指向游戏的点击穿透到工作台。
    std::lock_guard lock(layoutMutex_);
    return paintedArea_ && EqualRect(&*paintedArea_, &relative);
}

std::shared_ptr<WindowTarget> WindowTarget::borrow(const Binding& source) {
    auto root = pin(source.main.window, nullptr, nullptr, &source.main);
    if (!root || (!source.layer.window && !source.game.window)) return root;
    // 启动工作进程时复查整组窗口；切换游戏或改变父子关系后，不能把授权移给新目标。
    if (!classIs(source.layer.window, L"Static") || !classIs(source.game.window, L"SDL_app") ||
        !relatedProcesses(root->pid_, source.layer.pid, source.game.pid)) return {};
    root->layer_ = pin(source.layer.window, nullptr, nullptr, &source.layer);
    root->game_ = pin(source.game.window, source.layer.window, nullptr, &source.game);
    RECT frame{}, area{};
    if (!root->layer_ || !root->game_ || !root->gameFrame(frame, area)) return {};
    return root;
}

std::shared_ptr<WindowTarget> WindowTarget::withHostedGame() const {
    struct Search {
        DWORD root;
        RECT frame;
        HWND host{}, canvas{};
        DWORD hostPid{}, gamePid{};
    } search{pid_};
    if (parent_ || layer_ || !frame(search.frame)) return {};
    // 按当前 Z 序选择最上方的受支持游戏。后续只复用该实例，不追随新出现的窗口。
    EnumWindows([](HWND top, LPARAM data) -> BOOL {
        auto& result = *reinterpret_cast<Search*>(data);
        if (!IsWindowVisible(top) || !classIs(top, L"Static") || !(GetWindowLongPtrW(top, GWL_STYLE) & WS_POPUP) ||
            !(GetWindowLongPtrW(top, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
        HWND child = FindWindowExW(top, nullptr, L"SDL_app", nullptr);
        RECT area{};
        if (!child || !IsWindowEnabled(child) || !placement(top, child, result.frame, area)) return TRUE;
        DWORD helper = 0, game = 0;
        GetWindowThreadProcessId(top, &helper);
        GetWindowThreadProcessId(child, &game);
        if (!relatedProcesses(result.root, helper, game)) return TRUE;
        result.host = top;
        result.canvas = child;
        result.hostPid = helper;
        result.gamePid = game;
        return FALSE;
    }, LPARAM(&search));
    if (!search.host || !valid()) return {};
    auto result = bind(window_);
    if (!result || result->pid_ != pid_) return {};
    result->layer_ = bind(search.host);
    result->game_ = pin(search.canvas, search.host, nullptr);
    RECT frameNow{}, gameNow{};
    if (!result->layer_ || !result->game_ || result->layer_->pid_ != search.hostPid ||
        result->game_->pid_ != search.gamePid || !valid() || !result->gameFrame(frameNow, gameNow)) return {};
    return result;
}
}
