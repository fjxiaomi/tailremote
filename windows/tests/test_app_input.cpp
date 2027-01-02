#include "rtc/Session.h"
#include "../apps/AppServer.h"
#include "media/DesktopSync.h"
#include <roapi.h>
#include <mmsystem.h>
#include <cstdio>
#include <latch>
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
    static void channel(Session& s, const char* label) { Session::onDataChannelOpenCb(&s, label); }
    static auto holdVideo(Session& s) { return std::unique_lock(s.videoMutex_); }
    static void online(Session& s) {
        s.connected_ = true;
        channel(s, "input");
        s.connectedAtMs_ = GetTickCount64();
    }
    static void firstFrame(Session& s) {
        if (!s.connected_) online(s);
        s.windowReadyGeneration_ = s.stats->windowGeneration.load();
    }
    // 真实编码回调仅在该代输出关键帧后标记；不连接外部控制端，不将包发送出进程。
    static void acceptPacket(Session& s, const EncodedPacket& p, uint64_t generation) {
        if (p.key && p.data && p.size && generation == s.stats->windowGeneration.load())
            s.windowReadyGeneration_ = generation;
    }
    static bool ready(Session& s) {
        std::lock_guard lock(s.windowStateMutex_);
        return !s.restore_.pending() && s.windowReadyGeneration_.load() == s.stats->windowGeneration.load();
    }
    // 只移动测试会话的计时起点，验证超时路径不需要真的锁住测试者的电脑。
    static void silentFor(Session& s, uint64_t ms) {
        s.connectedAtMs_ = s.windowChangedAt_ = GetTickCount64() - ms;
        s.stats->windowFrameAt = 0;
    }
    static void close(Session& s) { s.closeSession(); }
};
}

namespace tv::apps {
// 仅替代网络握手。候选提交、租约撤销、心跳和输入投递均走真实共享项代码。
struct AppShareTestAccess {
    static void attach(Share& share, LocalActivity& status, std::unique_ptr<Session> initial) {
        share.activity_ = &status;
        share.session_ = std::move(initial);
        share.generation_ = 1;
        share.lease_ = "old";
        share.publishControl();
    }
    static void reserve(Share& share, std::unique_ptr<Session> candidate) {
        share.pending_ = std::move(candidate);
        share.pendingLease_ = "new";
        share.deadline_ = GetTickCount64() + 12000;
    }
    static auto holdSession(Share& share) { return std::unique_lock(share.mutex_); }
    static unsigned failures(const Share& share) { return share.attempts_; }
    static bool pending(Share& share) { return bool(share.pending_); }
    static void tick(Share& share, const ProcessSessionState& state, bool timeout = false) {
        share.advanceTakeover(state, timeout ? share.deadline_ : GetTickCount64());
    }
};
}

