#include "RemotePointer.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace {
// 同一扇测试窗口、同一组输入，前后两次本地分派作对照。仅在本进程创建的窗口上运行。
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "失败：%d %s\n", __LINE__, #expr); return 1; } } while (0)

// 依据实际 SDL 事件判定选行：按住期间任一越界位移都算滚动，即使最终坐标又回到原点。
struct ListProbe {
    int down = 0, up = 0;
    bool moved = false;
    int x = 0, y = 0;
    int upX = 0, upY = 0;
    Uint8 button = SDL_BUTTON_LEFT;

    void record(const SDL_Event& event) {
        if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == button) {
            ++down;
            x = event.button.x;
            y = event.button.y;
        } else if (event.type == SDL_MOUSEMOTION && down > up) {
            moved |= std::abs(event.motion.x - x) > 5 || std::abs(event.motion.y - y) > 5;
        } else if (event.type == SDL_MOUSEBUTTONUP && event.button.button == button) {
            ++up;
            upX = event.button.x;
            upY = event.button.y;
            moved |= upX != x || upY != y;
        }
    }
};

// 关闭 SDL 自动取 Windows 消息后，游戏需在轮询 SDL 事件之前自行分派本线程的消息。
void pump(tailremote::RemotePointer& pointer, ListProbe& list, DWORD ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (pointer.consume(msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        SDL_Event event{};
        while (SDL_PollEvent(&event)) list.record(event);
        Sleep(2);
    } while (GetTickCount64() < until);
}

// 使用游戏直控的原始顺序，不合并按下、抬起，不要求本地光标停在测试窗口内。
bool sendButton(HWND hwnd, bool down, int y) {
    const LPARAM point = MAKELPARAM(180, y);
    return PostMessageW(hwnd, WM_MOUSEMOVE, down ? 0 : MK_LBUTTON, point) &&
           PostMessageW(hwnd, down ? WM_LBUTTONDOWN : WM_LBUTTONUP, down ? MK_LBUTTON : 0, point);
}

// 用一次完整的事件分派制造定位与按键之间的离开。此处不启用游戏端的离开过滤，
// 只核对 SDL 按钮事件坐标，不把成功投递等同于游戏逻辑采纳或持续按住的位置不变。
int checkButtonCoordinates(HWND hwnd, tailremote::RemotePointer& pointer) {
    constexpr POINT points[] = {{62, 42}, {274, 165}, {324, 30}, {27, 194}, {274, 165}};
    for (bool combined : {false, true}) {
        int correct = 0;
        for (bool right : {false, true}) {
            for (auto point : points) {
                ListProbe list;
                list.button = right ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
                const WPARAM mask = right ? MK_RBUTTON : MK_LBUTTON;
                const LPARAM location = MAKELPARAM(point.x, point.y);
                for (bool down : {true, false}) {
                    const UINT message = right ? (down ? WM_RBUTTONDOWN : WM_RBUTTONUP)
                                               : (down ? WM_LBUTTONDOWN : WM_LBUTTONUP);
                    CHECK(PostMessageW(hwnd, WM_MOUSEMOVE, down == combined ? mask : 0, location));
                    pump(pointer, list, 18);
                    CHECK(PostMessageW(hwnd, message, down ? mask : 0, location));
                    pump(pointer, list, 18);
                }
                CHECK(list.down == 1 && list.up == 1);
                correct += list.x == point.x && list.y == point.y;
                correct += list.upX == point.x && list.upY == point.y;
            }
        }
        std::printf("%s：左右键按下与抬起坐标匹配 %d/20\n", combined ? "同一消息同步键位" : "分步更新键位", correct);
        CHECK(correct == (combined ? 20 : 0));
    }
    return 0;
}

int run() {
    POINT local{};
    CHECK(GetCursorPos(&local));
    const HWND before = GetForegroundWindow();
    // 在远离当前指针的一侧创建非激活测试窗口。真实光标进入测试区时停止，不能把它算成修复有效。
    const int left = local.x < GetSystemMetrics(SM_CXSCREEN) / 2 ? GetSystemMetrics(SM_CXSCREEN) - 390 : 30;
    SDL_Window* window = SDL_CreateWindow("TailRemote SDL2 pointer test", left, 48, 360, 220,
                                          SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS);
    CHECK(window);
    SDL_SysWMinfo info{};
    SDL_VERSION(&info.version);
    CHECK(SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS);
    HWND hwnd = info.info.win.window;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    tailremote::RemotePointer pointer;
    ListProbe list;
    pump(pointer, list, 65);
    SDL_version version{};
    SDL_GetVersion(&version);
    std::printf("SDL %d.%d.%d / %zu 位\n", version.major, version.minor, version.patch, sizeof(void*) * 8);
    const bool legacy = version.major == 2 && version.minor == 0 && version.patch == 10;
    for (int round = 0; round < 3; ++round) {
        const bool active = round == 1;
        if (active) CHECK(pointer.begin(window));
        MSG other{};
        other.hwnd = GetDesktopWindow();
        other.message = WM_MOUSELEAVE;
        CHECK(!pointer.consume(other));
        int clicks = 0, correctHeld = 0, scrolls = 0;
        for (int row : {30, 70, 110, 150, 190}) {
            POINT cursor{};
            CHECK(GetCursorPos(&cursor) && WindowFromPoint(cursor) != hwnd);
            list = {};
            CHECK(sendButton(hwnd, true, row));
            pump(pointer, list, 95);
            int x{}, y{};
            const auto keys = SDL_GetMouseState(&x, &y);
            CHECK(keys & SDL_BUTTON_LMASK);
            correctHeld += x == 180 && y == row;
            CHECK(sendButton(hwnd, false, row));
            pump(pointer, list, 60);
            CHECK(!(SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK));
            CHECK(list.down == 1 && list.up == 1);
            clicks += !list.moved && list.x == 180 && list.y == row;
            scrolls += list.moved;
        }
        std::printf("%s：按住位置正确 %d/5，选中 %d/5，误滚动 %d/5\n",
                    active ? "远程模式" : "原生分派", correctHeld, clicks, scrolls);
        if (active) {
            CHECK(clicks == 5 && correctHeld == 5 && scrolls == 0);
            // 合法拖动不应被吞掉，结束远程模式后离开事件应重新生效。
            list = {};
            CHECK(sendButton(hwnd, true, 30));
            pump(pointer, list, 55);
            CHECK(PostMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(180, 150)));
            pump(pointer, list, 45);
            CHECK(sendButton(hwnd, false, 150));
            pump(pointer, list, 40);
            CHECK(list.moved && list.down == 1 && list.up == 1);
            pointer.end();
            pump(pointer, list, 60);
            CHECK(SDL_GetMouseFocus() != window);
        } else if (legacy) {
            CHECK(scrolls == 5 && correctHeld == 0);
        }
    }
    if (legacy) CHECK(checkButtonCoordinates(hwnd, pointer) == 0);
    CHECK(GetForegroundWindow() == before);
    SDL_DestroyWindow(window);
    return 0;
}
} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SDL_SetMainReady();
    CHECK(SDL_SetHint(SDL_HINT_WINDOWS_ENABLE_MESSAGELOOP, "0"));
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    const int result = run();
    SDL_Quit();
    return result;
}
