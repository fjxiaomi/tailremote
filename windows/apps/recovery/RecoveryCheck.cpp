#include "RecoveryCheck.h"
#include "../Launcher.h"
#include "media/DesktopSync.h"
#include <commctrl.h>

namespace tv::apps {
namespace {
const wchar_t* stepText(RecoveryTrace::Step step) {
    using Step = RecoveryTrace::Step;
    switch (step) {
    case Step::Rdp: return L"已记录 RDP 基线。请由机主手动断开，不要注销。";
    case Step::Disconnected: return L"原会话已断开。仅限机主在安全现场验证能否恢复原 Windows 登录。";
    case Step::Console: return L"原会话已在控制台解锁。请在手机原 Apps 页面重新连接，操作原应用并确认画面变化。";
    case Step::Streaming: return L"已观察到原窗口的输入和后续新帧。请人工核实手机显示及操作结果，再由机主锁屏。";
    case Step::Relocked: return L"已观察到重新锁屏。请核对手机画面与操作结果；本次检查不代表已支持远程解锁。";
    case Step::Invalid: return L"原会话、进程、窗口或共享已改变，本次记录无效。";
    case Step::Timeout: return L"15 分钟内未完成，已停止记录。请由机主检查并恢复安全状态。";
    default: return L"尚未记录。";
    }
}
}

bool RecoveryCheck::show(HWND owner, const AppServer& server, const std::unique_ptr<ShareWorker>& worker, size_t row) {
    if (window_) { ShowWindow(window_, SW_SHOW); return true; }
    server_ = &server;
    worker_ = &worker;
    row_ = row;
    trace_ = {};
    history_.clear();
    layout_ = {};
    nextLayoutCheck_ = 0;
    events_ = {};
    device_ = {};
    requireDevice_ = false;
    consoleAt_ = promptedGeneration_ = 0;
    HWND dialog = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_RECOVERY_CHECK), owner,
                                     proc, reinterpret_cast<LPARAM>(this));
    if (!dialog || !window_) return false;
    ShowWindow(dialog, SW_SHOW);
    return true;
}

void RecoveryCheck::append(const wchar_t* text) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[24]{};
    swprintf_s(stamp, L"%02u:%02u:%02u  ", now.wHour, now.wMinute, now.wSecond);
    history_ += stamp;
    history_ += text;
    history_ += L"\r\n";
    SetDlgItemTextW(window_, IDC_CHECK_TRACE, history_.c_str());
    SendDlgItemMessageW(window_, IDC_CHECK_TRACE, EM_SETSEL, history_.size(), history_.size());
    SendDlgItemMessageW(window_, IDC_CHECK_TRACE, EM_SCROLLCARET, 0, 0);
}

void RecoveryCheck::close() {
    if (auto* w = worker_->get()) {
        if (auto* activity = w->activity(row_)) {
            device_.cancel(activity->device, true);
            activity->observing = false;
        }
    }
    if (setup_) CloseHandle(setup_);
    setup_ = nullptr;
    original_.reset();
    game_.reset();
    window_ = nullptr;
}

void RecoveryCheck::checkDisplays(bool console, bool rdp, ULONGLONG now) {
    if (!console) {
        nextLayoutCheck_ = 0;
        layout_ = {};
        SetDlgItemTextW(window_, IDC_CHECK_LAYOUT, rdp ? L"显示输出：RDP 虚拟桌面，未核对本机显示器。" :
                        L"显示输出：等待原会话成为已解锁的物理控制台。");
        return;
    }
    if (now < nextLayoutCheck_) return;
    nextLayoutCheck_ = now + 2000;
    auto current = recovery::DisplayTopology::read();
    const bool first = layout_.surfaces.empty();
    const bool changed = current != layout_;
    if (current.surfaces.empty()) {
        SetDlgItemTextW(window_, IDC_CHECK_LAYOUT, L"显示输出：无法核对全部显示器，不能据此认定显示覆盖有效。");
        if (trace_.active() && (!first || trace_.step() == RecoveryTrace::Step::Disconnected)) append(L"显示输出未能核实。");
    } else {
        auto label = L"显示输出：" + std::to_wstring(current.outputs.size()) + L" 路活动输出，" +
                     std::to_wstring(current.surfaces.size()) + L" 个桌面区域（仅检查，未遮挡）";
        SetDlgItemTextW(window_, IDC_CHECK_LAYOUT, label.c_str());
        if (trace_.active() && changed) {
            append(label.c_str());
            for (const auto& s : current.surfaces) {
                const auto& r = s.bounds;
                wchar_t line[128]{};
                swprintf_s(line, L"%s  (%ld, %ld) 至 (%ld, %ld)，%u DPI",
                           s.primary ? L"主屏" : L"副屏", r.left, r.top, r.right, r.bottom, s.dpi);
                append(line);
            }
        }
    }
    layout_ = std::move(current);
}

