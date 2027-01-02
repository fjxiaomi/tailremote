#include "AppServer.h"
#include "SettingsStore.h"
#include "WinFs.h"
#include "media/DesktopSync.h"
#include <shlobj.h>
#include "direct/DirectTls.h"
#include <algorithm>
#include <cstdio>
#include <thread>

namespace tv::apps {
namespace {
// 资源编入独立可执行文件，不向浏览器开放任意文件路径。
void asset(http::Response& res, int id, const char* type) {
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL data = resource ? LoadResource(nullptr, resource) : nullptr;
    auto bytes = data ? static_cast<const char*>(LockResource(data)) : nullptr;
    if (!bytes) { res.status = 500; return; }
    res.set_content(std::string(bytes, SizeofResource(nullptr, resource)), type);
}
}

const char* bindErrorMessage(WindowTarget::BindError error) {
    using Error = WindowTarget::BindError;
    switch (error) {
    case Error::NeedsAdministrator:
        return "目标以管理员身份运行。请用普通权限打开目标，或以管理员身份打开 TailRemote Apps。";
    case Error::AccessDenied:
        return "Windows 拒绝访问此窗口。请检查应用权限或保护设置。";
    case Error::NoFrame:
        return "无法获取窗口画面尺寸。请还原窗口并刷新后重新选择。";
    case Error::Unavailable:
        return "窗口已变化、隐藏或关闭。请刷新后重新选择。";
    default:
        return "请先选择可共享的应用窗口。";
    }
}

bool Share::setCode(std::string_view code) {
    return code.size() >= 8 && code.size() <= 128 && setCustomDirectCode(credential_, code);
}

bool Share::selectDisplay(Display& out) const {
    if (!target_->negotiationBounds(out.bounds)) return false;
    out.id = id_;
    out.window = target_->handle();
    out.windowAccess = access_;
    // 接管或重连时旧采集可能仍在退出。每次都借用原授权的独立布局，旧线程不能清空新菜单和游戏区域。
    out.target = WindowTarget::borrow(target_->binding());
    if (!out.target) return false;
    out.monitor = MonitorFromWindow(out.window, MONITOR_DEFAULTTONEAREST);
    if (out.windowReadback) return true;
    // 虚拟显示器可能没有 DXGI 输出。WGC 只需要 D3D 设备，优先使用目标所在适配器，
    // 找不到时选择一块硬件适配器，但采集源仍然是同一个 HWND，不能回退到显示器。
    for (auto& d : displays()) {
        if (d.monitor != out.monitor || !d.adapter) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(d.adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        out.adapter = d.adapter;
        out.vendor = d.vendor;
        return true;
    }
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(factory->EnumAdapters1(i, &adapter))) return false;
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        out.adapter = adapter;
        out.vendor = desc.VendorId;
        return true;
    }
}

