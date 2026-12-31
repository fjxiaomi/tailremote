#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace {
// 两个互相遮挡的真实顶层窗口：一个标准编辑控件和一个按帧轮询按键状态的小游戏。
// 仅在显式运行集成测试时创建，避免抢占桌面焦点。
HWND editor, game, field, local, renderer, surface;
// 不发布本地对照控件，以便在远程会话持续按键期间验证普通消息循环仍能独立响应。
unsigned localClicks = 0;
int x = 40;
bool moving = false;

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

LRESULT CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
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
    case WM_LBUTTONDBLCLK:
        if (hwnd == game) std::puts("double");
        return 0;
    case WM_LBUTTONDOWN:
        if (hwnd == local && l == MAKELPARAM(16, 32)) ++localClicks;
        if (hwnd == game) std::printf("click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
        if (hwnd == renderer) std::printf("render-click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
        return 0;
    case WM_RBUTTONDOWN:
        if (hwnd == game) std::puts((w & MK_SHIFT) ? "right-shift" : "right");
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (hwnd == renderer && w == 'D') std::puts(msg == WM_KEYDOWN ? "render-down" : "render-up");
        if (hwnd == game && w == 'D') {
            moving = msg == WM_KEYDOWN;
            std::printf("%s %d\n", moving ? "start" : "stop", x);
        }
        return 0;
    case WM_TIMER:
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
        HBRUSH fill = CreateSolidBrush(hwnd == surface ? (moving ? RGB(212, 25, 48) : RGB(25, 45, 216)) :
                                     hwnd == game ? RGB(18, 60, 204) : RGB(10, 175, 80));
        FillRect(dc, &rect, fill);
        DeleteObject(fill);
        if (hwnd == game) {
            RECT paddle{x, 290, x+40, 305};
            FillRect(dc, &paddle, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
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
    if (argc == 4 && std::strcmp(argv[1], "--surface") == 0) {
        // 只允许附在本次冒烟测试创建的输入容器上，模拟雷电的跨进程禁用渲染层。
        HWND parent = reinterpret_cast<HWND>(std::strtoull(argv[3], nullptr, 10));
        DWORD pid{};
        wchar_t name[64]{};
        if (!GetWindowThreadProcessId(parent, &pid) || pid != std::strtoul(argv[2], nullptr, 10) ||
            !GetClassNameW(parent, name, 64) || wcscmp(name, cls.lpszClassName) ||
            !GetWindowTextW(parent, name, 64) || wcscmp(name, L"RenderWindow")) return 3;
        surface = CreateWindowExW(0, cls.lpszClassName, L"subWin", WS_CHILD | WS_VISIBLE | WS_DISABLED,
            0, 0, 1280, 720, parent, nullptr, cls.hInstance, nullptr);
        if (!surface) return 4;
        SetTimer(surface, 2, 170, nullptr);
        std::puts("surface-ready");
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        return 0;
    }
    auto make = [&](const wchar_t* title) {
        return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName, title,
            WS_POPUP | WS_CLIPCHILDREN, 40, 50, 640, 360, nullptr, nullptr, cls.hInstance, nullptr);
    };
    editor = make(L"TailRemote · Editor");
    game = make(L"TailRemote · Game");
    field = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        140, 140, 360, 80, editor, nullptr, cls.hInstance, nullptr);
    local = CreateWindowExW(0, cls.lpszClassName, L"Local", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, nullptr);
    if (!editor || !game || !field || !local) return 2;
    ShowWindow(editor, SW_SHOWNOACTIVATE);
    ShowWindow(game, SW_SHOWNOACTIVATE);
    SetTimer(game, 1, 16, nullptr);
    std::printf("ready %llu %llu\n", reinterpret_cast<UINT_PTR>(editor), reinterpret_cast<UINT_PTR>(game));
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