void RecoveryCheck::updateGuard(DWORD session, bool interactive) {
    if (setup_ && WaitForSingleObject(setup_, 0) == WAIT_OBJECT_0) {
        DWORD code{};
        if (!GetExitCodeProcess(setup_, &code)) code = GetLastError();
        CloseHandle(setup_);
        setup_ = nullptr;
        if (code) append((L"会话监护操作未完成，Windows 错误码：" + std::to_wstring(code)).c_str());
        else append(L"已完成本机监护设置，未开启远程登录。");
    }
    using Availability = guard::Availability;
    const auto status = guard::query(session, events_);
    const bool available = events_.valid(session, GetTickCount64());
    const bool editable = interactive && !trace_.active() && !setup_ && !prompting_;
    const auto label = setup_ ? L"会话监护：正在应用设置…" : status == Availability::Missing ? L"会话监护：未安装（可选）" :
        status == Availability::Stopped ? L"会话监护：已停止" : status == Availability::Unknown ? L"会话监护：无法查询" :
        available ? L"会话监护：已连接，仅记录会话事件" : L"会话监护：未取得当前会话数据";
    SetDlgItemTextW(window_, IDC_GUARD_STATE, label);
    SetDlgItemTextW(window_, IDC_GUARD_ENABLE, status == Availability::Missing ? L"安装并启动" : L"启动");
    EnableWindow(GetDlgItem(window_, IDC_GUARD_ENABLE), editable && (status == Availability::Missing || status == Availability::Stopped));
    EnableWindow(GetDlgItem(window_, IDC_GUARD_REMOVE), editable && (status == Availability::Running || status == Availability::Stopped));
}

