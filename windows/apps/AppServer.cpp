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
        return "窗口已变化、已关闭或最小化。请还原窗口并刷新后重新选择。";
    default:
        return "请先选择可共享的应用窗口。";
    }
}

bool Share::setCode(std::string_view code) {
    return code.size() >= 8 && code.size() <= 128 && setCustomDirectCode(credential_, code);
}

bool Share::selectDisplay(Display& out) const {
    if (!target_->frame(out.bounds)) return false;
    out.id = id_;
    out.window = target_->handle();
    out.target = target_;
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
    // 限制同一应用的并发派生和重试，不能通过更换来源地址绕开。其他应用不持有此锁。
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock) { res.status = 429; return; }
    const auto now = GetTickCount64();
    if (!period_ || now - period_ >= 60000) { period_ = now; attempts_ = 0; }
    if (attempts_ >= 8) { res.status = 429; return; }
    ++attempts_;
    auto candidate = doc["code"].str();
    const bool valid = candidate.size() <= 128 && directCodeMatches(candidate, credential_);
    SecureZeroMemory(candidate.data(), candidate.size());
    if (!valid) { res.status = 403; return; }
    attempts_ = 0;
    if (stopping) { res.status = 503; return; }
    if (session_ && !session_->expired()) { res.status = 409; return; }
    session_.reset();
    lease_.clear();
    auto sdp = doc["sdp"].str();
    if (sdp.empty() || sdp.find('\0') != std::string::npos) { res.status = 400; return; }
    if (isCurrentProcessSessionLocked()) { res.status = 423; return; }
    Display display{};
    // 工作台的细小文字优先保留像素。在同一解码等级下用 30 帧换取更高分辨率，
    // 触屏端仍保留独立读回和画布播放；不改变模拟器原有的低负载兼容档。
    const bool embedded = target_->hasEmbeddedSurface();
    const bool mobileGame = embedded && doc.root().boolean("touchViewer", false);
    display.windowReadback = mobileGame;
    if (!selectDisplay(display)) { res.status = 410; return; }
    const bool portrait = display.bounds.bottom - display.bounds.top > display.bounds.right - display.bounds.left;
    const bool workbench = target_->hostsGames() || target_->usesWinit();
    const int longSide = mobileGame ? (workbench ? 1920 : 960) : 0;
    const int shortSide = mobileGame ? (workbench ? 1080 : 540) : 0;
    const int maxWidth = portrait ? shortSide : longSide;
    const int maxHeight = portrait ? longSide : shortSide;
    const int bitrate = mobileGame ? (workbench ? 12000000 : 3000000) : 25000000;
    auto session = std::make_unique<Session>(rtc, std::move(display), workbench || mobileGame ? 30 : 60, bitrate);
    std::string answer, error;
    // 客户端不能指定显示器、窗口、输入后端或请求系统音频。仅对当前绑定地址发布 ICE 候选。
    if (!session->valid() || !session->answer(sdp, {ip}, false, answer, error, "H264", "", true, 0, maxWidth, maxHeight)) {
        res.status = 400; return;
    }
    lease_ = settings::generateLocalKey();
    if (stopping || lease_.empty() || !target_->valid()) { res.status = 503; return; }
    auto result = MutJsonDoc::object();
    // 独立九州窗口只启用游戏手势，不授予跟随权限，也不改变采集方式。
    const bool gamePointer = target_->hostsGames() || target_->isStoneAge();
    result.root().set("sdp", answer).set("lease", lease_)
                 .set("gameKeys", embedded || gamePointer)
                 .set("gamePointer", gamePointer)
                 .set("mobileGame", mobileGame).set("hostedGame", target_->hostsGames());
    res.set_content(result.dump(), "application/json");
    diagnosticAt_ = GetTickCount64() + 3500;
    session_ = std::move(session);
}

void Share::disconnect(const http::Request& req, http::Response& res) {
    std::lock_guard lock(mutex_);
    if (!session_ || lease_.empty() || !constantTimeEqual(req.get_header_value("X-App-Lease"), lease_)) {
        res.status = 403; return;
    }
    session_.reset();
    lease_.clear();
    res.status = 204;
}

void Share::beginStop() {
    // 正在协商的请求会检查停止标记；不能为它阻塞其他应用的远程按键释放。
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (lock && session_) session_->closeSession();
}

void Share::stop() {
    session_.reset();
    lease_.clear();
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
    if (session_ && (!live || isCurrentProcessSessionLocked() || session_->expired())) {
        const auto diag = session_->diagnostics();
        if (!diag.error.empty()) std::fprintf(stderr, "[%s] %s\n", id_.c_str(), diag.error.c_str());
        session_.reset();
        lease_.clear();
    }
    return live;
}

Share* AppServer::find(const std::string& id) const {
    for (auto& share : shares_) if (share->id() == id) return share.get();
    return nullptr;
}

bool AppServer::add(const std::string& id, std::shared_ptr<WindowTarget> target, std::string_view code) {
    auto share = std::make_unique<Share>(id, std::move(target));
    return share->setCode(code) && insert(std::move(share));
}

bool AppServer::insert(std::unique_ptr<Share> share) {
    const auto& id = share->id();
    const auto& target = share->target_;
    if (shares_.size() >= 16 || id.empty() || id.size() > 48 || find(id) ||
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
