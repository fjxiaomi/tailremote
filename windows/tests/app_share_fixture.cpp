#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

namespace {
// 两个互相遮挡的真实顶层窗口：一个标准编辑控件和一个按帧轮询按键状态的小游戏。
// 仅在显式运行集成测试时创建，避免抢占桌面焦点。
HWND editor, game, field, local, renderer, surface;
// 不发布本地对照控件，以便在远程会话持续按键期间验证普通消息循环仍能独立响应。
unsigned localClicks = 0;
// 菜单回归夹具：真实系统菜单、独立绘制的弹出菜单和同进程另一窗口的干扰菜单。
bool menus = false;
HWND popup{};
HMENU nativeMenu{};
bool reportedItem = false;
int x = 40;
bool moving = false;
// 工作台主界面按最后一次有效移动定位，离开后清空悬停状态，但仍会过滤重复坐标。
bool workbench = false, pointerKnown = false, pressed = false;
// 跟随模式使用独立的两个承载进程和两个游戏进程。初始为空，只有浏览器点侧栏才创建。
bool follow = false;
HANDLE clientJob{};
HWND layers[2]{}, games[2]{};
int activeClient = -1, clientNumber = 0;
void clientAction(LPARAM point);
LPARAM pointerPosition = -1;
bool sidebarActive = false;
// 旧 SDL 在后台按住期间可能产生指针离开导致的额外位移。按下坐标和抬起坐标都正确
// 并不足以判定点选成功，还需检查按住期间是否发生了列表滚动。
LPARAM listStart = -1;
bool listDragged = false;
// 模拟后台游戏读到本机指针离开：即使没有远端拖动，跨帧按住时列表也会突然偏移。
bool trackListLeave = false, listAnchored = false;
LPARAM listPosition = -1;
WPARAM listButtons = 0; // 记录游戏收到的定位状态，避免只核对按钮消息自带的坐标。

// Iced 并不在收到按钮消息时立即命中测试；它在一轮事件分发结束时统一使用当时的指针位置。
// 即使按钮本身的坐标正确，后续离开消息也可能让同一批按下和抬起全部失效。
struct PendingButton { bool down; LPARAM location; };
std::vector<PendingButton> pendingButtons;
void flushWorkbench() {
    for (auto [down, location] : pendingButtons) {
        const bool hit = pointerKnown && pointerPosition == location;
        if (down) {
            pressed = hit;
        } else {
            if (pressed && hit) {
                sidebarActive = !sidebarActive;
                InvalidateRect(game, nullptr, FALSE);
                std::printf("click %d %d\n", int(LOWORD(location)), int(HIWORD(location)));
                if (follow && LOWORD(location) < 105) clientAction(location);
            } else std::puts("missed-click");
            pressed = false;
        }
    }
    pendingButtons.clear();
}

// 从真实窗口所在的 UI 线程连续观测本地焦点和光标，只报告是否变化，不记录用户信息。
struct LocalObserver {
    HWND foreground{};
    POINT cursor{};
    bool active = false, changed = false, available = false;
    unsigned count = 0;
    void begin() {
        count = 0;
        active = true;
        changed = false;
        foreground = GetForegroundWindow();
        available = foreground && GetCursorPos(&cursor);
    }
    void sample() {
        if (!active || !available) return;
        POINT p{};
        if (!GetCursorPos(&p)) { available = false; return; }
        ++count;
        if (foreground != GetForegroundWindow() || p.x != cursor.x || p.y != cursor.y) changed = true;
    }
    void end() {
        sample();
        active = false;
        std::printf("observer %s %u\n", !available ? "unavailable" : changed ? "changed" : "stable", count);
    }
} observer;

// 让工作台夹具直接启动两个不同 PID 的子进程；测试结束时作业句柄随主进程关闭，
// 即使浏览器断言失败，也不会残留绘图进程。只在指定父窗口下等待本次子进程的窗口。
HWND startPart(HANDLE job, HWND parent, const wchar_t* role, const wchar_t* cls) {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return nullptr;
    std::wstring cmd = L"\"" + std::wstring(path) + L"\" " + role;
    if (parent) {
        DWORD pid{};
        GetWindowThreadProcessId(parent, &pid);
        cmd += L" " + std::to_wstring(pid) + L" " + std::to_wstring(UINT_PTR(parent));
    }
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = GetStdHandle(STD_OUTPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        nullptr, nullptr, &si, &pi)) return nullptr;
    if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1))
        TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    HWND result{};
    const auto deadline = GetTickCount64() + 3000;
    while (!result && GetTickCount64() < deadline && WaitForSingleObject(pi.hProcess, 10) == WAIT_TIMEOUT) {
        HWND hwnd{};
        while ((hwnd = FindWindowExW(parent, hwnd, cls, L"TailRemote Test Layer"))) {
            DWORD pid{};
            if (GetWindowThreadProcessId(hwnd, &pid) && pid == pi.dwProcessId && IsWindowVisible(hwnd)) {
                result = hwnd;
                break;
            }
        }
    }
    CloseHandle(pi.hProcess);
    return result;
}