void Share::connect(Rtc& rtc, const std::string& ip, const http::Request& req, http::Response& res,
                    const std::atomic_bool& stopping) {
    // HTTP 工作线程没有默认的 COM 单元；在创建和销毁本次协商使用的对象期间保持初始化。
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result)) { res.status = 500; return; }
    auto doc = JsonDoc::parse(req.body);
    if (!doc || !doc.root().isObject() || !doc["code"].isString() || !doc["sdp"].isString()) {
        res.status = 400; return;
    }
    auto busy = [&] {
        res.status = 503;
        res.set_header("X-App-Window-State", "busy");
        res.set_header("Retry-After", "2");
    };
    {
        // 只有实际校验失败才计入原有的每应用 8 次/60 秒限制。等待锁不重放授权请求。
        std::unique_lock auth(authMutex_, std::defer_lock);
        if (!auth.try_lock_for(std::chrono::milliseconds(500))) { busy(); return; }
        const auto now = GetTickCount64();
        if (!period_ || now - period_ >= 60000) { period_ = now; attempts_ = 0; }
        if (attempts_ >= 8) {
            res.status = 429;
            res.set_header("Retry-After", std::to_string((60000 - (now - period_) + 999) / 1000));
            return;
        }
        auto candidate = doc["code"].str();
        const bool valid = candidate.size() <= 128 && directCodeMatches(candidate, credential_);
        SecureZeroMemory(candidate.data(), candidate.size());
        if (!valid) { ++attempts_; res.status = 403; return; }
        attempts_ = 0;
    }
    // 巡检和 RDP 状态切换可能短暂占锁。允许当前请求等待，超时后准确区分后台不可用和主机繁忙。
    std::unique_lock lock(mutex_, std::defer_lock);
    const bool acquired = lock.try_lock_for(std::chrono::milliseconds(800));
    if (stopping) { res.status = 503; return; }
    const auto now = GetTickCount64();
    // 只读本进程所在会话，不探测其他软件的服务。此状态不授予 Windows 解锁权限。
    const auto state = currentProcessSessionState();
    const auto mode = state.windowMode(access_);
    auto recovery = [&](const ProcessSessionState& current) {
        res.set_header("X-App-Recovery", current.connection == WTSDisconnected && !current.console ? "disconnected" :
            current.locked() ? "locked" : current.windowMode({}) == WindowSessionMode::Interactive ? "interactive" : "unknown");
        // 仅在应用授权通过、机主提前配对且本机已开始检查时暴露短期挑战，不向未知页面下发公钥。
        if (!acquired || !activity_ || !activity_->observing || !target_->valid() || !current.id || current.logonTime <= 0 ||
            !(current.connection == WTSDisconnected || (current.connection == WTSActive && current.locked()))) return;
        const auto check = activity_->device.notice();
        if (check.kind == DevicePort::Kind::Recovery && !check.generation && check.expires > GetTickCount64() &&
            check.nonce != answeredNonce_) res.set_header("X-App-Device-Check", check.nonce);
    };
    if (mode == WindowSessionMode::Unavailable) { recovery(state); res.status = 423; return; }
    if (!acquired) { recovery(state); busy(); return; }
    if (pending_) advanceTakeover(state, now);
    if (pending_) { res.status = 409; return; }
    if (session_ && session_->expired()) stop();
    if (session_) {
        // 仅在授权码通过后告知占用。确认期间若换了控制者，旧确认必须重新提示。
        if (takeoverToken_.empty()) takeoverToken_ = settings::generateLocalKey();
        if (takeoverToken_.empty()) { res.status = 503; return; }
        if (!constantTimeEqual(req.get_header_value("X-App-Takeover"), takeoverToken_)) {
            res.status = 409;
            res.set_header("X-App-Takeover", takeoverToken_);
            return;
        }
    }
    auto sdp = doc["sdp"].str();
    if (sdp.empty() || sdp.find('\0') != std::string::npos) { res.status = 400; return; }
    if (!hasCapacity()) { recovery(state); busy(); return; }
    Display display{};
    // 工作台的细小文字优先保留像素。在同一解码等级下用 30 帧换取更高分辨率，
    // 触屏端仍保留独立读回和画布播放；不改变模拟器原有的低负载兼容档。
    const bool embedded = target_->hasEmbeddedSurface();
    const bool mobileGame = embedded && doc.root().boolean("touchViewer", false);
    // 断开的 RDP 会话不一定还有显示输出。按授权窗口创建独立采集设备，不枚举整屏来源。
    display.windowReadback = mobileGame || mode == WindowSessionMode::RdpDisconnected;
    if (!selectDisplay(display)) {
        if (mode == WindowSessionMode::RdpDisconnected && target_->valid()) {
            recovery(state);
            res.set_header("X-App-Window-State", "rdp-no-frame");
            res.status = 503;
        } else res.status = 410;
        return;
    }
    const bool portrait = display.bounds.bottom - display.bounds.top > display.bounds.right - display.bounds.left;
    const bool workbench = target_->hostsGames() || target_->usesWinit();
    const int longSide = mobileGame ? (workbench ? 1920 : 960) : 0;
    const int shortSide = mobileGame ? (workbench ? 1080 : 540) : 0;
    const int maxWidth = portrait ? shortSide : longSide;
    const int maxHeight = portrait ? longSide : shortSide;
    const int bitrate = mobileGame ? (workbench ? 12000000 : 3000000) : 25000000;
    auto session = std::make_unique<Session>(rtc, std::move(display), workbench || mobileGame ? 30 : 60, bitrate);
    if (session_ && !session->reserveWindowControl()) { res.status = 503; return; }
    std::string answer, error;
    // 客户端不能指定显示器、窗口、输入后端或请求系统音频。仅对当前绑定地址发布 ICE 候选。
    if (!session->valid() || !session->syncWindowState(state) || !session->answer(sdp, {ip}, false, answer, error, "H264", "", true, 0, maxWidth, maxHeight)) {
        res.status = 400; return;
    }
    // 协商可能横跨锁屏。交接前复核状态，失败时不替换原控制者。
    const auto latest = currentProcessSessionState();
    if (!session->syncWindowState(latest)) {
        retire(std::move(session));
        recovery(latest);
        res.status = 423;
        return;
    }
    auto lease = settings::generateLocalKey();
    if (stopping || lease.empty() || !target_->valid()) { retire(std::move(session)); res.status = 503; return; }
    auto result = MutJsonDoc::object();
    // 独立九州窗口只启用游戏手势，不授予跟随权限，也不改变采集方式。
    const bool gamePointer = target_->hostsGames() || target_->isStoneAge();
    result.root().set("sdp", answer).set("lease", lease).set("locked", latest.locked())
                 .set("rdpDisconnected", latest.windowMode(access_) == WindowSessionMode::RdpDisconnected)
                 .set("minimized", IsIconic(target_->handle()) != FALSE)
                 .set("gameKeys", embedded || gamePointer)
                 .set("gamePointer", gamePointer)
                 .set("mobileGame", mobileGame).set("hostedGame", target_->hostsGames());
    recovery(latest);
    res.set_content(result.dump(), "application/json");
    // SDP 应答并非已经接管。原控制者保持控制，新连接完成传输前不得触发还原或提前收取画面。
    if (session_) {
        takeoverToken_.clear();
        pending_ = std::move(session);
        pendingLease_ = std::move(lease);
        deadline_ = GetTickCount64() + 12000;
    } else {
        session_ = std::move(session);
        lease_ = std::move(lease);
        ++generation_;
        diagnosticAt_ = GetTickCount64() + 3500;
    }
}