void RecoveryCheck::updateDevice(LocalActivity* activity, DevicePairing::Context c, int action) {
    using Phase = DevicePairing::Phase;
    if (!activity) device_ = {};
    const auto now = GetTickCount64();
    const auto previous = device_.phase();
    if (activity) device_.update(activity->device, c, now);
    if (activity && previous == Phase::Recovery && device_.phase() == Phase::Paired &&
        activity->device.notice().kind == DevicePort::Kind::Recognized) append(L"恢复页已核验原手机页面，未发起 Windows 登录。");
    const bool beforeConsole = trace_.step() == RecoveryTrace::Step::Rdp || trace_.step() == RecoveryTrace::Step::Disconnected;
    if (activity && requireDevice_ && beforeConsole && !recoveryIssued_ && c.recoverable && device_.paired()) {
        recoveryIssued_ = device_.beginRecovery(activity->device, c, now);
    }
    const auto desktop = checkThreadInputDesktop();
    const bool canManage = activity && c.eligible() && !setup_ && !prompting_ && desktop.attachedToInput && !desktop.isSecure;
    const bool inCheck = trace_.active();
    if (canManage && action == IDC_DEVICE_CANCEL && (!inCheck || device_.pending())) {
        device_.cancel(activity->device, !device_.pending());
    } else if (canManage && action == IDC_DEVICE_REQUEST && (!inCheck || requireDevice_)) {
        if (device_.phase() == Phase::Compare && !inCheck) {
            const auto tag = device_.fingerprint();
            const auto question = L"请在手机上核对这三组字符：\n\n" + std::wstring(tag.begin(), tag.end()) +
                L"\n\n仅当手机由你掌握且字符完全相同时才确认。配对只用于本次检查，不授予 Windows 登录权限。";
            prompting_ = true;
            const auto answer = MessageBoxW(window_, question.c_str(), L"确认机主页面", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2);
            prompting_ = false;
            // 询问期间可能经历断开、接管或工作进程更换，禁止跨消息循环使用旧映射。
            auto* worker = worker_->get();
            auto* latest = worker ? worker->activity(row_) : nullptr;
            const auto control = latest ? latest->read() : std::nullopt;
            const auto state = currentProcessSessionState();
            const auto at = GetTickCount64();
            const auto input = checkThreadInputDesktop();
            const DevicePairing::Context current{worker ? worker->pid() : 0, control && control->live(at) ? control->generation : 0,
                state.id, state.logonTime, input.attachedToInput && !input.isSecure &&
                state.windowMode({}) == WindowSessionMode::Interactive};
            if (latest && (answer != IDYES || !device_.approve(latest->device, current, at, tag)))
                device_.cancel(latest->device, true);
            return;
        }
        if (!device_.pending() && !device_.begin(activity->device, c, now)) append(L"未能发起手机验证，请检查连接。");
    }
    // 只在原登录已回到控制台后发起一次复核，拒绝和超时后不自动重试。
    if (canManage && requireDevice_ && trace_.step() == RecoveryTrace::Step::Console &&
        device_.paired() && !device_.pending() && promptedGeneration_ != c.generation) {
        promptedGeneration_ = c.generation;
        device_.begin(activity->device, c, now);
    }
    const auto phase = device_.phase();
    const auto& tag = device_.fingerprint();
    std::wstring label = phase == Phase::Idle ? L"机主页面：未配对（可选）" :
        phase == Phase::Recovery ? L"等待原手机在恢复页核验" :
        phase == Phase::Pairing ? L"请在当前手机页面确认配对" : phase == Phase::Checking ? L"请在原手机页面确认验证" :
        phase == Phase::Compare ? L"核对：" : phase == Phase::Verified ? L"已核验：" : L"已配对：";
    if (!device_.pending() || phase == Phase::Compare) label.append(tag.begin(), tag.end());
    SetDlgItemTextW(window_, IDC_DEVICE_STATE, label.c_str());
    SetDlgItemTextW(window_, IDC_DEVICE_REQUEST, phase == Phase::Compare ? L"核对并确认" : device_.paired() ? L"验证手机" : L"配对手机");
    SetDlgItemTextW(window_, IDC_DEVICE_CANCEL, device_.pending() ? L"取消" : L"解除配对");
    EnableWindow(GetDlgItem(window_, IDC_DEVICE_REQUEST), canManage && (!device_.pending() || phase == Phase::Compare) &&
                 (!inCheck || (requireDevice_ && trace_.step() == RecoveryTrace::Step::Console && !device_.verified(c))));
    EnableWindow(GetDlgItem(window_, IDC_DEVICE_CANCEL), canManage && (device_.pending() || (device_.paired() && !inCheck)));
}