// 复现工作台的显示标记，所有窗口都只来自本测试的作业。通过旧槽位重新打开时必须使用新进程。
void clientAction(LPARAM point) {
    const int y = HIWORD(point);
    if (activeClient >= 0) {
        const int index = activeClient;
        RemovePropW(layers[index], L"Jz.Display");
        ShowWindowAsync(layers[index], SW_HIDE);
        if (y >= 140 && y < 220) {
            PostMessageW(games[index], WM_CLOSE, 0, 0);
            PostMessageW(layers[index], WM_CLOSE, 0, 0);
            layers[index] = games[index] = nullptr;
        }
        activeClient = -1;
    }
    if (y >= 140 && y < 280) { std::puts("empty"); return; }
    const int index = y < 70 ? 0 : 1;
    HWND& layer = layers[index];
    HWND& canvas = games[index];
    if (!layer) {
        layer = startPart(clientJob, nullptr, L"--layer", L"Static");
        if (!layer || !(canvas = startPart(clientJob, layer, L"--canvas", L"SDL_app"))) {
            std::puts("launch-failed"); return;
        }
        PostMessageW(canvas, WM_APP + 8, index + 1, 0);
        SetPropW(layer, L"Jz.Game", canvas);
    }
    // 最后一行模拟来自另一工作台的错误归属，尚有其他条件匹配也不能被共享。
    SetPropW(layer, L"Jz.Host", y >= 280 ? editor : game);
    SetPropW(layer, L"Jz.Display", HANDLE(1));
    ShowWindowAsync(layer, SW_SHOWNOACTIVATE);
    activeClient = index;
    std::printf("active %d %llu %llu\n", index + 1, UINT_PTR(layer), UINT_PTR(canvas));
}

// 与浏览器菜单采用相同的无边框工具窗口样式。测试选择位置时不移动系统指针。
void openTestMenu(POINT point) {
    const LONG x = point.x;
    ClientToScreen(game, &point);
    if (x < 230) {
        nativeMenu = CreatePopupMenu();
        AppendMenuW(nativeMenu, MF_STRING, 101, L"First");
        AppendMenuW(nativeMenu, MF_STRING, 102, L"Second");
        AppendMenuW(nativeMenu, MF_STRING, 103, L"Third");
        reportedItem = false;
        const int selected = TrackPopupMenuEx(nativeMenu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_NOANIMATION,
                                              point.x, point.y, game, nullptr);
        DestroyMenu(nativeMenu);
        nativeMenu = nullptr;
        std::printf("native-end %d\n", selected);
        return;
    }
    if (popup) DestroyWindow(popup);
    const bool foreign = x < 400;
    popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Chrome_WidgetWin_1", L"",
                            WS_POPUP, point.x, point.y, 144, 124, foreign ? editor : game,
                            nullptr, GetModuleHandleW(nullptr), nullptr);
    ShowWindow(popup, SW_SHOWNOACTIVATE);
    std::puts(foreign ? "other-menu" : "owned-menu");
}