bool Share::hasCapacity() const {
    size_t used = size_t(bool(session_)) + size_t(bool(pending_));
    for (const auto& slot : cleanup_) if (slot.busy.load(std::memory_order_acquire)) ++used;
    return used < cleanup_.size();
}

void Share::retire(std::unique_ptr<Session> previous) {
    if (!previous) return;
    // 释放键鼠必须在函数返回之前完成。仅将可能等待 WGC、编码器或传输线程的析构放到后台。
    previous->closeSession();
    for (auto& slot : cleanup_) {
        if (slot.busy.load(std::memory_order_acquire)) continue;
        slot.busy.store(true, std::memory_order_release);
        slot.thread = std::jthread([&slot, old = std::move(previous)]() mutable {
            const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            old.reset();
            if (SUCCEEDED(initialized)) CoUninitialize();
            slot.busy.store(false, std::memory_order_release);
        });
        return;
    }
    // 正常路径在创建会话前已预留容量；若不变量被破坏也不分离线程或泄漏旧连接。
}

void Share::cancelPending() {
    retire(std::move(pending_));
    pendingLease_.clear();
    deadline_ = 0;
}

void Share::advanceTakeover(const ProcessSessionState& state, ULONGLONG now) {
    if (!pending_) return;
    if (!session_ || now >= deadline_ || pending_->expired() || !target_->valid() ||
        state.windowMode(access_) == WindowSessionMode::Unavailable) {
        cancelPending();
        return;
    }
    if (!pending_->transportReady()) return;
    if (!pending_->syncWindowState(state)) { cancelPending(); return; }
    // 先关闭旧输入，再移交租约。直接把旧代次替换成新代次，不在中间发布控制数归零。
    auto previous = std::move(session_);
    previous->closeSession();
    previous->sendMessage("app-taken-over");
    retire(std::move(previous));
    session_ = std::move(pending_);
    lease_ = std::move(pendingLease_);
    deadline_ = 0;
    ++generation_;
    diagnosticAt_ = now + 3500;
    if (!session_->grantWindowControl()) { stop(); return; }
    publishControl();
}