void RecoveryCheck::update(bool begin, int deviceAction) {
    using Step = RecoveryTrace::Step;
    const auto state = currentProcessSessionState();
    const auto console = WTSGetActiveConsoleSessionId();
    using Protocol = RecoveryTrace::Protocol;
    const auto client = currentClientProtocol();
    const auto protocol = client == WTS_PROTOCOL_TYPE_RDP ? Protocol::Rdp :
                          client == WTS_PROTOCOL_TYPE_CONSOLE ? Protocol::Console : Protocol::Unknown;
    const bool interactive = state.windowMode({}) == WindowSessionMode::Interactive;
    const bool rdp = interactive && protocol == Protocol::Rdp;
    updateGuard(state.id, interactive);
    const auto session = state.id ? std::to_wstring(state.id) : L"未知";
    const auto physical = console != WTS_CURRENT_SESSION ? std::to_wstring(console) : L"未知";
    const auto header = std::wstring(L"Apps 当前会话：") + session +
        (state.connection == WTSDisconnected ? L"（已断开）" : rdp ? L"（RDP）" : state.locked() ? L"（锁屏）" : L"") +
        L"    物理控制台：" + physical + (state.id && console != state.id ? L"（不同）" : L"");
    SetDlgItemTextW(window_, IDC_CHECK_STATE, header.c_str());

    auto* worker = worker_->get();
    auto* activity = worker ? worker->activity(row_) : nullptr;
    const Share* share = row_ < server_->size() ? &server_->item(row_) : nullptr;
    if (activity) activity->observing = true;
    const auto observed = activity ? activity->read() : std::nullopt;
    const auto sample = observed ? observed->window : WindowActivity{};
    const bool linked = observed && observed->live(GetTickCount64());
    const DevicePairing::Context context{worker ? worker->pid() : 0, linked ? observed->generation : 0,
        state.id, state.logonTime, interactive && share && share->valid(),
        share && share->valid() && !interactive && (state.connection == WTSDisconnected || (state.locked() && state.connection == WTSActive))};
    // 发布中断的样本不能误判为换人。等下一次完整样本，再核验连接代次。
    if (!activity || observed) updateDevice(activity, context, deviceAction);
    if (deviceAction) return;
    const auto target = share ? share->target_ : nullptr;
    const auto now = GetTickCount64();
    const bool fresh = sample.frameAt && sample.frameAt <= now && now-sample.frameAt <= 10000;
    std::wstring info = L"请在主面板中选定共享项后重新打开检查。";
    if (share) {
        info = L"应用：" + std::wstring(share->id().begin(), share->id().end());
        info += !linked ? L"    尚未控制" : fresh ? L"    已连接，有近期采集帧" : L"    已连接，等待画面更新";
        if (target->hostsGames()) info += sample.game ? L"    游戏已合成" : L"    等待游戏画面";
    }
    SetDlgItemTextW(window_, IDC_CHECK_TARGET, info.c_str());
    checkDisplays(interactive && protocol == Protocol::Console && console == state.id, rdp, now);
    const bool confirmed = IsDlgButtonChecked(window_, IDC_CHECK_CONFIRM) == BST_CHECKED;
    const wchar_t* issue = setup_ || prompting_ ? L"请等待监护设置完成。" :
        device_.pending() ? L"请先完成或取消手机配对和验证。" :
        device_.paired() && !device_.verified(context) ? L"请先核验原手机页面或解除配对。" :
        !rdp ? L"需在已解锁的原 RDP 会话内开始检查。" :
        state.logonTime <= 0 ? L"无法确认 Windows 登录实例，不能开始检查。" :
        !share || !activity ? L"请先选中窗口并开始共享，再打开恢复检查。" :
        !linked || !fresh ? L"请先从手机控制该应用并确认画面有更新。" :
        target->hostsGames() && !sample.game ? L"请先显示并控制目标游戏，以便固定原游戏身份。" :
        !confirmed ? L"请确认下方安全条件。记录过程中不要更换游戏、停止共享或关闭检查窗口。" : nullptr;
    if (begin && !issue && !trace_.active()) {
        auto game = target->followsClients() ? target->withHostedGame() : target->gameLayer() ? target : nullptr;
        RECT a{}, b{};
        if (!target->valid() || (target->hostsGames() && (!game || !game->gameFrame(a, b) || game->gameInput() != sample.game))) {
            issue = L"原游戏或窗口已变化，请确认后重试。";
        } else if (trace_.start({now, state.id, console, state.logonTime, protocol, false, interactive, false,
                                 true, linked, sample.frameAt, sample.inputAt})) {
            requireDevice_ = device_.paired();
            recoveryIssued_ = false;
            consoleAt_ = promptedGeneration_ = 0;
            original_ = target;
            game_ = std::move(game);
            workerPid_ = worker->pid();
            history_.clear();
            const auto main = target->binding().main;
            auto identity = L"会话 " + session + L"，应用 PID " + std::to_wstring(main.pid) + L"，窗口 " +
                            std::to_wstring(UINT_PTR(main.window));
            if (game_) identity += L"，游戏 PID " + std::to_wstring(game_->gamePid()) + L"，窗口 " +
                                   std::to_wstring(UINT_PTR(game_->gameInput()));
            append(identity.c_str());
            if (requireDevice_) append(L"已绑定本次手机页面，回到控制台后将重新验证。");
            append(stepText(Step::Rdp));
        }
    }
    if (trace_.active()) {
        const bool original = activity && (!requireDevice_ || device_.paired()) && worker->pid() == workerPid_ && target && target == original_.lock() &&
                              target->valid() && (!game_ || (game_->valid() && (!sample.game || game_->gameInput() == sample.game)));
        RECT a{}, b{};
        const bool sameGame = !game_ || (sample.game == game_->gameInput() && game_->gameFrame(a, b));
        const auto old = trace_.step();
        const bool deviceReady = !requireDevice_ || (device_.verified(context) && device_.verifiedAt() > consoleAt_ &&
            sample.inputAt > device_.verifiedAt());
        const auto step = trace_.observe({now, state.id, console, state.logonTime, protocol,
            state.connection == WTSDisconnected, interactive, state.locked(), original,
            linked && sameGame && deviceReady, sample.frameAt, sample.inputAt, events_.detached, events_.attached});
        if (old != step) {
            if (step == Step::Console) {
                consoleAt_ = now;
                promptedGeneration_ = 0;
                if (requireDevice_ && activity) device_.cancel(activity->device, false);
            }
            const auto summary = L"会话 " + session + L" / 控制台 " + physical + L"  " + stepText(step);
            append(summary.c_str());
        }
        if (!trace_.active()) {
            game_.reset();
            CheckDlgButton(window_, IDC_CHECK_CONFIRM, BST_UNCHECKED);
        }
    }
    const bool idle = trace_.step() == Step::Idle;
    const bool permit = IsDlgButtonChecked(window_, IDC_CHECK_CONFIRM) == BST_CHECKED;
    SetDlgItemTextW(window_, IDC_CHECK_PHASE, idle ? (issue ? issue : L"准备就绪。点击开始记录后再手动进行验证。") : stepText(trace_.step()));
    EnableWindow(GetDlgItem(window_, IDC_CHECK_START), !issue && !trace_.active() && permit);
    EnableWindow(GetDlgItem(window_, IDC_CHECK_CONFIRM), !trace_.active());
}