LRESULT CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_APP + 10:
        // 只改变本测试窗口的捕获许可，验证离屏绘制不会绕过窗口设定的保护。
        std::puts(SetWindowDisplayAffinity(hwnd, w ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE) ? "affinity-ok" : "affinity-error");
        return 0;
    case WM_APP + 1:
        observer.begin();
        std::puts("observing");
        return 0;
    case WM_APP + 2:
        observer.end();
        return 0;
    case WM_APP + 3:
        EnableWindow(hwnd, w != 0);
        std::puts(w ? "enabled" : "disabled");
        return 0;
    case WM_APP + 4:
        if (hwnd == game && moving) {
            PostMessageW(local, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(16, 32));
            PostMessageW(local, WM_LBUTTONUP, 0, MAKELPARAM(16, 32));
            PostMessageW(local, WM_CHAR, L'乙', 1);
        }
        return 0;
    case WM_APP + 5:
        // 测试窗口内建立输入容器。另一个测试进程在此容器上铺设自己的禁用绘图窗口。
        renderer = CreateWindowExW(0, L"TailRemoteTestWindow", L"RenderWindow", WS_CHILD | WS_VISIBLE,
            w ? 1 : 40, w ? 34 : 60, w ? 1280 : 640, w ? 720 : 360, game, nullptr, GetModuleHandleW(nullptr), nullptr);
        std::printf("renderer %llu\n", reinterpret_cast<UINT_PTR>(renderer));
        return 0;
    case WM_CHAR:
        if (hwnd == local && moving && w == L'乙' && localClicks == 1) std::puts("local-ok");
        break;
    case WM_COMMAND:
        if (hwnd == editor && HIWORD(w) == EN_CHANGE) {
            wchar_t text[128]{};
            GetWindowTextW(field, text, 128);
            if (wcscmp(text, L"a远程") == 0) std::puts("text-ok");
            if (wcscmp(text, L"a远程B") == 0 && moving) std::puts("concurrent-ok");
        }
        break;
    case WM_MOUSEMOVE:
        if (hwnd == surface && hwnd == renderer) {
            listPosition = l;
            listButtons = w;
            if (listStart != -1) {
                if ((w & MK_LBUTTON) || l != listStart) listDragged = true;
                else listAnchored = true;
            }
        }
        if (workbench && hwnd == game) {
            if (pointerPosition != l) pointerKnown = true;
            pointerPosition = l;
        }
        return 0;
    case WM_MOUSELEAVE:
        if (hwnd == game) pointerKnown = false;
        return 0;
    case WM_APP + 6:
        // 测试线程以此消息为屏障，确保离开事件确实发生在按下与抬起之间。
        if (workbench && hwnd == game) {
            pointerKnown = false;
            flushWorkbench();
            std::puts(pressed ? "pressed-left" : "missed-press");
        }
        return 0;
    case WM_APP + 9:
        // 不再以抬起前额外产生的拖动来推断是否发生了真实按下。
        if (hwnd == surface && hwnd == renderer) std::puts(listStart == -1 ? "idle" : "held");
        return 0;
    case WM_APP + 8:
        if (hwnd == surface && hwnd == renderer) {
            clientNumber = int(w);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_APP + 7:
        // 仅在专门的列表测试中启用离开模拟，其他测试仍检查普通按键时序。
        if (hwnd == surface && hwnd == renderer) trackListLeave = w != 0;
        return 0;
    case WM_LBUTTONUP:
        if (hwnd == popup) {
            std::printf("menu-click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
            DestroyWindow(hwnd);
            return 0;
        }
        if (hwnd == surface && hwnd == renderer && listStart != -1) {
            if (trackListLeave) KillTimer(hwnd, 3);
            if (clientNumber && (listPosition != l || (listButtons & MK_LBUTTON))) std::puts("stale-left-up");
            else if (listDragged || listStart != l) std::puts("render-scroll");
            else if (trackListLeave && (!listAnchored || listPosition != l)) std::puts("render-missed-anchor");
            else if (clientNumber) std::printf("client-click %d %d %d\n", clientNumber, int(LOWORD(l)), int(HIWORD(l)));
            else std::printf("render-click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
            listStart = -1;
        }
        if (workbench && hwnd == game) pendingButtons.push_back({false, l});
        return 0;
    case WM_LBUTTONDBLCLK:
        if (hwnd == game) std::puts("double");
        return 0;
    case WM_LBUTTONDOWN:
        if (hwnd == local && l == MAKELPARAM(16, 32)) ++localClicks;
        if (hwnd == game && workbench) pendingButtons.push_back({true, l});
        else if (hwnd == game) std::printf("click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
        if (hwnd == surface && hwnd == renderer) {
            if (clientNumber && (listPosition != l || !(listButtons & MK_LBUTTON))) std::puts("stale-left-down");
            listStart = l;
            listAnchored = false;
            listDragged = false;
            if (trackListLeave) SetTimer(hwnd, 3, 16, nullptr);
        } else if (hwnd == renderer) std::printf("render-click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
        return 0;
    case WM_RBUTTONDOWN:
        if (hwnd == game) std::puts((w & MK_SHIFT) ? "right-shift" : "right");
        // 跟随测试在游戏进程中确认真实的右键按下和抬起，避免只检查浏览器开关状态。
        if (hwnd == renderer && clientNumber && (w & MK_RBUTTON)) {
            if (listPosition != l || !(listButtons & MK_RBUTTON)) std::puts("stale-right-down");
            else std::printf("right-down %d %d %d\n", clientNumber, int(LOWORD(l)), int(HIWORD(l)));
        }
        return 0;
    case WM_RBUTTONUP:
        if (hwnd == game && menus) openTestMenu({LOWORD(l), HIWORD(l)});
        if (hwnd == renderer && clientNumber && !(w & MK_RBUTTON)) {
            if (listPosition != l || (listButtons & MK_RBUTTON)) std::puts("stale-right-up");
            else std::printf("right-up %d %d %d\n", clientNumber, int(LOWORD(l)), int(HIWORD(l)));
        }
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (hwnd == popup && msg == WM_KEYDOWN && w == VK_ESCAPE) {
            std::puts("menu-dismissed");
            DestroyWindow(hwnd);
        }
        if (hwnd == renderer && w == 'D') std::puts(msg == WM_KEYDOWN ? "render-down" : "render-up");
        if (hwnd == game && w == 'D') {
            moving = msg == WM_KEYDOWN;
            std::printf("%s %d\n", moving ? "start" : "stop", x);
        }
        return 0;
    case WM_TIMER:
        if (hwnd == game && nativeMenu && !reportedItem) {
            RECT item{};
            if (GetMenuItemRect(nullptr, nativeMenu, 1, &item) && !IsRectEmpty(&item)) {
                POINT center{(item.left+item.right)/2, (item.top+item.bottom)/2};
                ScreenToClient(game, &center);
                std::printf("menu-item %ld %ld\n", center.x, center.y);
                reportedItem = true;
            }
        }
        if (hwnd == surface && w == 3) {
            KillTimer(hwnd, 3);
            if (trackListLeave && listStart != -1) listDragged = true;
            return 0;
        }
        if (hwnd == surface) {
            moving = !moving;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        observer.sample();
        if (moving) { x = (x + 5) % 600; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        // 只有独立进程中的渲染层周期变色，父窗口不会主动刷新。
        HBRUSH fill = CreateSolidBrush(hwnd == surface && clientNumber ?
                                     (clientNumber == 1 ? RGB(225, 28, 30) : RGB(18, 204, 45)) :
                                     hwnd == surface ? (moving ? RGB(212, 25, 48) : RGB(25, 45, 216)) :
                                     hwnd == game ? RGB(18, 60, 204) : RGB(10, 175, 80));
        FillRect(dc, &rect, fill);
        DeleteObject(fill);
        if (hwnd == game) {
            if (workbench && sidebarActive) {
                RECT sidebar{0, 0, rect.right / 6, rect.bottom};
                FillRect(dc, &sidebar, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
            }
            RECT paddle{x, 290, x+40, 305};
            FillRect(dc, &paddle, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        if (hwnd == popup) popup = nullptr;
        if (hwnd == game) game = nullptr;
        if (hwnd == editor) editor = nullptr;
        if (!game && !editor) PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WNDCLASSW cls{};
    cls.lpszClassName = L"TailRemoteTestWindow";
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpfnWndProc = dispatch;
    cls.style = CS_DBLCLKS;
    if (!RegisterClassW(&cls)) return 1;
    if (argc == 2 && std::strcmp(argv[1], "--layer") == 0) {
        // 独立的无所有者顶层工具窗口，不能由工作台自身的 WGC 捕获。
        HWND layer = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Static", L"TailRemote Test Layer",
            WS_POPUP | WS_CLIPCHILDREN, 180, 120, 360, 220, nullptr, nullptr, cls.hInstance, nullptr);
        if (!layer) return 5;
        ShowWindow(layer, SW_SHOWNOACTIVATE);
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        return 0;
    }
    const bool canvas = argc == 4 && std::strcmp(argv[1], "--canvas") == 0;
    if (canvas || (argc == 4 && std::strcmp(argv[1], "--surface") == 0)) {
        // 只允许附在本次冒烟测试创建的容器上，模拟工作台的可交互子窗口或雷电的禁用层。
        HWND parent = reinterpret_cast<HWND>(std::strtoull(argv[3], nullptr, 10));
        DWORD pid{};
        wchar_t name[64]{};
        if (!GetWindowThreadProcessId(parent, &pid) || pid != std::strtoul(argv[2], nullptr, 10) ||
            !GetClassNameW(parent, name, 64) || _wcsicmp(name, canvas ? L"Static" : cls.lpszClassName) ||
            !GetWindowTextW(parent, name, 64) || wcscmp(name, canvas ? L"TailRemote Test Layer" : L"RenderWindow")) return 3;
        if (canvas) {
            cls.style = 0;
            cls.lpszClassName = L"SDL_app";
            if (!RegisterClassW(&cls)) return 6;
        }
        surface = CreateWindowExW(0, cls.lpszClassName, canvas ? L"TailRemote Test Layer" : L"subWin",
            WS_CHILD | WS_VISIBLE | (canvas ? 0 : WS_DISABLED), 0, 0, canvas ? 360 : 1280, canvas ? 220 : 720,
            parent, nullptr, cls.hInstance, nullptr);
        if (!surface) return 4;
        SetTimer(surface, 2, 170, nullptr);
        if (canvas) renderer = surface;
        else std::puts("surface-ready");
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        return 0;
    }
    auto make = [&](const wchar_t* title) {
        return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName, title,
            WS_POPUP | WS_CLIPCHILDREN, 40, 50, 640, 360, nullptr, nullptr, cls.hInstance, nullptr);
    };
    editor = make(L"TailRemote · Editor");
    menus = argc == 2 && std::strcmp(argv[1], "--menus") == 0;
    if (menus) {
        cls.style = 0;
        cls.lpszClassName = L"Chrome_WidgetWin_1";
        if (!RegisterClassW(&cls)) return 12;
        cls.lpszClassName = L"TailRemoteTestWindow";
    }
    follow = argc == 2 && std::strcmp(argv[1], "--follow") == 0;
    workbench = follow || (argc == 2 && std::strcmp(argv[1], "--workbench") == 0);
    if (workbench) {
        cls.style = CS_HREDRAW | CS_VREDRAW;
        cls.lpszClassName = L"Winit Thread Event Target";
        if (!RegisterClassW(&cls) || !make(L"")) return 9;
        cls.lpszClassName = L"Window Class";
        if (!RegisterClassW(&cls)) return 10;
    }
    game = make(L"TailRemote · Game");
    field = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        140, 140, 360, 80, editor, nullptr, cls.hInstance, nullptr);
    local = CreateWindowExW(0, cls.lpszClassName, L"Local", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, nullptr);
    if (!editor || !game || !field || !local) return 2;
    ShowWindow(editor, SW_SHOWNOACTIVATE);
    ShowWindow(game, SW_SHOWNOACTIVATE);
    SetTimer(game, 1, 16, nullptr);
    HANDLE job{};
    HWND layer{}, child{};
    if (workbench) {
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return 7;
        if (follow) clientJob = job;
        else {
            layer = startPart(job, nullptr, L"--layer", L"Static");
            if (!layer || !(child = startPart(job, layer, L"--canvas", L"SDL_app"))) return 8;
        }
    }
    std::printf("ready %llu %llu\n", reinterpret_cast<UINT_PTR>(editor), reinterpret_cast<UINT_PTR>(game));
    if (layer) std::printf("hosted %llu %llu\n", UINT_PTR(layer), UINT_PTR(child));
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        // 固定复现后台光标离开的时序：重绘会立即提交这一批按钮；否则到下一次时钟
        // 边界时先失去光标，再统一处理。真实系统队列时序由可选的 Iced 测试覆盖。
        if (workbench && msg.hwnd == game && !pendingButtons.empty()) {
            if (msg.message == WM_TIMER) pointerKnown = false;
            if (msg.message == WM_PAINT || msg.message == WM_TIMER) flushWorkbench();
        }
    }
    if (job) CloseHandle(job);
    return 0;
}