void Share::publishControl() {
    if (session_) session_->publishWindowRates();
    if (!activity_) return;
    if (!session_ || !session_->controlConnected()) { activity_->publish({}); return; }
    const auto sample = activity_->observing.load() ? session_->windowActivity() : WindowActivity{};
    const auto now = GetTickCount64();
    activity_->publish({generation_, now, sample});
    if (!activity_->observing.load()) return;
    const auto request = activity_->device.notice();
    if (request.generation != generation_ || request.expires <= now) return;
    using Kind = DevicePort::Kind;
    const char* verb = nullptr;
    switch (request.kind) {
    case Kind::Pair: verb = "pair"; break;
    case Kind::Check: verb = "check"; break;
    case Kind::Paired: verb = "paired"; break;
    case Kind::Verified: verb = "verified"; break;
    case Kind::Cancelled: verb = "cancelled"; break;
    default: return;
    }
    auto message = std::string("app-device:") + verb + ":" + request.nonce;
    if (message != lastDeviceMessage_) {
        session_->sendMessage(message);
        lastDeviceMessage_ = std::move(message);
    }
}

void Share::deviceReply(const http::Request& req, http::Response& res) {
    std::unique_lock lock(mutex_);
    res.status = 403;
    if (!activity_ || !activity_->observing || req.body.size() > 512 || !target_->valid()) return;
    const auto invite = activity_->device.notice();
    if (invite.expires <= GetTickCount64() || answeredNonce_ == invite.nonce) return;
    const bool recovery = invite.kind == DevicePort::Kind::Recovery && !invite.generation;
    if (recovery) {
        // 已断开的应用没有可用租约。只接受本机已发出的、用途独立且一次性的恢复核验挑战。
        if (!constantTimeEqual(req.get_header_value("X-App-Device-Check"), invite.nonce)) return;
        const auto state = currentProcessSessionState();
        if (!state.id || state.logonTime <= 0 || !(state.connection == WTSDisconnected ||
            (state.connection == WTSActive && state.locked()))) return;
    } else if ((invite.kind != DevicePort::Kind::Pair && invite.kind != DevicePort::Kind::Check) ||
        invite.generation != generation_ || !session_ || !session_->controlConnected() || lease_.empty() ||
        !constantTimeEqual(req.get_header_value("X-App-Lease"), lease_)) return;
    auto body = JsonDoc::parse(req.body);
    if (!body || !body.root().isObject() || !body["nonce"].isString() || body["nonce"].str() != invite.nonce ||
        !body["key"].isString() || !body["signature"].isString()) return;
    const auto key = body["key"].str(), signature = body["signature"].str();
    if ((!key.empty() || !signature.empty()) && (key.size() != 130 || signature.size() != 128)) return;
    // 回复成功只表示已交付。签名验证、人工比对和批准都是面板侧的操作。
    activity_->device.respond({invite.generation, invite.nonce, key, signature});
    answeredNonce_ = invite.nonce;
    if (!recovery) { res.status = 202; return; }
    // 此分支没有视频通道，短暂等待面板的实际验签结果。不持有共享项的锁，不刷新控制心跳。
    lock.unlock();
    for (int attempt = 0; attempt < 30 && activity_->observing; ++attempt) {
        Sleep(50);
        const auto result = activity_->device.notice();
        if (result.nonce != invite.nonce || result.expires <= GetTickCount64()) return;
        if (result.kind == DevicePort::Kind::Recognized) { res.status = 204; return; }
        if (result.kind != DevicePort::Kind::Recovery) return;
    }
}

void Share::disconnect(const http::Request& req, http::Response& res) {
    std::lock_guard lock(mutex_);
    const auto token = req.get_header_value("X-App-Lease");
    if (pending_ && !pendingLease_.empty() && constantTimeEqual(token, pendingLease_)) {
        cancelPending();
    } else if (session_ && !lease_.empty() && constantTimeEqual(token, lease_)) {
        // 旧标签页的退出与新通道就绪可能恰好落在同一巡检间隔内，不能连新连接一起撤销。
        if (pending_) advanceTakeover(currentProcessSessionState(), GetTickCount64());
        if (session_ && constantTimeEqual(token, lease_)) stop();
    } else {
        res.status = 403;
        return;
    }
    res.status = 204;
}

void Share::beginStop() {
    // 正在协商的请求会检查停止标记；不能为它阻塞其他应用的远程按键释放。
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock) return;
    if (session_) session_->closeSession();
    if (pending_) pending_->closeSession();
    if (activity_) activity_->publish({});
}

