#include "rtc/Session.h"
#include <cstdio>
#include <string>
#include <vector>

namespace tv {
// 只驱动测试夹具的私有窗口，使用生产会话的二进制回调，不访问系统输入设备。
struct AppInputTestAccess {
    static void packet(Session& s, std::initializer_list<uint8_t> bytes) {
        Session::onDataChannelMessageCb(&s, bytes.begin(), bytes.size());
    }
    static void command(Session& s, std::string_view message) {
        Session::onDataChannelMessageCb(&s, reinterpret_cast<const uint8_t*>(message.data()), message.size());
    }
    static bool isolated(Session& s) { return s.windowInput_ && !s.textFocus_; }
    // 测试不启动编码器，显式模拟首帧已发送；首帧之前的输入应被丢弃。
    static void firstFrame(Session& s) { s.windowReady_ = true; }
    static void close(Session& s) { s.closeSession(); }
};
}

using namespace tv;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 用子进程的两个真实 HWND 检查授权边界；无须采集桌面，也不依赖浏览器和 GPU。
int wmain(int argc, wchar_t** argv) {
    // 普通静态窗口不重建；嵌入式渲染、输入后静默和手动恢复均按真实到帧独立计时。
    WindowFrameRecovery ordinary{100, false};
    CHECK(!ordinary.shouldReopen(8000, false, false, false));
    CHECK(!ordinary.shouldReopen(8010, false, true, false));
    CHECK(!ordinary.shouldReopen(8050, true, false, false));
    CHECK(!ordinary.shouldReopen(8400, false, false, false));
    CHECK(!ordinary.shouldReopen(8500, false, true, false));
    CHECK(ordinary.shouldReopen(8750, false, true, false));
    CHECK(!ordinary.shouldReopen(8751, false, false, true));
    CHECK(ordinary.shouldReopen(9950, true, false, false));
    WindowFrameRecovery embedded{100, true};
    CHECK(!embedded.shouldReopen(1599, false, false, false));
    CHECK(embedded.shouldReopen(1600, false, false, false));
    CHECK(!embedded.shouldReopen(3100, true, false, false));
    CHECK(argc == 2 || argc == 3);
    const bool follow = argc == 3 && !wcscmp(argv[2], L"--follow");
    const bool hosted = argc == 3 && !wcscmp(argv[2], L"--workbench");
    const bool iced = argc == 3 && !wcscmp(argv[2], L"--iced");
    const bool sdl = argc == 3 && !hosted && !iced && !follow;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SECURITY_ATTRIBUTES attrs{sizeof(attrs), nullptr, TRUE};
    HANDLE readPipe, writePipe;
    CHECK(CreatePipe(&readPipe, &writePipe, &attrs, 0));
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    PROCESS_INFORMATION process{};
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = writePipe;
    std::wstring command = L"\"" + std::wstring(argv[1]) + L"\"";
    if (hosted) command += L" --workbench";
    if (follow) command += L" --follow";
    if (sdl) command += L" -B \"" + std::wstring(argv[2]) + L"\"";
    CHECK(CreateProcessW(argv[1], command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &process));
    CloseHandle(writePipe);
    struct Cleanup {
        PROCESS_INFORMATION pi;
        HANDLE pipe;
        ~Cleanup() {
            if (WaitForSingleObject(pi.hProcess, 500) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(pipe);
        }
    } cleanup{process, readPipe};
    auto line = [&] {
        std::string value;
        const auto deadline = GetTickCount64() + 4000;
        while (GetTickCount64() < deadline) {
            DWORD n = 0;
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &n, nullptr)) break;
            if (!n) { Sleep(5); continue; }
            char c;
            if (!ReadFile(readPipe, &c, 1, &n, nullptr) || !n || c == '\n') break;
            if (c != '\r') value += c;
        }
        std::printf("%s\n", value.c_str());
        return value;
    };
    auto create = [](UINT_PTR raw) {
        Display d{};
        d.window = reinterpret_cast<HWND>(raw);
        d.target = WindowTarget::bind(d.window);
        if (d.target) d.target->frame(d.bounds);
        return d;
    };
    Rtc rtc;
    using Control = AppInputTestAccess;
    UINT_PTR editor{}, game{};
    if (iced) {
        // 只在刚创建的测试进程内查找 Iced 窗口，不通过标题匹配用户的其他程序。
        HWND hwnd{};
        for (unsigned i = 0; i < 200 && !hwnd; ++i) {
            HWND candidate{};
            while ((candidate = FindWindowExW(nullptr, candidate, L"Window Class", L"TailRemote Iced Regression"))) {
                DWORD pid{};
                if (GetWindowThreadProcessId(candidate, &pid) && pid == process.dwProcessId) { hwnd = candidate; break; }
            }
            if (!hwnd) Sleep(20);
        }
        CHECK(hwnd);
        POINT cursor{};
        const int left = GetCursorPos(&cursor) && cursor.x < 760 ? 800 : 10;
        CHECK(SetWindowPos(hwnd, nullptr, left, 32, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE));
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        Sleep(350);
        auto display = create(UINT_PTR(hwnd));
        CHECK(display.target && display.target->usesWinit());
        Session session(rtc, display, 30, 4000000);
        Control::firstFrame(session);
        const auto frame = display.bounds;
        const auto dpi = GetDpiForWindow(hwnd);
        uint8_t seq = 0;
        constexpr int order[] = {0, 1, 2, 2, 1, 0};
        constexpr const char* actions[] = {"Add", "Details", "Logs"};
        for (int i = 0; i < 48; ++i) {
            const int button = order[i % 6];
            POINT p{MulDiv(110 + button*190, dpi, 96), MulDiv(55, dpi, 96)};
            CHECK(ClientToScreen(hwnd, &p) && GetForegroundWindow() != hwnd);
            const int x = MulDiv(p.x-frame.left, 65535, frame.right-frame.left-1);
            const int y = MulDiv(p.y-frame.top, 65535, frame.bottom-frame.top-1);
            // 既覆盖点击同一按钮，也覆盖触屏端快速连续按下、释放而没有前置悬停的情况。
            for (uint8_t op : {2, 3}) {
                Control::packet(session, {op,0,0,uint8_t(x),uint8_t(x>>8),uint8_t(y),uint8_t(y>>8),++seq,0,0,0});
                if (op == 2 && i % 2) Sleep(60);
            }
            CHECK(line() == std::string("clicked ") + actions[button] + " " + std::to_string(i+1));
        }
        CHECK(PostMessageW(hwnd, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (sdl) {
        // SDL 使用自己的按键状态表。检查按键持续期间确实推动游戏，而且断开能恢复松开状态。
        CHECK(std::sscanf(line().c_str(), "ready %llu", &game) == 1);
        auto display = create(game);
        CHECK(display.target && display.target->valid());
        DWORD pid = 0;
        CHECK(GetWindowThreadProcessId(display.window, &pid) && pid == process.dwProcessId);
        Session session(rtc, display, 60, 4000000);
        Control::firstFrame(session);
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line() == "start 36");
        Sleep(250);
        Control::close(session);
        int position = 0;
        CHECK(std::sscanf(line().c_str(), "stop %d", &position) == 1 && position > 36);
        CHECK(PostMessageW(display.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    CHECK(std::sscanf(line().c_str(), "ready %llu %llu", &editor, &game) == 2);
    const auto a = create(editor), b = create(game);
    CHECK(a.target && b.target && a.target->valid() && b.target->valid());
    CHECK(!a.target->contains(b.window) && !b.target->contains(a.window));
    // 句柄不再有效不能误报为需要提升；重新成功绑定时必须清空旧错误。
    auto binding = WindowTarget::BindError::NeedsAdministrator;
    CHECK(!WindowTarget::bind(GetDesktopWindow(), &binding));
    CHECK(binding == WindowTarget::BindError::Unavailable);
    CHECK(WindowTarget::bind(a.window, &binding));
    CHECK(binding == WindowTarget::BindError::None);
    const HWND field = FindWindowExW(a.window, nullptr, L"Edit", nullptr);
    CHECK(field && a.target->contains(field) && !WindowTarget::bind(field));
    Session editorSession(rtc, a, 60, 4000000), gameSession(rtc, b, 60, 4000000);
    CHECK(Control::isolated(editorSession) && Control::isolated(gameSession));
    CHECK(!editorSession.switchDisplay(b, {}, {}));
    auto click = [](Session& session, uint8_t sequence) {
        Control::packet(session, {2,0,0,0,128,0,128,sequence,0,0,0});
        Control::packet(session, {3,0,0,0,128,0,128,uint8_t(sequence+1),0,0,0});
    };
    if (follow) {
        // 模拟面板授权、工作进程借用及采集线程发布的首帧；整个测试始终只有一个控制会话。
        auto grant = b.target->withClientFollowing();
        CHECK(grant && grant->followsClients() && !a.target->withClientFollowing());
        auto root = WindowTarget::borrow(grant->binding());
        CHECK(root && root->followsClients() && !root->withHostedGame());
        Display desk = b;
        desk.target = root;
        Session session(rtc, desk, 30, 4000000);
        Control::firstFrame(session);
        uint8_t seq = 0;
        auto sidebar = [&](int y) {
            const auto x = MulDiv(60, 65535, 639), pos = MulDiv(y, 65535, 359);
            for (uint8_t op : {2, 3}) Control::packet(session, {op,0,0,uint8_t(x),uint8_t(x>>8),
                uint8_t(pos),uint8_t(pos>>8),++seq,0,0,0});
            return line() == "click 60 " + std::to_string(y);
        };
        auto activate = [&](int number) -> std::shared_ptr<WindowTarget> {
            UINT_PTR layer{}, child{};
            int actual{};
            if (std::sscanf(line().c_str(), "active %d %llu %llu", &actual, &layer, &child) != 3 || actual != number) return {};
            for (int i = 0; i < 80; ++i) {
                auto next = root->withHostedGame();
                if (next && next->gameLayer() == HWND(layer) && next->gameInput() == HWND(child)) {
                    root->publishClient(next);
                    return next;
                }
                Sleep(10);
            }
            return {};
        };
        auto tap = [&] { click(session, uint8_t(seq+1)); seq += 2; };
        const RECT layout{140,70,500,290};
        CHECK(sidebar(35));
        auto first = activate(1);
        CHECK(first && !b.target->contains(first->gameInput()));
        tap(); // 尚未出首帧，既不能命中新游戏也不能穿透到工作台。
        first->publishGameArea(layout);
        tap();
        CHECK(line() == "client-click 1 180 110");
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line() == "render-down");
        CHECK(sidebar(100));
        auto second = activate(2);
        CHECK(second && first->gameInput() != second->gameInput());
        CHECK(line() == "render-up");
        Control::packet(session, {6,0,0,4,'K','e','y','D'});
        second->publishGameArea(layout);
        tap();
        CHECK(line() == "client-click 2 180 110");
        CHECK(sidebar(35));
        auto again = activate(1);
        CHECK(again && again->gameInput() == first->gameInput());
        again->publishGameArea(layout);
        tap();
        CHECK(line() == "client-click 1 180 110");
        CHECK(sidebar(180) && line() == "empty");
        for (int i = 0; i < 100 && again->valid(); ++i) Sleep(10);
        CHECK(!again->valid() && root->valid() && grant->valid() && !root->withHostedGame());
        root->publishClient(nullptr);
        CHECK(sidebar(320) && line().starts_with("active 2 "));
        CHECK(!root->withHostedGame());
        CHECK(sidebar(100));
        auto last = activate(2);
        CHECK(last && last->gameInput() == second->gameInput());
        last->publishGameArea(layout);
        tap();
        CHECK(line() == "client-click 2 180 110");
        CHECK(sidebar(180) && line() == "empty");
        root->publishClient(nullptr);
        CHECK(sidebar(35));
        auto fresh = activate(1);
        CHECK(fresh && !first->valid() && root->valid());
        fresh->publishGameArea(layout);
        tap();
        CHECK(line() == "client-click 1 180 110");
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        CHECK(!root->valid() && !grant->valid());
        return 0;
    }
    if (hosted) {
        UINT_PTR layer{}, canvas{};
        CHECK(std::sscanf(line().c_str(), "hosted %llu %llu", &layer, &canvas) == 2);
        Display full = b;
        full.target = b.target->withHostedGame();
        CHECK(full.target && full.target->gameLayer() == HWND(layer) && full.target->gameInput() == HWND(canvas));
        CHECK(!b.target->gameLayer() && !b.target->contains(HWND(canvas)));
        CHECK(full.target->contains(HWND(canvas)) && !full.target->contains(HWND(layer)));
        // 本轮工作进程只能借用原始三个标记，退出不能移除面板的授权，也不可接受篡改的标记。
        auto binding = full.target->binding();
        auto borrowed = WindowTarget::borrow(binding);
        CHECK(borrowed && borrowed->valid() && borrowed->contains(HWND(canvas)));
        borrowed.reset();
        CHECK(full.target->valid());
        binding.game.marker[22] = L'!';
        CHECK(!WindowTarget::borrow(binding) && full.target->valid());
        // 普通授权仍只命中工作台。组合授权在合成前不能把点击发给游戏或下方的工作台。
        Control::firstFrame(gameSession);
        click(gameSession, 1);
        CHECK(line() == "click 320 180");
        Session combined(rtc, full, 60, 4000000);
        Control::firstFrame(combined);
        click(combined, 1);
        RECT root{}, rect{};
        CHECK(full.target->gameFrame(root, rect));
        OffsetRect(&rect, -root.left, -root.top);
        full.target->publishGameArea(rect);
        {
            // 模拟五行可滚动列表。真实按钮包可能分隔多个游戏帧，轻微漂移仍应命中按下行，
            // 取消则不能选中任何一行；实际拖动和超过长按阈值的手势保留独立的按键边沿。
            Session list(rtc, full, 30, 4000000);
            Control::firstFrame(list);
            uint8_t seq = 0;
            auto pointer = [&](uint8_t op, int rowY) {
                const int y = MulDiv(70 + rowY, 65535, 359);
                if (op == 1) Control::packet(list, {op,0,0,128,uint8_t(y),uint8_t(y>>8),++seq,0,0,0});
                else Control::packet(list, {op,0,0,0,128,uint8_t(y),uint8_t(y>>8),++seq,0,0,0});
            };
            pointer(2, 15);
            Control::command(list, "cancel-window-input");
            // 同一坐标在直控下保留按住状态，在点选下必须合并成一次选中。
            Control::command(list, "game-direct");
            pointer(2, 30);
            Sleep(100);
            CHECK(PostMessageW(HWND(canvas), WM_APP + 9, 0, 0) && line() == "held");
            pointer(3, 30);
            CHECK(line() == "render-click 180 30");
            Control::command(list, "game-tap");
            for (int y : {30, 70, 110, 150, 190, 30}) {
                pointer(2, y);
                Sleep(y == 70 ? 320 : 65);
                pointer(1, y + 2);
                pointer(3, y - 2);
                CHECK(line() == "render-click 180 " + std::to_string(y));
            }
            pointer(2, 30);
            pointer(1, 105);
            pointer(3, 105);
            CHECK(line() == "render-scroll");
            pointer(2, 110);
            Sleep(650);
            CHECK(PostMessageW(HWND(canvas), WM_APP + 9, 0, 0) && line() == "held");
            pointer(3, 110);
            CHECK(line() == "render-click 180 110");

            // 模拟旧版 SDL 的离开偏移。长时间停留在行内也不能提前按下，抬起位置始终取起点。
            CHECK(PostMessageW(HWND(canvas), WM_APP + 7, 1, 0));
            Control::command(list, "game-list");
            pointer(2, 15);
            Control::command(list, "cancel-window-input");
            for (int y : {30, 70, 110, 150, 190}) {
                pointer(2, y);
                if (y == 70) Sleep(650);
                pointer(1, y - 8);
                pointer(3, y + 12);
                pointer(1, y == 190 ? 30 : y + 30);
                CHECK(line() == "render-click 180 " + std::to_string(y));
            }
            pointer(2, 30);
            pointer(1, 105);
            Sleep(80); // 真正的拖动仍然保留左键按住状态。
            pointer(3, 105);
            CHECK(line() == "render-scroll");
            CHECK(PostMessageW(HWND(canvas), WM_APP + 7, 0, 0));
            // 取消、换模式和关闭只能丢弃候选。下一个会话的首条回执不得夹带旧列表操作。
            pointer(2, 70);
            Control::command(list, "game-tap");
            Control::command(list, "game-list");
            pointer(2, 110);
            Control::command(list, "cancel-window-input");
            pointer(2, 150);
            Control::close(list);
        }
        click(combined, 3);
        CHECK(line() == "render-click 180 110");
        Control::packet(combined, {5,0,0,4,'K','e','y','D'});
        CHECK(line() == "render-down");
        // 局部游戏仍然按原路线接收按键，左侧工作台则必须在真实光标离开后仍能重复点击。
        CHECK(full.target->usesWinit() && !a.target->usesWinit());
        for (uint8_t seq = 5; seq < 11; seq += 2) {
            Control::packet(combined, {2,0,0,0,32,0,64,seq,0,0,0});
            CHECK(PostMessageW(b.window, WM_APP + 6, 0, 0));
            CHECK(line() == "pressed-left");
            Control::packet(combined, {3,0,0,0,32,0,64,uint8_t(seq+1),0,0,0});
            CHECK(line() == "click 80 90");
        }
        click(combined, 11);
        CHECK(line() == "render-click 180 110");
        // 移出工作台后，旧画面失效；只允许释放已经按下的键，不能继续按下或穿透点击。
        CHECK(SetWindowPos(HWND(layer), nullptr, 460, 220, 360, 220, SWP_NOACTIVATE | SWP_NOZORDER));
        CHECK(!full.target->inputGameArea(rect) && !b.target->withHostedGame());
        click(combined, 13);
        Control::packet(combined, {6,0,0,4,'K','e','y','D'});
        CHECK(line() == "render-up");
        Control::packet(combined, {5,0,0,4,'K','e','y','D'});
        full.target->publishGameArea(RECT{});
        click(combined, 15);
        CHECK(line() == "click 320 180");
        CHECK(PostMessageW(HWND(canvas), WM_CLOSE, 0, 0));
        for (int i = 0; i < 100 && full.target->valid(); ++i) Sleep(10);
        CHECK(!full.target->valid() && b.target->valid() && a.target->valid());
        CHECK(!WindowTarget::borrow(full.target->binding()));
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    click(gameSession, 1);
    Control::firstFrame(editorSession);
    Control::firstFrame(gameSession);
    click(editorSession, 1);
    Control::packet(editorSession, {7,7,0,'a',0xe8,0xbf,0x9c,0xe7,0xa8,0x8b});
    CHECK(line() == "text-ok");
    click(gameSession, 1);
    CHECK(line() == "click 320 180");
    Control::packet(gameSession, {5,0,0,4,'K','e','y','D'});
    CHECK(line() == "start 40");
    // 游戏仍持续移动时，另一个会话和本地对照窗口应能各自处理不同输入。
    CHECK(PostMessageW(b.window, WM_APP + 4, 0, 0));
    CHECK(line() == "local-ok");
    Control::packet(editorSession, {7,1,0,'B'});
    CHECK(line() == "concurrent-ok");
    Sleep(120);
    Control::close(gameSession);
    auto released = line();
    CHECK(released.starts_with("stop ") && released != "stop 40");
    CHECK(SetWindowPos(b.window, nullptr, 75, 90, 800, 480, SWP_NOACTIVATE | SWP_NOZORDER));
    Session next(rtc, b, 60, 4000000);
    Control::firstFrame(next);
    click(next, 3);
    CHECK(line() == "click 400 240");
    click(next, 5);
    CHECK(line() == "double");
    // 左右 Shift 需独立跟踪：先释放左键，右键仍修饰本次鼠标点击。
    Control::packet(next, {5,0,0,9,'S','h','i','f','t','L','e','f','t'});
    Control::packet(next, {5,0,0,10,'S','h','i','f','t','R','i','g','h','t'});
    Control::packet(next, {6,0,0,9,'S','h','i','f','t','L','e','f','t'});
    Control::packet(next, {2,0,2,0,128,0,128,7,0,0,0});
    Control::packet(next, {3,0,2,0,128,0,128,8,0,0,0});
    CHECK(line() == "right-shift");
    Control::packet(next, {6,0,0,10,'S','h','i','f','t','R','i','g','h','t'});
    CHECK(PostMessageW(b.window, WM_APP + 3, FALSE, 0));
    CHECK(line() == "disabled");
    click(next, 9);
    Control::packet(next, {5,0,0,4,'K','e','y','D'});
    Control::packet(next, {6,0,0,4,'K','e','y','D'});
    CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0));
    CHECK(line() == "enabled");
    click(next, 11);
    CHECK(line() == "click 400 240");
    CHECK(PostMessageW(b.window, WM_APP + 5, 0, 0));
    UINT_PTR container = 0;
    CHECK(std::sscanf(line().c_str(), "renderer %llu", &container) == 1 && container);
    HWND parent = reinterpret_cast<HWND>(container);
    CHECK(b.target->contains(parent));
    // 表面归测试进程所有，不是授权窗口的进程。只能将不可交互的整块覆盖层
    // 视作渲染内容，活动跨进程控件和局部禁用控件必须拒绝命中。
    HWND overlay = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
        0, 0, 640, 360, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK(overlay && !b.target->contains(overlay));
    CHECK(!b.target->hasEmbeddedSurface());
    click(next, 13);
    EnableWindow(overlay, FALSE);
    CHECK(SetWindowPos(overlay, nullptr, 0, 0, 550, 350, SWP_NOACTIVATE | SWP_NOZORDER));
    CHECK(!b.target->embeddedSurface(parent, overlay));
    click(next, 15);
    CHECK(SetWindowPos(overlay, nullptr, 0, 0, 640, 360, SWP_NOACTIVATE | SWP_NOZORDER));
    CHECK(b.target->hasEmbeddedSurface() && !a.target->hasEmbeddedSurface());
    CHECK(b.target->embeddedSurface(parent, overlay));
    click(next, 17);
    CHECK(line() == "render-click 360 180");
    Control::packet(next, {5,0,0,4,'K','e','y','D'});
    Control::packet(next, {6,0,0,4,'K','e','y','D'});
    CHECK(line() == "render-down" && line() == "render-up");
    MSG unexpected{};
    CHECK(!PeekMessageW(&unexpected, overlay, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE));
    CHECK(!PeekMessageW(&unexpected, overlay, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE));
    CHECK(DestroyWindow(overlay));
    CHECK(!b.target->hasEmbeddedSurface());
    CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0));
    for (int i = 0; i < 100 && a.target->valid(); ++i) Sleep(10);
    CHECK(!a.target->valid() && b.target->valid());
    click(editorSession, 5);
    CHECK(PostMessageW(b.window, WM_CLOSE, 0, 0));
    CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
    CHECK(!b.target->valid());
    return 0;
}
