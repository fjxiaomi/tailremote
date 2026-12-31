#include <windows.h>
#include <cstdio>
#include <algorithm>

namespace {
// 两个互相遮挡的真实顶层窗口：一个标准编辑控件和一个按帧轮询按键状态的小游戏。
// 仅在显式运行集成测试时创建，避免抢占桌面焦点。
HWND editor, game, field;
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
    case WM_COMMAND:
        if (hwnd == editor && HIWORD(w) == EN_CHANGE) {
            wchar_t text[128]{};
            GetWindowTextW(field, text, 128);
            if (wcscmp(text, L"a远程") == 0) std::puts("text-ok");
        }
        break;
    case WM_LBUTTONDOWN:
        if (hwnd == game) std::printf("click %d %d\n", int(LOWORD(l)), int(HIWORD(l)));
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (hwnd == game && w == 'D') {
            moving = msg == WM_KEYDOWN;
            std::printf("%s %d\n", moving ? "start" : "stop", x);
        }
        return 0;
    case WM_TIMER:
        observer.sample();
        if (moving) { x = (x + 5) % 600; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        HBRUSH fill = CreateSolidBrush(hwnd == game ? RGB(18, 60, 204) : RGB(10, 175, 80));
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

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WNDCLASSW cls{};
    cls.lpszClassName = L"TailRemoteTestWindow";
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpfnWndProc = dispatch;
    if (!RegisterClassW(&cls)) return 1;
    auto make = [&](const wchar_t* title) {
        return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName, title,
            WS_POPUP | WS_CLIPCHILDREN, 40, 50, 640, 360, nullptr, nullptr, cls.hInstance, nullptr);
    };
    editor = make(L"TailRemote · Editor");
    game = make(L"TailRemote · Game");
    field = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        140, 140, 360, 80, editor, nullptr, cls.hInstance, nullptr);
    if (!editor || !game || !field) return 2;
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