void Share::stop() {
    // 在驱动和编码器回收之前撤销输入并清除心跳，最后一个控制者退出不必等到面板关闭。
    if (session_) session_->closeSession();
    if (activity_) activity_->publish({});
    cancelPending();
    retire(std::move(session_));
    lease_.clear();
    takeoverToken_.clear();
    diagnosticAt_ = 0;
}

bool Share::sweep() {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock) return true;
    const bool live = target_->valid();
    // 只在连接建立阶段打印一次不含凭据的本机诊断，区分网络、窗口采集及编码故障。
    if (session_ && diagnosticAt_ && GetTickCount64() >= diagnosticAt_) {
        const auto d = session_->diagnostics();
        std::fprintf(stderr, "[%s] RTC %s ICE %s, %s %s %dx%d frames=%d %s\n", id_.c_str(),
                     d.connectionState.c_str(), d.iceState.c_str(), d.capture.c_str(), d.encoder.c_str(),
                     d.width, d.height, d.framesEncoded, d.error.c_str());
        diagnosticAt_ = 0;
    }
    if (!session_) return live;
    const auto state = currentProcessSessionState();
    if (live && state.windowMode(access_) == WindowSessionMode::Unavailable) {
        // 现有连接因会话权限变化而停止时，只通知需要机主恢复，不扩大应用权限。
        session_->closeSession();
        session_->sendMessage("app-desktop-unavailable");
        stop();
        return true;
    }
    if (pending_) advanceTakeover(state, GetTickCount64());
    if (!session_) return live;
    if (!live || session_->expired() || !session_->syncWindowState(state)) {
        const auto diag = session_->diagnostics();
        if (!diag.error.empty()) std::fprintf(stderr, "[%s] %s\n", id_.c_str(), diag.error.c_str());
        stop();
    } else publishControl();
    return live;
}

Share* AppServer::find(const std::string& id) const {
    for (auto& share : shares_) if (share->id() == id) return share.get();
    return nullptr;
}

bool AppServer::add(const std::string& id, std::shared_ptr<WindowTarget> target, std::string_view code,
                    WindowAccess access) {
    // 输入授权码期间可能发生切换。只允许在仍处于解锁状态的原始会话内新增后台控制权限。
    if (access.rdpSessionId && (!access.allowLocked || access.rdpSessionId != activeRdpSessionId())) return false;
    if (access.allowLocked && currentProcessSessionState().windowMode(access) != WindowSessionMode::Interactive) return false;
    auto share = std::make_unique<Share>(id, std::move(target), access);
    return share->setCode(code) && insert(std::move(share));
}

bool AppServer::insert(std::unique_ptr<Share> share) {
    const auto& id = share->id();
    const auto& target = share->target_;
    if (shares_.size() >= maxShares || id.empty() || id.size() > 48 || find(id) ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos ||
        !target || !target->valid()) return false;
    // 组合授权中的承载窗口也不可再绑定到另一个别名，避免不同授权码同时控制同一游戏。
    for (const auto& existing : shares_) {
        // 跟随授权的承载窗口可在运行中改变，已登记的其他别名也不能单独占用其承载器。
        if ((target->followsClients() && GetPropW(existing->window(), L"Jz.Host") == target->handle()) ||
            (existing->target_->followsClients() && GetPropW(target->handle(), L"Jz.Host") == existing->window())) return false;
        if (existing->window() == target->handle() || existing->gameLayer() == target->handle()) return false;
        if (target->gameLayer() && (existing->window() == target->gameLayer() || existing->gameLayer() == target->gameLayer())) return false;
    }
    shares_.push_back(std::move(share));
    return true;
}

