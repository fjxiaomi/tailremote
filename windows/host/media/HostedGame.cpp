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

// 九州独立承载器在显示时声明这三个属性。属性只用于缩小范围，不能代替进程和窗口身份校验。
bool linked(HWND root, HWND host, HWND canvas) {
    return GetPropW(host, L"Jz.Host") == root && GetPropW(host, L"Jz.Game") == canvas &&
           GetPropW(host, L"Jz.Display") != nullptr;
}

// 辅助窗口必须完全落在工作台内，且游戏独占它的可见区域。脱离、替换或隐藏时不再合成。
bool placement(HWND host, HWND canvas, const RECT& root, RECT& area) {
    if (!IsWindowVisible(host) || IsIconic(host) || !IsWindowVisible(canvas) || GetParent(canvas) != host) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(host, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT child{}, intersection{};
    if (!WindowTarget::visualBounds(host, area) ||
        !GetWindowRect(canvas, &child) || !EqualRect(&child, &area) || !IntersectRect(&intersection, &root, &area) ||
        !EqualRect(&intersection, &area)) return false;
    HWND sibling{};
    while ((sibling = FindWindowExW(host, sibling, nullptr, nullptr)))
        if (sibling != canvas && IsWindowVisible(sibling)) return false;
    return true;
}
}

bool WindowTarget::gameFrame(RECT& workbench, RECT& layer) const {
    return game_ && frame(workbench) && (!linked_ || linked(window_, gameLayer(), gameInput())) &&
           placement(gameLayer(), gameInput(), workbench, layer);
}

void WindowTarget::publishGameArea(std::optional<RECT> relative) {
    std::lock_guard lock(layoutMutex_);
    paintedArea_ = relative;
}

bool WindowTarget::inputGameArea(RECT& screen) const {
    RECT root{};
    if (!game_ || !frame(root)) return false;
    if (linked_ && !linked(window_, gameLayer(), gameInput())) return false;
    if (!placement(gameLayer(), gameInput(), root, screen)) {
        if (linked_) return false;
        screen = {};
    }
    RECT relative = screen;
    if (!IsRectEmpty(&relative)) OffsetRect(&relative, -root.left, -root.top);
    // 窗口在两个采集周期之间移动或隐藏时，不能把原本指向游戏的点击穿透到工作台。
    std::lock_guard lock(layoutMutex_);
    return paintedArea_ && EqualRect(&*paintedArea_, &relative);
}

std::shared_ptr<WindowTarget> WindowTarget::borrow(const Binding& source) {
    auto root = pin(source.main.window, nullptr, nullptr, &source.main, true);
    if (!root) return {};
    if (source.follow) {
        if (source.layer.window || source.game.window || !root->usesWinit()) return {};
        root->follow_ = true;
        return root;
    }
    if (!source.layer.window && !source.game.window) return root;
    // 启动工作进程时复查整组窗口；切换游戏或改变父子关系后，不能把授权移给新目标。
    if (!classIs(source.layer.window, L"Static") || !classIs(source.game.window, L"SDL_app") ||
        !relatedProcesses(root->pid_, source.layer.pid, source.game.pid)) return {};
    root->layer_ = pin(source.layer.window, nullptr, nullptr, &source.layer);
    root->game_ = pin(source.game.window, source.layer.window, nullptr, &source.game);
    RECT frame{}, area{};
    // 最小化期间布局不可用，只借用面板原先固定的实例。还原后必须重新核对布局才可控制游戏。
    if (!root->layer_ || !root->game_ || (!IsIconic(root->handle()) && !root->gameFrame(frame, area))) return {};
    return root;
}

std::shared_ptr<WindowTarget> WindowTarget::withHostedGame() const {
    struct Search {
        DWORD root;
        HWND owner;
        RECT frame;
        HWND host{}, canvas{};
        DWORD hostPid{}, gamePid{};
    } search{pid_, follow_ ? window_ : nullptr};
    if (parent_ || layer_ || !frame(search.frame)) return {};
    // 固定模式保留原有选择逻辑；动态模式只接受工作台明确标为正在显示的客户端。
    EnumWindows([](HWND top, LPARAM data) -> BOOL {
        auto& result = *reinterpret_cast<Search*>(data);
        if (!IsWindowVisible(top) || !classIs(top, L"Static") || !(GetWindowLongPtrW(top, GWL_STYLE) & WS_POPUP) ||
            !(GetWindowLongPtrW(top, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
        HWND child = FindWindowExW(top, nullptr, L"SDL_app", nullptr);
        if (result.owner && !linked(result.owner, top, child)) return TRUE;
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
    result->linked_ = follow_;
    result->layer_ = bind(search.host);
    result->game_ = pin(search.canvas, search.host, nullptr);
    RECT frameNow{}, gameNow{};
    if (!result->layer_ || !result->game_ || result->layer_->pid_ != search.hostPid ||
        result->game_->pid_ != search.gamePid || !valid() || !result->gameFrame(frameNow, gameNow)) return {};
    return result;
}

// 仅用于选择兼容策略。不能凭进程名附加窗口，调用方仍须复核窗口实例。
static bool imageNameIs(DWORD pid, const wchar_t* expected) {
    std::wstring path(32768, L'\0');
    DWORD size = DWORD(path.size());
    // 原窗口句柄只持有进程同步权限，临时查询映像名后立即关闭查询句柄。
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    const bool queried = QueryFullProcessImageNameW(process, 0, path.data(), &size) != FALSE;
    CloseHandle(process);
    if (!queried) return false;
    const auto base = wcsrchr(path.c_str(), L'\\');
    return base && _wcsicmp(base + 1, expected) == 0;
}

// 没有启动游戏时也能从面板添加九州工作台。进程名仅决定是否显示授权问题。
bool WindowTarget::isWorkbench() const {
    return usesWinit() && imageNameIs(pid_, L"jz-desktop.exe") && valid();
}

bool WindowTarget::isStoneAge() const {
    const auto& input = game_ ? *game_ : *this;
    return classIs(input.window_, L"SDL_app") && imageNameIs(input.pid_, L"九州石器.exe") && valid();
}

std::shared_ptr<WindowTarget> WindowTarget::withClientFollowing() const {
    if (parent_ || hostsGames() || !usesWinit()) return {};
    auto result = bindForShare(window_);
    if (!result || result->pid_ != pid_ || !valid()) return {};
    result->follow_ = true;
    return result;
}

std::shared_ptr<WindowTarget> WindowTarget::currentClient() const {
    std::lock_guard lock(layoutMutex_);
    return current_;
}

void WindowTarget::publishClient(std::shared_ptr<WindowTarget> client) {
    if (!follow_ || (client && (!client->linked_ || client->handle() != window_ || client->pid_ != pid_))) return;
    std::lock_guard lock(layoutMutex_);
    current_.swap(client);
}
}