using namespace tv;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 用子进程的两个真实 HWND 检查授权边界；无须采集桌面，也不依赖浏览器和 GPU。
int wmain(int argc, wchar_t** argv) {
    // 不实际操作 Windows 登录状态。仅在最初授权的 RDP 会话中接受断开，且不能靠 UNLOCK 标志放行。
    using Mode = WindowSessionMode;
    const WindowAccess lockOnly{true}, remote{true, 7};
    const ProcessSessionState unlocked{WTS_SESSIONSTATE_UNLOCK, WTSActive, 7};
    const ProcessSessionState locked{WTS_SESSIONSTATE_LOCK, WTSActive, 7};
    const ProcessSessionState consoleLock{WTS_SESSIONSTATE_LOCK, WTSDisconnected, 7, true};
    const ProcessSessionState detached{WTS_SESSIONSTATE_LOCK, WTSDisconnected, 7};
    const ProcessSessionState detachedOpen{WTS_SESSIONSTATE_UNLOCK, WTSDisconnected, 7};
    const ProcessSessionState other{WTS_SESSIONSTATE_LOCK, WTSDisconnected, 8};
    const ProcessSessionState unknown{-1, WTSDisconnected, 7};
    const ProcessSessionState ended{WTS_SESSIONSTATE_LOCK, WTSDown, 7};
    CHECK(unlocked.windowMode({}) == Mode::Interactive && unlocked.windowMode(remote) == Mode::Interactive);
    CHECK(locked.windowMode({}) == Mode::Unavailable && locked.windowMode(lockOnly) == Mode::Locked);
    CHECK(consoleLock.windowMode(lockOnly) == Mode::Locked && consoleLock.windowMode({}) == Mode::Unavailable);
    CHECK(detached.windowMode(lockOnly) == Mode::Unavailable && detachedOpen.windowMode({}) == Mode::Unavailable);
    CHECK(detached.windowMode(remote) == Mode::RdpDisconnected && detachedOpen.windowMode(remote) == Mode::RdpDisconnected);
    CHECK(other.windowMode(remote) == Mode::Unavailable && unknown.windowMode(remote) == Mode::Unavailable);
    CHECK(ended.windowMode(remote) == Mode::Unavailable && ProcessSessionState{}.windowMode(remote) == Mode::Unavailable);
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
    const bool readback = argc == 3 && !wcscmp(argv[2], L"--window-readback");
    const bool paint = argc == 3 && !wcscmp(argv[2], L"--window-paint");
    const bool paintRate = argc == 3 && !wcscmp(argv[2], L"--paint-rate");
    const bool paintHosted = argc == 3 && !wcscmp(argv[2], L"--paint-hosted");
    const bool retry = argc == 3 && !wcscmp(argv[2], L"--retry");
    const bool takeover = argc == 3 && !wcscmp(argv[2], L"--takeover");
    const bool restore = argc == 3 && !wcscmp(argv[2], L"--restore");
    const bool restoreMedia = argc == 3 && !wcscmp(argv[2], L"--restore-media");
    const bool sdl = argc == 3 && !hosted && !iced && !follow && !readback && !paint && !paintHosted && !paintRate && !restore && !restoreMedia && !takeover && !retry;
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
    if (hosted || paintHosted || paintRate) command += L" --workbench";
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
    // 只标记当前子进程的测试窗口，验证另一面板无法绑定机主审批界面，旧授权也不能继续使用。
    CHECK(SetPropW(a.window, WindowTarget::localOnly, HANDLE(1)));
    CHECK(!WindowTarget::bindForShare(a.window) && !a.target->valid());
    CHECK(RemovePropW(a.window, WindowTarget::localOnly) && a.target->valid());
    CHECK(!a.target->contains(b.window) && !b.target->contains(a.window));
    if (retry) {
        using Access = apps::AppShareTestAccess;
        apps::LocalActivity status;
        apps::Share share("game", b.target, lockOnly);
        CHECK(share.setCode("fixture-test-only"));
        std::atomic_bool stopping{false};
        auto offer = [&](bool correct) {
            http::Request req;
            req.body = correct ? R"({"code":"fixture-test-only","sdp":""})" : R"({"code":"bad","sdp":""})";
            http::Response res;
            share.connect(rtc, "127.0.0.1", req, res, stopping);
            return res;
        };
        {
            // 真实持锁模拟旧会话清理。空 SDP 必须到达协商校验；不需要网络对端或真实切断 RDP。
            std::latch held(1);
            std::jthread busy([&](std::stop_token stop) {
                auto lock = Access::holdSession(share);
                held.count_down();
                while (!stop.stop_requested()) Sleep(5);
            });
            held.wait();
            CHECK(offer(false).status == 403 && Access::failures(share) == 1);
            const auto waiting = offer(true);
            CHECK(waiting.status == 503 && Access::failures(share) == 0);
            CHECK(waiting.headers.contains("Retry-After") && waiting.headers.contains("X-App-Window-State"));
        }
        {
            std::latch held(1);
            std::jthread brief([&] {
                auto lock = Access::holdSession(share);
                held.count_down();
                Sleep(120);
            });
            held.wait();
            CHECK(offer(true).status == 400 && Access::failures(share) == 0);
        }
        // 直接阻塞旧编码器回收，确保新请求不受驱动清理影响。只锁住本测试创建的会话。
        auto old = std::make_unique<Session>(rtc, b, 30, 4000000);
        Control::online(*old);
        auto paused = Control::holdVideo(*old);
        Access::attach(share, status, std::move(old));
        share.stop();
        CHECK(!status.read()->generation && offer(true).status == 400);
        paused.unlock();
        for (int i = 0; i < 8; ++i) CHECK(offer(false).status == 403);
        auto limited = offer(true);
        CHECK(limited.status == 429 && limited.headers.contains("Retry-After"));
        CHECK(!limited.headers.contains("X-App-Window-State") && !limited.headers.contains("X-App-Recovery"));
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (takeover) {
        using Access = apps::AppShareTestAccess;
        apps::LocalActivity status;
        apps::Share share("game", b.target, {});
        auto revoke = [&](const char* lease) {
            http::Request req;
            req.headers["x-app-lease"] = lease;
            http::Response res;
            share.disconnect(req, res);
            return res.status;
        };
        auto initial = std::make_unique<Session>(rtc, b, 30, 4000000);
        CHECK(initial->valid());
        Control::channel(*initial, "mouse");
        Control::channel(*initial, "other");
        CHECK(!initial->controlConnected());
        Control::firstFrame(*initial);
        Control::packet(*initial, {5,0,0,4,'K','e','y','D'});
        CHECK(line() == "start 40");
        Access::attach(share, status, std::move(initial));
        const auto first = status.read();
        CHECK(first && first->generation == 1 && first->live(GetTickCount64()));
        CHECK(!first->live(first->heartbeat + 5000));
        // 只有当前控制租约才能回复本机挑战。测试值不进行签名校验，面板另有 CNG 互操作用例。
        const auto respond = [&](const char* lease, const std::string& nonce) {
            http::Request req;
            req.headers["x-app-lease"] = lease;
            req.body = R"({"nonce":")" + nonce + R"(","key":"","signature":""})";
            http::Response res;
            share.deviceReply(req, res);
            return res.status;
        };
        status.observing = true;
        const std::string nonce(64, 'a');
        CHECK(respond("old", nonce) == 403);
        status.device.send({apps::DevicePort::Kind::Pair, 1, GetTickCount64()+5000, nonce});
        CHECK(respond("new", nonce) == 403 && respond("old", "other") == 403);
        CHECK(respond("old", nonce) == 202 && respond("old", nonce) == 403);
        CHECK(status.device.reply().generation == 1 && status.device.reply().nonce == nonce);
        status.device.send({});
        // 异常中止、超时以及用户取消候选都不应移除原控制者或发出松键。
        for (int i = 0; i < 3; ++i) {
            auto candidate = std::make_unique<Session>(rtc, b, 30, 4000000);
            CHECK(candidate->reserveWindowControl());
            if (i == 2) Control::close(*candidate);
            Access::reserve(share, std::move(candidate));
            if (i == 0) CHECK(revoke("new") == 204);
            else Access::tick(share, unlocked, i == 1);
            CHECK(!Access::pending(share) && status.read()->generation == 1);
        }
        auto next = std::make_unique<Session>(rtc, b, 30, 4000000);
        auto& replacement = *next;
        CHECK(replacement.reserveWindowControl());
        Access::reserve(share, std::move(next));
        Access::tick(share, unlocked);
        CHECK(Access::pending(share) && status.read()->generation == 1);
        Control::firstFrame(replacement);
        CHECK(replacement.transportReady() && !replacement.controlConnected());
        Control::packet(replacement, {5,0,0,4,'K','e','y','D'});
        CHECK(PostMessageW(b.window, WM_APP+3, TRUE, 0) && line() == "enabled");
        Access::tick(share, unlocked);
        CHECK(!Access::pending(share) && replacement.controlConnected() && line().starts_with("stop "));
        CHECK(status.read()->generation == 2 && revoke("old") == 403 && revoke("invalid") == 403);
        // 交接前的画面不能放行新输入；收到新帧后再按下，退出必须释放。
        Control::packet(replacement, {5,0,0,4,'K','e','y','D'});
        CHECK(PostMessageW(b.window, WM_APP+3, TRUE, 0) && line() == "enabled");
        Control::firstFrame(replacement);
        Control::packet(replacement, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        CHECK(revoke("new") == 204 && line().starts_with("stop ") && !status.read()->generation);
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (restoreMedia) {
        // 真实走过最小化、WGC 取帧、软件编码和窗口消息输入。只替换最外层网络传输。
        CHECK(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
        struct Apartment { ~Apartment() { RoUninitialize(); } } apartment;
        auto source = b;
        source.windowReadback = true;
        ShowWindow(b.window, SW_SHOWMINNOACTIVE);
        CHECK(source.target->negotiationBounds(source.bounds));
        {
            Session session(rtc, source, 30, 4000000);
            std::atomic_bool failed{false};
            VideoPipeline pipeline(source, session.stats, VideoCodec::H264, H264Profile::Baseline, {}, 4000000,
                [&](const EncodedPacket& packet, uint32_t, uint64_t generation) {
                    Control::acceptPacket(session, packet, generation);
                }, {}, [&] { failed = true; });
            Control::online(session);
            auto waitForFrame = [&] {
                const auto generation = session.stats->windowGeneration.load();
                const auto until = GetTickCount64()+6500;
                while (GetTickCount64() < until && !failed) {
                    if (!session.syncWindowState(unlocked)) return false;
                    if (!IsIconic(b.window) && session.stats->windowGeneration.load() != generation &&
                        Control::ready(session) && session.windowActivity().frameAt) return true;
                    Sleep(45);
                }
                return false;
            };
            CHECK(waitForFrame());
            const auto baseline = session.windowActivity();
            CHECK(!baseline.inputAt);
            Control::packet(session, {5});
            CHECK(!session.windowActivity().inputAt);
            Sleep(30);
            Control::packet(session, {5,0,0,4,'K','e','y','D'});
            CHECK(line() == "start 40");
            const auto inputAt = session.windowActivity().inputAt;
            CHECK(inputAt > baseline.frameAt);
            for (int i = 0; i < 120 && session.windowActivity().frameAt <= inputAt; ++i) Sleep(20);
            CHECK(session.windowActivity().frameAt > inputAt);
            ShowWindow(b.window, SW_SHOWMINNOACTIVE);
            CHECK(waitForFrame() && line().starts_with("stop "));
            CHECK(!failed && session.windowActivity().frameAt > baseline.frameAt);
        }
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (restore) {
        // 只操作本次启动的夹具，不使用浏览器、桌面服务或真实 Windows 锁屏。
        const RECT before = b.bounds;
        ShowWindow(b.window, SW_SHOWMINNOACTIVE);
        CHECK(IsIconic(b.window));
        auto grant = WindowTarget::bindForShare(b.window);
        CHECK(grant && !WindowTarget::bind(b.window));
        auto target = WindowTarget::borrow(grant->binding());
        RECT rect{};
        CHECK(target && !target->frame(rect) && target->negotiationBounds(rect));
        Session session(rtc, b, 30, 4000000);
        CHECK(session.syncWindowState(unlocked) && IsIconic(b.window));
        Control::online(session);
        Control::firstFrame(session);
        if (currentProcessSessionState().locked()) {
            // 即使传入刚过期的解锁快照，真实锁屏下仍不可弹出或激活原窗口。
            CHECK(!session.syncWindowState(unlocked) && IsIconic(b.window));
            CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
            CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
            std::puts("PASS: 真实锁屏拒绝还原；正常和最大化还原需在交互桌面另测");
            return 0;
        }
        auto waitVisible = [&](bool expectZoomed) {
            const auto old = session.stats->windowGeneration.load();
            const auto until = GetTickCount64()+3500;
            while (GetTickCount64() < until) {
                if (!session.syncWindowState(unlocked)) return false;
                if (session.stats->windowGeneration.load() != old && !IsIconic(b.window) &&
                    !session.stats->windowMinimized && bool(IsZoomed(b.window)) == expectZoomed) return true;
                Sleep(30);
            }
            return false;
        };
        CHECK(waitVisible(false) && target->frame(rect) && EqualRect(&rect, &before));
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(PostMessageW(b.window, WM_APP+3, TRUE, 0) && line() == "enabled");
        Control::firstFrame(session);
        CHECK(session.syncWindowState(unlocked));
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        ShowWindow(b.window, SW_SHOWMINNOACTIVE);
        CHECK(waitVisible(false) && line().starts_with("stop "));
        Control::firstFrame(session);
        CHECK(session.syncWindowState(unlocked));
        ShowWindow(b.window, SW_SHOWMAXIMIZED);
        CHECK(IsZoomed(b.window));
        ShowWindow(b.window, SW_SHOWMINNOACTIVE);
        CHECK(IsIconic(b.window) && waitVisible(true));
        Control::firstFrame(session);
        CHECK(session.syncWindowState(unlocked));
        // 连续最小化必须限次，不能反复与本地操作争抢窗口。
        ShowWindow(b.window, SW_SHOWMINNOACTIVE);
        CHECK(!session.syncWindowState(unlocked) && IsIconic(b.window));
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        CHECK(!target->valid());
        return 0;
    }
    if (paintRate) {
        // 在独立工作台夹具中模拟 RDP 断开，只统计实际绘制并交给 H.264 编码器的帧，不计缓存重发。
        UINT_PTR layer{}, canvas{};
        CHECK(std::sscanf(line().c_str(), "hosted %llu %llu", &layer, &canvas) == 2);
        CHECK(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
        struct Apartment { ~Apartment() { RoUninitialize(); } } apartment;
        CHECK(timeBeginPeriod(1) == TIMERR_NOERROR);
        struct Clock { ~Clock() { timeEndPeriod(1); } } clock;
        constexpr int width = 1662, height = 952;
        CHECK(SetWindowPos(b.window, HWND_BOTTOM, 0, 0, width, height, SWP_NOACTIVATE | SWP_NOMOVE));
        auto source = b;
        source.target = b.target->withHostedGame();
        source.windowAccess = remote;
        CHECK(source.target && source.target->frame(source.bounds));
        CHECK(source.bounds.right-source.bounds.left == width && source.bounds.bottom-source.bounds.top == height);
        auto capture = Desktop::createPaintedWindow(source, detached, width, height);
        CHECK(capture);
        std::string name, error;
        std::atomic_int packets{};
        auto encoder = selectSoftwareEncoder(width, height, VideoCodec::H264, 30, 12000000, name, {}, &error);
        CHECK(encoder);
        encoder->setPacketCallback([&](const EncodedPacket& packet) { if (packet.size && packet.data) ++packets; });
        const auto begin = std::chrono::steady_clock::now();
        const auto end = begin + std::chrono::seconds(3);
        int frames = 0, minY = 255, maxY = 0;
        double encodeMs = 0;
        while (std::chrono::steady_clock::now() < end) {
            if (!capture->capture(16)) continue;
            const int y = capture->nv12Data()[180*width+320];
            minY = (std::min)(minY, y);
            maxY = (std::max)(maxY, y);
            const auto before = std::chrono::steady_clock::now();
            CHECK(encoder->encodeNv12(capture->nv12Data(), 3000LL * frames, !frames, &error));
            encodeMs += std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-before).count();
            ++frames;
        }
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
        CHECK(encoder->drain(1000, &error));
        encoder->setPacketCallback({});
        std::printf("paint+hosted %dx%d: %.2f capture FPS, %.2f encoded FPS, game luma %d..%d, %s\n",
                    width, height, frames/seconds, packets.load()/seconds, minY, maxY, name.c_str());
        std::printf("encode %.2f ms/frame\n", encodeMs/(std::max)(1,frames));
        CHECK(minY >= 61 && minY <= 63 && maxY >= 72 && maxY <= 74 && packets.load() > 0);
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (paintHosted) {
        // 独立承载进程和游戏子进程必须同时核验。仅看工作台背景成功并不代表能控制游戏。
        UINT_PTR layer{}, canvas{};
        CHECK(std::sscanf(line().c_str(), "hosted %llu %llu", &layer, &canvas) == 2);
        auto source = b;
        source.target = b.target->withHostedGame();
        source.windowAccess = remote;
        CHECK(source.target && source.target->gameLayer() == HWND(layer));
        auto capture = Desktop::createPaintedWindow(source, detached, 640, 360);
        CHECK(capture);
        int low = 255, high = 0;
        const auto until = GetTickCount64() + 4000;
        // 夹具红蓝两色按 BT.709 换算的亮度分别约为 73 和 62，必须各见一次。
        while (GetTickCount64() < until && high-low < 9) {
            if (!capture->capture(40)) continue;
            const int y = capture->nv12Data()[180*640+320];
            low = (std::min)(low, y);
            high = (std::max)(high, y);
        }
        std::printf("painted layer %d..%d status=%d\n", low, high, int(capture->paintStatus()));
        CHECK(low >= 61 && low <= 63 && high >= 72 && high <= 74);
        RECT area{};
        CHECK(source.target->inputGameArea(area) && !IsRectEmpty(&area));
        Session session(rtc, source, 30, 4000000);
        CHECK(session.syncWindowState(detached));
        Control::firstFrame(session);
        Control::packet(session, {2,0,0,0,128,0,128,1,0,0,0});
        Control::packet(session, {3,0,0,0,128,0,128,2,0,0,0});
        CHECK(line() == "render-click 180 110");
        capture.reset();
        CHECK(!source.target->inputGameArea(area));
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
    if (readback || paint) {
        // 这是可选的真实窗口采集检查，只使用夹具，不启动浏览器或改变 Windows 会话状态。
        // 不提供任何显示器适配器，验证断开 RDP 所选的窗口读回路径确实能看到按键带来的画面变化。
        CHECK(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
        struct Apartment { ~Apartment() { RoUninitialize(); } } apartment;
        auto source = b;
        source.windowReadback = true;
        source.windowAccess = remote;
        std::string error;
        CHECK(!Desktop::createPaintedWindow(source, unlocked, 640, 360));
        CHECK(!Desktop::createPaintedWindow(source, other, 640, 360));
        CHECK(!Desktop::createPaintedWindow(b, detached, 640, 360));
        auto capture = paint ? Desktop::createPaintedWindow(source, detached, 640, 360) : Desktop::create(source, &error);
        if (!capture) std::fprintf(stderr, "%s\n", error.c_str());
        CHECK(capture && capture->usesWindowReadback() && capture->width() == 640 && capture->height() == 360);
        auto paddle = [&](int minimum) {
            const auto until = GetTickCount64() + 4000;
            while (GetTickCount64() < until) {
                const auto result = capture->captureFrame(80, false, &error);
                if (result == CaptureResult::Timeout) continue;
                if (result != CaptureResult::Frame) return false;
                const auto row = capture->nv12Data() + 295 * 640;
                int x = 0;
                while (x < 640 && row[x] < 190) ++x;
                if (x >= minimum && x < 640) return true;
            }
            std::fprintf(stderr, "capture=%s status=%d\n", capture->captureMode(), int(capture->paintStatus()));
            return false;
        };
        Session session(rtc, source, 30, 4000000);
        CHECK(session.syncWindowState(detached) && paddle(40));
        Control::firstFrame(session);
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line() == "start 40" && paddle(65));
        CHECK(session.syncWindowState(unlocked) && line().starts_with("stop "));
        if (paint) {
            CHECK(PostMessageW(b.window, WM_APP + 10, TRUE, 0) && line() == "affinity-ok");
            const auto until = GetTickCount64() + 2000;
            while (capture->paintStatus() != WindowPaintStatus::Rejected && GetTickCount64() < until)
                CHECK(capture->captureFrame(50) == CaptureResult::Timeout);
            CHECK(capture->paintStatus() == WindowPaintStatus::Rejected);
            CHECK(PostMessageW(b.window, WM_APP + 10, FALSE, 0) && line() == "affinity-ok");
            CHECK(paddle(0));
        }
        CHECK(PostMessageW(a.window, WM_CLOSE, 0, 0) && PostMessageW(b.window, WM_CLOSE, 0, 0));
        CHECK(WaitForSingleObject(process.hProcess, 3000) == WAIT_OBJECT_0);
        return 0;
    }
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
    CHECK(!editorSession.syncWindowState(locked));
    // 模拟锁屏、锁屏中重连和解锁。旧首帧不能放行消息，已按下的键必须先向原窗口释放。
    {
        auto grant = b;
        grant.windowAccess = lockOnly;
        Session allowed(rtc, grant, 60, 4000000);
        Control::firstFrame(allowed);
        Control::packet(allowed, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        CHECK(allowed.syncWindowState(locked) && line().starts_with("stop "));
        click(allowed, 1);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        Control::firstFrame(allowed);
        CHECK(allowed.syncWindowState(locked));
        click(allowed, 3);
        CHECK(line() == "click 400 240");
        Control::silentFor(allowed, 3100);
        CHECK(allowed.syncWindowState(locked) && allowed.stats->refreshWindow.load());
        click(allowed, 5);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        allowed.stats->windowFrameAt = GetTickCount64();
        CHECK(allowed.syncWindowState(locked));
        Control::packet(allowed, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        CHECK(allowed.syncWindowState(unlocked) && line().starts_with("stop "));
        click(allowed, 7);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        Session reconnect(rtc, grant, 60, 4000000);
        CHECK(reconnect.syncWindowState(locked));
        Control::silentFor(reconnect, 8100);
        CHECK(!reconnect.syncWindowState(locked));
        CHECK(!reconnect.syncWindowState(detached));
    }
    {
        // 已锁屏再断开 RDP、重新连接到锁屏、回到原桌面都必须换代，不允许缓存旧帧放开输入。
        auto grant = b;
        grant.windowAccess = remote;
        Session session(rtc, grant, 30, 4000000);
        CHECK(session.syncWindowState(locked));
        Control::firstFrame(session);
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        CHECK(session.syncWindowState(detached) && line().starts_with("stop "));
        click(session, 1);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        Control::firstFrame(session);
        CHECK(session.syncWindowState(detachedOpen));
        // 模拟 WGC 等不到帧时的换代：切换中释放按键，空白帧和迟到的编码回调不得放行输入。
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        ++session.stats->windowGeneration;
        session.stats->windowPaint = WindowPaintStatus::Waiting;
        CHECK(session.syncWindowState(detachedOpen) && line().starts_with("stop "));
        click(session, 3);
        session.stats->windowPaint = WindowPaintStatus::GameEmpty;
        Control::firstFrame(session);
        click(session, 5);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        session.stats->windowPaint = WindowPaintStatus::Ready;
        // 连接已建立时 Waiting 会暂停输入，不能只改绘制标记就恢复；须有真实到帧并完成巡检。
        click(session, 6);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        session.stats->windowFrameAt = GetTickCount64();
        CHECK(session.syncWindowState(detachedOpen));
        click(session, 7);
        CHECK(line() == "click 400 240");
        CHECK(session.syncWindowState(locked));
        click(session, 9);
        CHECK(PostMessageW(b.window, WM_APP + 3, TRUE, 0) && line() == "enabled");
        CHECK(session.syncWindowState(unlocked));
        Control::firstFrame(session);
        Control::packet(session, {5,0,0,4,'K','e','y','D'});
        CHECK(line().starts_with("start "));
        CHECK(session.syncWindowState(detachedOpen) && line().starts_with("stop "));
        Session reconnect(rtc, grant, 30, 4000000);
        CHECK(reconnect.syncWindowState(detached));
        Control::silentFor(reconnect, 8100);
        CHECK(!reconnect.syncWindowState(detached));
        CHECK(!reconnect.syncWindowState(other));
    }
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