int AppServer::run(const std::string& ip, int port, const std::atomic_bool& stop, ServerStatus* status) {
    auto fail = [status](const char* message) {
        if (status) std::snprintf(status->error, sizeof(status->error), "%s", message);
        else std::fprintf(stderr, "%s\n", message);
        return 2;
    };
    http::DirectTls tls;
    http::Server server;
    // 专用进程使用当前用户的身份文件，不能覆盖系统服务的密钥，也不要求管理员权限。
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return fail("无法访问用户数据目录。");
    const auto dir = fs::join(local, L"TailRemoteApps");
    CoTaskMemFree(local);
    if (shares_.empty()) return fail("请至少添加一个应用窗口。");
    if (dir.empty() || !fs::createDirectories(dir)) return fail("无法创建应用共享配置目录。");
    const auto pin = tls.load(fs::join(dir, L"apps.identity"));
    if (pin.empty()) return fail("无法加载应用共享 TLS 身份，请检查当前用户的配置目录权限。");
    server.enableDirectTls(tls);
    const auto host = ip + ":" + std::to_string(port);
    const auto origin = "https://" + host;
    server.set_pre_routing_handler([&](http::Request& req, http::Response& res) {
        using Result = http::Server::HandlerResponse;
        if (stop) { res.status = 503; return Result::Handled; }
        res.set_header("Content-Security-Policy", "default-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'");
        res.set_header("Referrer-Policy", "no-referrer");
        // 同一地址可能被更新后的共享进程复用，不能继续加载旧页面的通用断线提示。
        res.set_header("Cache-Control", "no-store");
        if (!req.isTls || req.get_header_value("Host") != host ||
            (req.has_header("Origin") && req.get_header_value("Origin") != origin) ||
            (req.method == "POST" && req.get_header_value("Content-Type") != "application/json")) {
            res.status = 403; return Result::Handled;
        }
        if (req.has_header("Transfer-Encoding") || req.contentLength > 65536) {
            res.status = 413; return Result::Handled;
        }
        return Result::Unhandled;
    });
    server.Get("/app/{id}", [](const auto&, auto& res) { asset(res, 201, "text/html; charset=utf-8"); });
    server.Get("/owner-device.js", [](const auto&, auto& res) { asset(res, 208, "text/javascript; charset=utf-8"); });
    server.Get("/viewer.js", [](const auto&, auto& res) { asset(res, 202, "text/javascript; charset=utf-8"); });
    server.Get("/codec.js", [](const auto&, auto& res) { asset(res, 206, "text/javascript; charset=utf-8"); });
    server.Get("/rtc-stats.js", [](const auto&, auto& res) { asset(res, 207, "text/javascript; charset=utf-8"); });
    server.Get("/input-sender.js", [](const auto&, auto& res) { asset(res, 203, "text/javascript; charset=utf-8"); });
    server.Get("/presentation-watchdog.js", [](const auto&, auto& res) { asset(res, 205, "text/javascript; charset=utf-8"); });
    server.Get("/viewer.css", [](const auto&, auto& res) { asset(res, 204, "text/css; charset=utf-8"); });
    server.Post("/app/{id}/offer", [&](const http::Request& req, http::Response& res) {
        if (auto share = find(req.segment)) share->connect(rtc_, ip, req, res, stop);
        else res.status = 403;
    });
    server.Post("/app/{id}/device", [&](const auto& req, auto& res) {
        if (auto share = find(req.segment)) share->deviceReply(req, res);
        else res.status = 403;
    });
    server.Delete("/app/{id}/session", [&](const auto& req, auto& res) {
        if (auto share = find(req.segment)) share->disconnect(req, res);
        else res.status = 403;
    });
    if (stop) return 0;
    if (!server.bind_to_port(ip.c_str(), port)) return fail("无法监听，请检查网卡地址或更换被占用的端口。");
    if (status) {
        std::snprintf(status->fingerprint, sizeof(status->fingerprint), "%s", pin.c_str());
        status->ready.store(true, std::memory_order_release);
    } else {
        std::printf("TLS SPKI SHA-256 (base64url): %s\n", pin.c_str());
        for (auto& share : shares_) std::printf("%s/app/%s\n", origin.c_str(), share->id().c_str());
        std::fflush(stdout);
    }
    // 等待所有 HTTP 工作线程退出后再析构各自的 WebRTC 会话和 TLS 身份。
    std::atomic_bool ended{false};
    std::thread listener([&]{ server.listen_after_bind(); ended = true; });
    while (!stop && !ended) {
        bool live = false;
        for (auto& share : shares_) live |= share->sweep();
        if (!live) break;
        Sleep(200);
    }
    const bool failed = ended && !stop;
    for (auto& share : shares_) share->beginStop();
    server.stop();
    listener.join();
    // 此时监听线程和请求均已退出，不再有新的会话写入共享列表。
    for (auto& share : shares_) share->stop();
    return failed ? fail("应用共享监听意外结束，请重新启动共享。") : 0;
}
}
