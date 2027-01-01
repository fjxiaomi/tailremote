#include "../../../host/rtc/GamePress.h"
#include <SDL.h>
#include <SDL_syswm.h>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace {
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "失败：%d %s %s\n", __LINE__, #expr, SDL_GetError()); return 1; } } while (0)

// 根据九州的轮询方式做对照：移动事件结束本轮，按键事件只更新按住状态和独立的按键坐标。
// 列表在轮询返回后才处理按住与释放，不能用 SDL_GetMouseState 或仅统计按钮事件代替。
struct FrameList {
    POINT pointer{}, down{}, up{};
    // 按钮自带的坐标与处理该按钮的一轮结束时的指针是两个独立观测值。
    POINT pressFrame{-1, -1}, releaseFrame{-1, -1};
    int presses = 0, releases = 0;
    bool held = false, started = false, dragged = false, selected = false;

    // 每轮只取到第一条移动为止，保留后面的事件供下一轮读取。
    bool poll(Uint8 button) {
        SDL_Event e{};
        const int priorDown = presses, priorUp = releases;
        bool received = false;
        while (SDL_PollEvent(&e)) {
            received = true;
            if (e.type == SDL_MOUSEMOTION) {
                pointer = {e.motion.x, e.motion.y};
                break;
            }
            if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == button) {
                ++presses;
                down = {e.button.x, e.button.y};
                held = true;
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == button) {
                ++releases;
                up = {e.button.x, e.button.y};
                held = false;
            }
        }
        if (presses != priorDown) pressFrame = pointer;
        if (releases != priorUp) releaseFrame = pointer;
        if (held || started) {
            // 1024×600 客户区下的列表容差为 3；额外要求分帧不能改行或向外越界。
            dragged |= std::abs(pointer.x - down.x) >= 3 || pointer.y != down.y;
            if (!held) selected = !dragged;
            started = held;
        }
        return received;
    }
};

// 使用后台非激活窗口与 SDL 自带消息泵，不启用游戏端离开过滤，所有输入只发给本测试进程。
int run() {
    // 从浏览器的整像素边界和像素中心分别往返；覆盖游戏窗口、工作台以及协议最右端。
    for (LONG extent : {600, 1024, 1662, 952}) {
        for (LONG pixel = 0; pixel < extent; ++pixel) {
            CHECK(tv::gamePixel(MulDiv(pixel, 65535, extent), extent) == pixel);
            CHECK(tv::gamePixel(MulDiv(2 * pixel + 1, 65535, 2 * extent), extent) == pixel);
        }
        CHECK(tv::gamePixel(65535, extent) == extent - 1);
    }
    const HWND foreground = GetForegroundWindow();
    POINT local{};
    CHECK(GetCursorPos(&local));
    const int left = local.x < GetSystemMetrics(SM_CXSCREEN) / 2 ? GetSystemMetrics(SM_CXSCREEN) - 408 : -616;
    SDL_Window* window = SDL_CreateWindow("TailRemote frame polling", left, 40, 1024, 600,
                                          SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS);
    CHECK(window);
    SDL_SysWMinfo info{};
    SDL_VERSION(&info.version);
    CHECK(SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS);
    const HWND hwnd = info.info.win.window;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SDL_Event event{};
    while (SDL_PollEvent(&event)) {}
    constexpr POINT rows[] = {{400, 100}, {400, 100}, {780, 140}, {210, 180}, {451, 220}, {512, 260}, {0, 0}, {1023, 599}};
    for (auto kind : {tv::GamePressKind::Tap, tv::GamePressKind::FrameTap}) {
        int selected = 0, exact = 0, trials = 0;
        for (bool right : {false, true}) {
            for (POINT point : rows) {
                CHECK(GetCursorPos(&local) && WindowFromPoint(local) != hwnd);
                FrameList list;
                const UINT down = right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
                const WORD mask = right ? MK_RBUTTON : MK_LBUTTON;
                CHECK(tv::postGamePress(hwnd, down, mask, MK_SHIFT, point, kind) == tv::GamePressResult::Released);
                // 排空包含后台离开的后续轮次，避免把下一次点选的移动误当作上一次的结束。
                for (int frame = 0; frame < 16; ++frame) {
                    const bool active = list.poll(right ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT);
                    if (!active && list.releases) break;
                    SDL_Delay(4);
                }
                CHECK(list.presses == 1 && list.releases == 1 && !list.held);
                exact += list.down.x == point.x && list.down.y == point.y && list.up.x == point.x && list.up.y == point.y;
                selected += list.selected;
                ++trials;
            }
        }
        const bool split = kind == tv::GamePressKind::FrameTap;
        std::printf("%s：按下和松开坐标正确 %d/%d，列表判定选中 %d/%d\n", split ? "分帧" : "原序列", exact, trials, selected, trials);
        CHECK(exact == trials && selected == (split ? trials : 0));
    }
    // 模拟地图按键：投递按下后将包括后台离开在内的所有事件都处理完，再在另一帧抬起。
    // 同点长按与远距离拖动分别检查，不能把松手也锁死在按下位置，不能只检查按钮包。
    CHECK(!tv::canFrameGamePoint(hwnd, {-1, 40}) && !tv::canFrameGamePoint(hwnd, {1024, 0}));
    for (bool guarded : {false, true}) {
        int correct = 0, trials = 0;
        for (bool right : {false, true}) {
            const WORD mask = right ? MK_RBUTTON : MK_LBUTTON;
            const UINT down = right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
            const UINT up = right ? WM_RBUTTONUP : WM_LBUTTONUP;
            constexpr POINT map[] = {{292, 78}, {292, 78}, {457, 530}, {0, 80}, {1023, 500}, {500, 300}};
            for (int i = 0; i < int(ARRAYSIZE(map)); ++i) {
                const auto start = map[i], end = map[(i + 1) % ARRAYSIZE(map)];
                FrameList input;
                auto drain = [&] {
                    for (int frame = 0; frame < 16; ++frame) {
                        if (!input.poll(right ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT)) break;
                        SDL_Delay(3);
                    }
                };
                const auto kind = guarded ? tv::GamePressKind::FrameHold : tv::GamePressKind::Hold;
                CHECK(tv::postGamePress(hwnd, down, mask, MK_SHIFT, start, kind) == tv::GamePressResult::Held);
                drain();
                CHECK(input.held && input.presses == 1 && !input.releases);
                CHECK(tv::canFrameGamePoint(hwnd, end));
                const LPARAM at = MAKELPARAM(end.x, end.y);
                CHECK(PostMessageW(hwnd, WM_MOUSEMOVE, MK_SHIFT, at));
                CHECK(PostMessageW(hwnd, up, MK_SHIFT, at));
                if (guarded) tv::anchorGameEdge(hwnd, MK_SHIFT, end);
                drain();
                CHECK(!input.held && input.presses == 1 && input.releases == 1);
                CHECK(input.down.x == start.x && input.down.y == start.y && input.up.x == end.x && input.up.y == end.y);
                auto close = [](POINT a, POINT b) { return a.y == b.y && std::abs(a.x - b.x) <= 1; };
                correct += close(input.pressFrame, start) && close(input.releaseFrame, end);
                ++trials;
            }
        }
        std::printf("%s：地图按下帧和松手帧均在目标附近 %d/%d\n", guarded ? "分帧定位" : "原直控", correct, trials);
        CHECK(correct == (guarded ? trials : 0));
    }
    CHECK(GetForegroundWindow() == foreground);
    SDL_DestroyWindow(window);
    return 0;
}
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SDL_SetMainReady();
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    const int result = run();
    SDL_Quit();
    return result;
}