INT_PTR CALLBACK RecoveryCheck::proc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* self = reinterpret_cast<RecoveryCheck*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        self = reinterpret_cast<RecoveryCheck*>(l);
        if (!SetPropW(window, WindowTarget::localOnly, HANDLE(1))) { DestroyWindow(window); return TRUE; }
        self->window_ = window;
        SetWindowLongPtrW(window, DWLP_USER, l);
        for (int id : {IDC_GUARD_ENABLE, IDC_GUARD_REMOVE}) SendDlgItemMessageW(window, id, BCM_SETSHIELD, 0, TRUE);
        self->update(false);
        if (!SetTimer(window, 1, 500, nullptr)) DestroyWindow(window);
        return TRUE;
    }
    if (!self) return FALSE;
    // 等本次显示模式切换完成再重读，避免在系统广播期间阻塞显示驱动。
    if (msg == WM_DISPLAYCHANGE || msg == WM_DPICHANGED || msg == WM_POWERBROADCAST) self->nextLayoutCheck_ = 0;
    if (msg == WM_TIMER && w == 1) { self->update(false); return TRUE; }
    if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDC_DEVICE_REQUEST || LOWORD(w) == IDC_DEVICE_CANCEL)) {
        const auto button = GetDlgItem(window, LOWORD(w));
        if (button && HWND(l) == button && IsWindowEnabled(button) && !self->prompting_) self->update(false, LOWORD(w));
        return TRUE;
    }
    if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDC_GUARD_ENABLE || LOWORD(w) == IDC_GUARD_REMOVE)) {
        const auto button = GetDlgItem(window, LOWORD(w));
        if (!self->prompting_ && !self->setup_ && !self->trace_.active() && button && HWND(l) == button && IsWindowEnabled(button)) {
            self->prompting_ = true;
            self->setup_ = guard::requestChange(window, LOWORD(w) == IDC_GUARD_ENABLE);
            self->prompting_ = false;
            if (!self->setup_) self->append(L"未启动设置：操作已取消，或当前桌面不支持管理员确认。");
            self->update(false);
        }
        return TRUE;
    }
    if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDC_CHECK_CONFIRM || LOWORD(w) == IDC_CHECK_START)) {
        self->update(LOWORD(w) == IDC_CHECK_START);
        return TRUE;
    }
    if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) { DestroyWindow(window); return TRUE; }
    if (msg == WM_DESTROY) { KillTimer(window, 1); self->close(); return TRUE; }
    return FALSE;
}
}
