#include "Session.h"
#include "video_budget.h"
#include "media/MediaClock.h"
#include "media/DesktopSync.h"
#include "media/TimerResolution.h"
#include "Service.h"
#include "TailHTTP.h"
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <string_view>

namespace tv {
namespace {
constexpr int kMinBitrateBps = 300000;
constexpr int kDefaultBweStartBps = 4000000;

std::string toUpperAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

Rtc::Rtc() = default;

Rtc::~Rtc() {
    if (probeThread_.joinable()) probeThread_.join();
}

void Rtc::startHevcProbe() {
    if (probeStarted_.exchange(true, std::memory_order_acq_rel)) return;
    probeThread_ = std::thread([this] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ensureHevcSupported();
        if (SUCCEEDED(hr)) CoUninitialize();
    });
}

bool Rtc::ensureHevcSupported() {
    if (hevc_.load(std::memory_order_acquire)) return true;
    if (supportsHardwareHEVC()) {
        hevc_.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

Session::Session(Rtc& rtc, Display display, int fps, int maxBitrate, bool showCursor,
                 Input::InputSink inputSink, void* inputSinkCtx)
    : rtc_(rtc), display_(std::move(display)),
      windowInput_(display_.target ? std::make_unique<WindowInput>(display_.target) : nullptr),
      input_(display_.bounds, windowInput_ ? &WindowInput::receive : inputSink,
             windowInput_ ? windowInput_.get() : inputSinkCtx, nullptr, nullptr, bool(windowInput_)),
      fps_(fps), maxBitrate_(maxBitrate),
      maxBitrateLimit_(std::max(kMinBitrateBps, maxBitrate)),
      lastTargetBitrate_(std::min(kDefaultBweStartBps, std::max(kMinBitrateBps, maxBitrate))),
      displayId_(display_.id) {
#if defined(TAILREMOTE_WINDOW_ONLY)
    // 专用进程即使收到错误的内部配置，也不建立桌面会话。
    if (!windowInput_ || display_.window != display_.target->handle() || !display_.target->valid()) return;
#endif
    double width = display_.bounds.right - display_.bounds.left;
    double height = display_.bounds.bottom - display_.bounds.top;
    stats->captureFps.store(fps, std::memory_order_relaxed);
    stats->showCursor.store(!windowInput_ && showCursor, std::memory_order_relaxed);
    stats->maxBitrate = maxBitrate;
    startBitrate_ = std::clamp(int(width * height * fps * 0.06), 1500000, 16000000);

    tailrtc_config_t cfg{};
    cfg.user_data = this;
    cfg.on_connected = &Session::onConnectedCb;
    cfg.on_disconnected = &Session::onDisconnectedCb;
    cfg.on_request_keyframe = &Session::onRequestKeyframeCb;
    cfg.on_target_bitrate = &Session::onTargetBitrateCb;
    cfg.on_datachannel_open = &Session::onDataChannelOpenCb;
    if (!windowInput_) textFocus_ = std::make_unique<TextFocusProbe>([this](const TextFocusFrame& frame) {
        if (!closed_.load(std::memory_order_acquire) && connected_.load(std::memory_order_acquire))
            sendBinary(frame.data(), frame.size());
    });
    cfg.on_datachannel_message = &Session::onDataChannelMessageCb;
    cfg.min_bitrate_bps = 300000u;
    cfg.max_bitrate_bps = static_cast<uint32_t>(std::max(300000, maxBitrate_));
    cfg.mtu = 1200u;
    cfg.tailscale_only = 1;

    transport_ = tailrtc_create(&cfg);
    if (!transport_) {
        return;
    }
    allowHighTimerResolution();
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timerPeriodActive_ = true;
    }
    http::globalTransferPacer().sessionStarted();
}

Session::~Session() {
    closeSession();
    if (textFocus_) textFocus_->stop();
    const bool hadTransport = (transport_ != nullptr);
    if (hadTransport) http::globalTransferPacer().sessionEnded();
    loopback_.stop();
    std::unique_ptr<VideoPipeline> videoToStop;
    {
        std::lock_guard lock(videoMutex_);
        videoToStop = std::move(video_);
    }
    videoToStop.reset();
    if (transport_) {
        tailrtc_destroy(transport_);
        transport_ = nullptr;
    }
    textFocus_.reset();
    input_.close();
    if (timerPeriodActive_) {
        timeEndPeriod(1);
        timerPeriodActive_ = false;
    }
}

void Session::closeSession() {
    closed_.store(true, std::memory_order_release);
    input_.close();
}

bool Session::reserveWindowControl() {
    std::lock_guard lock(negotiation_);
    if (!windowInput_ || !transport_ || offered_ || closed_ || waitingForGrant_) return false;
    waitingForGrant_ = true;
    return true;
}

bool Session::grantWindowControl() {
    std::lock_guard lock(negotiation_);
    if (!windowInput_ || !waitingForGrant_ || !transportReady()) return false;
    // 原控制者已由共享项关闭。在本代视频首帧发出之前，系统仍会丢弃提前到达的按键。
    windowReadyGeneration_.store(0, std::memory_order_release);
    stats->forceKeyFrame.store(true, std::memory_order_release);
    if (deferredVideo_) {
        const auto video = *deferredVideo_;
        deferredVideo_.reset();
        startVideoLocked(video.codec, video.profile, fitPolicy_, video.hdr);
    }
    waitingForGrant_.store(false, std::memory_order_release);
    return transportReady();
}

void Session::publishWindowRates() {
    if (!windowInput_ || !controlConnected()) return;
    const auto now = GetTickCount64();
    const auto elapsed = now - rateAt_;
    if (elapsed < 1000) return;
    const auto generation = stats->windowGeneration.load(std::memory_order_acquire);
    const auto captured = stats->windowFrames.load(std::memory_order_relaxed);
    int encoded{};
    const char* source = "unknown";
    {
        std::unique_lock lock(stats->mutex, std::try_to_lock);
        if (!lock) return;
        encoded = stats->frames;
        if (stats->capture == "window_paint_cpu") source = "paint";
        else if (stats->capture == "window_paint_full_cpu") source = "full";
        else if (stats->capture.starts_with("wgc")) source = "wgc";
    }
    if (rateAt_ && elapsed <= 3000 && rateGeneration_ == generation && captured >= rateCaptured_ && encoded >= rateEncoded_) {
        auto fps = [elapsed](uint64_t frames) { return std::to_string((frames * 1000 + elapsed/2) / elapsed); };
        sendMessage(std::string("app-video-stats ") + source + " " + fps(captured-rateCaptured_) + " " + fps(encoded-rateEncoded_));
    }
    rateAt_ = now;
    rateGeneration_ = generation;
    rateCaptured_ = captured;
    rateEncoded_ = encoded;
}

WindowActivity Session::windowActivity() {
    if (!windowInput_ || !controlConnected()) return {};
    std::lock_guard lock(windowStateMutex_);
    if (windowMode_ != WindowSessionMode::Interactive || windowStalled_ || restore_.pending() ||
        stats->windowMinimized.load() || stats->windowGeneration.load() != windowInputGeneration_ ||
        windowReadyGeneration_.load() != windowInputGeneration_ || !display_.target->valid()) return {};
    auto game = display_.target->followsClients() ? display_.target->currentClient() : display_.target;
    RECT rect{};
    HWND canvas = game && game->gameInput() && game->inputGameArea(rect) && !IsRectEmpty(&rect) ? game->gameInput() : nullptr;
    return {stats->windowFrameAt.load(), windowInputAt_, canvas};
}

bool Session::syncWindowState(const ProcessSessionState& state) {
    const auto mode = state.windowMode(display_.windowAccess);
    if (!windowInput_ || mode == WindowSessionMode::Unavailable) return false;
    std::unique_lock lock(windowStateMutex_);
    const auto now = GetTickCount64();
    if (mode != windowMode_) {
        // 先阻止上一代输入并取消未完成的手势。新帧池发送首帧前，旧编码回调不能恢复控制。
        windowMode_ = mode;
        windowInputAt_ = 0;
        restore_.reset();
        restoreNotice_ = false;
        stats->windowMinimized.store(false, std::memory_order_release);
        windowStalled_ = false;
        windowChangedAt_ = now;
        nextWindowNotice_ = 0;
        windowInputGeneration_ = stats->windowGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        input_.release();
        stats->forceKeyFrame.store(true, std::memory_order_release);
        // 传输层回调也会进入输入路径，发通知前必须先退出临界区。
        lock.unlock();
        sendMessage(mode == WindowSessionMode::RdpDisconnected ? "app-rdp-disconnected" :
                    mode == WindowSessionMode::Locked ? "app-locked" : "app-unlocked");
        return true;
    }
    const auto generation = stats->windowGeneration.load(std::memory_order_acquire);
    if (windowInputGeneration_ != generation) {
        input_.release();
        windowInputGeneration_ = generation;
    }
    const bool minimized = IsIconic(display_.window) || stats->windowMinimized.load(std::memory_order_acquire);
    if (mode == WindowSessionMode::Interactive && (minimized || restore_.pending())) {
        // 未成功协商、仅发送错误授权码或接管尚未确认时，禁止改动本机窗口。
        if (!controlConnected()) return true;
        if (!restore_.pending()) {
            stats->windowMinimized.store(true, std::memory_order_release);
            input_.release();
        }
        const bool fresh = !minimized && windowReadyGeneration_.load(std::memory_order_acquire) == generation;
        const auto result = restore_.advance(*display_.target, now, fresh);
        const char* message = restoreNotice_ ? nullptr : "app-restoring";
        restoreNotice_ = true;
        if (result == WindowRestore::Result::Capture) {
            // 窗口重新可见不代表旧视频已经失效。销毁旧帧池和编码器并等待本代首帧。
            windowInputGeneration_ = stats->windowGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
            stats->forceKeyFrame.store(true, std::memory_order_release);
            stats->windowMinimized.store(false, std::memory_order_release);
        } else if (result == WindowRestore::Result::Ready || result == WindowRestore::Result::Failed) {
            const bool ok = result == WindowRestore::Result::Ready;
            message = ok ? "app-restored" : "app-restore-failed";
            restore_.reset();
            restoreNotice_ = false;
            windowStalled_ = !ok;
        }
        lock.unlock();
        if (message) sendMessage(message);
        return result != WindowRestore::Result::Failed;
    }
    const auto connectedAt = connectedAtMs_.load(std::memory_order_acquire);
    if (mode == WindowSessionMode::Interactive || !connectedAt) return true;
    // 首次连接从传输就绪开始计时。静止窗口先尝试重新取帧，持续收不到画面则断开而非盲控。
    const auto last = std::max({connectedAt, windowChangedAt_, stats->windowFrameAt.load(std::memory_order_acquire)});
    const auto silence = now > last ? now - last : 0;
    const auto paint = stats->windowPaint.load(std::memory_order_acquire);
    const bool rdp = mode == WindowSessionMode::RdpDisconnected;
    const bool waiting = rdp && paint != WindowPaintStatus::Off && paint != WindowPaintStatus::Ready;
    if (silence >= 3000 || waiting) {
        if (!windowStalled_) {
            windowStalled_ = true;
            input_.release();
            if (paint == WindowPaintStatus::Off) stats->refreshWindow.store(true, std::memory_order_release);
        }
    } else if (windowStalled_) {
        windowStalled_ = false;
        nextWindowNotice_ = 0;
        lock.unlock();
        if (rdp) sendMessage("app-rdp-resumed");
        return true;
    }
    if (silence < 3000 || (silence < 8000 && now < nextWindowNotice_)) return true;
    nextWindowNotice_ = now + 1500;
    // 等待期间就通知控制端，避免超时时数据通道先断开，最终只剩一个笼统的连接错误。
    lock.unlock();
    if (rdp) {
        const char* reason = "app-rdp-wgc";
        switch (paint) {
        case WindowPaintStatus::Rejected: reason = "app-rdp-rejected"; break;
        case WindowPaintStatus::Empty: reason = "app-rdp-empty"; break;
        case WindowPaintStatus::GameEmpty: reason = "app-rdp-game-empty"; break;
        case WindowPaintStatus::Busy: case WindowPaintStatus::Waiting: reason = "app-rdp-busy"; break;
        default: break;
        }
        sendMessage(reason);
    }
    if (silence < 8000) return true;
    sendMessage(rdp ? "app-rdp-no-frame" : "app-lock-no-frame");
    return false;
}

void Session::onConnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    tailrtc_set_media_clock(self->transport_, mediaNowNs());
    self->connected_.store(true, std::memory_order_release);
    self->connectedAtMs_.store(GetTickCount64(), std::memory_order_release);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onDisconnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->closeSession();
}

void Session::onRequestKeyframeCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onTargetBitrateCb(void* ud, uint32_t bps) {
    auto* self = static_cast<Session*>(ud);
    bool dropped = false;
    {
        std::lock_guard lock(self->videoMutex_);
        const int cap = std::max(kMinBitrateBps, self->maxBitrateLimit_);
        const int clamped = static_cast<int>(std::clamp<uint32_t>(
            bps, static_cast<uint32_t>(kMinBitrateBps), static_cast<uint32_t>(cap)));
        const int effectivePrev = std::min(self->lastTargetBitrate_, cap);
        self->lastTargetBitrate_ = clamped;
        self->hasTransportTarget_ = true;
        dropped = tr_pacer_bitrate_dropped(effectivePrev, clamped);
        if (self->video_) {
            self->video_->setTargetBitrate(clamped);
        }
    }
    if (dropped) {
        http::globalTransferPacer().noteCongestion();
    }
}

void Session::onDataChannelOpenCb(void* ud, const char* label) {
    auto* self = static_cast<Session*>(ud);
    // Apps 页只有 input 是控制通道，不把鼠标、文件或空标签通道计作有效控制者。
    if (self->windowInput_) {
        if (!label || std::strcmp(label, "input") != 0) return;
    } else if (label && std::strcmp(label, "mouse") == 0) return;
    self->dcOpen_.store(true, std::memory_order_release);
}

void Session::onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len) {
    auto* self = static_cast<Session*>(ud);
    if (!data || len == 0 || self->closed_.load(std::memory_order_acquire)) return;
    if (self->windowInput_ && !self->controlConnected()) return;
    self->peerEventCount_.fetch_add(1, std::memory_order_relaxed);
    if (data[0] >= TR_WIRE_OP_MOUSE_MOVE && data[0] <= TR_WIRE_OP_PEN) {
        if (self->windowInput_) {
            // 仅限制真实输入，等待新画面时仍允许刷新、释放和切换操作模式。
            std::lock_guard lock(self->windowStateMutex_);
            const auto paint = self->stats->windowPaint.load(std::memory_order_acquire);
            if (self->restore_.pending() || self->stats->windowMinimized.load(std::memory_order_acquire) ||
                IsIconic(self->display_.window) || (paint != WindowPaintStatus::Off && paint != WindowPaintStatus::Ready) ||
                self->windowStalled_ || self->windowReadyGeneration_.load(std::memory_order_acquire) != self->windowInputGeneration_ ||
                self->stats->windowGeneration.load(std::memory_order_acquire) != self->windowInputGeneration_) return;
            self->input_.receiveBinary(data, len);
            tr_wire_input_t parsed{};
            if (data[0] >= TR_WIRE_OP_MOUSE_DOWN && data[0] <= TR_WIRE_OP_TEXT &&
                tr_wire_parse_input(data, len, &parsed)) self->windowInputAt_ = GetTickCount64();
        } else {
            self->input_.receiveBinary(data, len);
        }
        // 只有该连接发来的正常松手才回显落点。离开输入锁后再发送，不在释放或断线时发通知。
        if (self->windowInput_ && data[0] == TR_WIRE_OP_MOUSE_UP) {
            if (auto point = self->windowInput_->takeGamePoint())
                self->sendMessage("game-point " + std::to_string(point->x) + " " + std::to_string(point->y));
        }
        if (self->windowInput_ && data[0] >= TR_WIRE_OP_MOUSE_DOWN && data[0] <= TR_WIRE_OP_TEXT)
            self->stats->windowInteraction.store(true, std::memory_order_release);
        if (self->textFocus_ &&
            ((len == 11 && data[0] == TR_WIRE_OP_MOUSE_UP && data[2] == 0) ||
             (len == 20 && data[0] == TR_WIRE_OP_PEN && (data[1] & 0x03u) == TR_WIRE_PEN_UP))) {
            self->textFocus_->request(self->input_.bounds());
        }
        return;
    }
    std::string_view msg(reinterpret_cast<const char*>(data), len);
    // 失焦或触摸被系统取消时只清理已发出的按键，不得把未完成的点选当作一次点击。
    if (self->windowInput_ && msg == "cancel-window-input") {
        self->input_.release();
        return;
    }
    if (self->windowInput_ && (msg == "game-tap" || msg == "game-list" || msg == "game-direct")) {
        // 先按旧模式释放，再切换后续手势的投递方式，避免切换中途出现半次按键。
        using Mode = WindowInput::GameMode;
        self->input_.release();
        self->windowInput_->setGameMode(msg == "game-list" ? Mode::List :
                                        msg == "game-direct" ? Mode::Direct : Mode::Tap);
        return;
    }
    if (self->windowInput_ && msg == "refresh-window") {
        self->stats->refreshWindow.store(true, std::memory_order_release);
        return;
    }
    if (msg == "request-keyframe") {
        const uint64_t now = GetTickCount64();
        uint64_t prev = self->lastKeyframeReqMs_.load(std::memory_order_relaxed);
        while (prev == 0 || (now >= prev && (now - prev) >= 300ULL)) {
            const uint64_t next = now == 0 ? 1ULL : now;
            if (self->lastKeyframeReqMs_.compare_exchange_weak(
                    prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                self->stats->forceKeyFrame.store(true, std::memory_order_release);
                break;
            }
        }
        return;
    }
    // 应用端仅接受键鼠、文本和关键帧请求，不能触发系统安全序列。
    if (self->windowInput_) return;
#if !defined(TAILREMOTE_WINDOW_ONLY)
    if (msg == "sas") {
        const uint64_t now = GetTickCount64();
        uint64_t prev = self->lastSasReqMs_.load(std::memory_order_relaxed);
        while (prev == 0 || (now >= prev && (now - prev) >= 500ULL)) {
            const uint64_t next = now == 0 ? 1ULL : now;
            if (self->lastSasReqMs_.compare_exchange_weak(
                    prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                self->input_.release();
                const bool ok = triggerRemoteSas();
                uint8_t frame[2];
                const size_t n = tr_wire_encode_sas_result(ok, frame);
                self->sendBinary(frame, n);
                break;
            }
        }
        return;
    }
#endif
}

void Session::startVideoLocked(VideoCodec codec, H264Profile h264Profile, CaptureFitPolicy fitPolicy, bool hdr) {
    int initialRate = 0;
    {
        std::lock_guard lock(videoMutex_);
        if (video_) return;
        const int cap = std::max(kMinBitrateBps, maxBitrateLimit_);
        initialRate = hasTransportTarget_
            ? std::clamp(lastTargetBitrate_, kMinBitrateBps, cap)
            : std::clamp(startBitrate_, kMinBitrateBps, cap);
    }
    auto pipeline = std::make_unique<VideoPipeline>(
        display_, stats, codec, h264Profile, fitPolicy, initialRate,
        [this](const EncodedPacket& p, uint32_t rtpTs90k, uint64_t generation) {
            if (windowInput_ && (stats->windowMinimized.load(std::memory_order_acquire) ||
                generation != stats->windowGeneration.load(std::memory_order_acquire))) return;
            if (closed_.load(std::memory_order_acquire) ||
                !connected_.load(std::memory_order_acquire) || !transport_ || !p.data || p.size == 0) return;
            tailrtc_video_frame_t vf{};
            vf.codec = negotiatedCodec_;
            vf.data = p.data;
            vf.len = p.size;
            vf.is_avcc = 0; // WMF outputs Annex-B start-code NAL units
            vf.rtp_timestamp_90khz = rtpTs90k;
            vf.is_keyframe = p.key ? 1 : 0;
            // 无传输连接、队列溢出或打包失败时不能将本代标为已出画。
            const int packets = tailrtc_send_video_frame_ex(transport_, &vf);
            if (windowInput_ && packets > 0) windowReadyGeneration_.store(generation, std::memory_order_release);
        },
        [this](RECT b) { if (textFocus_) textFocus_->cancel(); input_.setBounds(b); },
        [this] { closeSession(); },
        [this](bool embedded) {
            uint8_t frame[2];
            const size_t n = tr_wire_encode_cursor_embedded(embedded, frame);
            sendBinary(frame, n);
        },
        [this](const char* shape) {
            if (!shape) return;
            const size_t slen = std::min<size_t>(std::strlen(shape), 255u);
            std::vector<uint8_t> frame(2u + slen);
            const size_t n = tr_wire_encode_cursor_shape(
                reinterpret_cast<const uint8_t*>(shape), slen, frame.data(), frame.size());
            if (n > 0u) sendBinary(frame.data(), n);
        },
        hdr, [this](PixelSize size) {
            std::lock_guard lock(videoMutex_);
            if (size != encodedSize_) updateLimitLocked(size);
        });
    std::lock_guard lock(videoMutex_);
    video_ = std::move(pipeline);
    if (hasTransportTarget_) {
        const int cap = std::max(kMinBitrateBps, maxBitrateLimit_);
        video_->setTargetBitrate(std::clamp(lastTargetBitrate_, kMinBitrateBps, cap));
    }
}

void Session::syncAudioLocked(bool wantAudio) {
    if (wantAudio && !windowInput_) {
        if (!loopback_.running()) {
            loopback_.start([this](const uint8_t* opusData, size_t len, uint32_t rtpTs48k) {
                if (closed_.load(std::memory_order_acquire) ||
                    !connected_.load(std::memory_order_acquire) || !transport_ || !opusData || len == 0) return;
                tailrtc_send_audio_packet(transport_, opusData, len, rtpTs48k);
            });
        }
    } else if (loopback_.running()) {
        loopback_.stop();
    }
}

bool Session::answer(const std::string& offer, const std::vector<std::string>& hostIps, bool audio,
                     std::string& sdpOut, std::string& errOut,
                     const std::string& codec, const std::string& preferredCodec, bool allowLan,
                     int hevcLevel, int maxWidth, int maxHeight, bool hdr, bool dataSaver) {
    std::lock_guard lock(negotiation_);
    if (!transport_) {
        errOut = "Session is closed";
        return false;
    }
    const char* ipPtrs[16];
    size_t ipCount = 0;
    bool allLoopback = true;
    for (const auto& ip : hostIps) {
        if (ip.empty()) continue;
        if (ipCount < std::size(ipPtrs)) {
            ipPtrs[ipCount++] = ip.c_str();
            if (ip != "127.0.0.1" && ip != "::1") allLoopback = false;
        }
    }
    if (ipCount == 0) {
        errOut = allowLan ? "No local network interface IP available"
                        : "No Tailscale IP address available";
        return false;
    }

    auto extractSdpAttr = [](const std::string& sdp, std::string_view key) -> std::string {
        size_t pos = 0;
        while (pos < sdp.size()) {
            size_t end = sdp.find('\n', pos);
            if (end == std::string::npos) end = sdp.size();
            size_t len = end - pos;
            if (len > 0 && sdp[pos + len - 1] == '\r') --len;
            std::string_view line(sdp.data() + pos, len);
            if (line.size() > key.size() && line.substr(0, key.size()) == key) {
                return std::string(line.substr(key.size()));
            }
            pos = end + 1;
        }
        return {};
    };

    std::string answerBuf(32768, '\0');

    if (!offered_.load(std::memory_order_acquire)) {
        const std::string requested = toUpperAscii(codec);
        const bool autoSelect = requested.empty() || requested == "AUTO";
        const std::string prefUpper = toUpperAscii(preferredCodec);
        const bool asksH265 = (!autoSelect && (requested == "H265" || requested == "HEVC")) ||
                              (autoSelect && (prefUpper == "H265" || prefUpper == "HEVC" || (hdr && display_.hdr)));
        const bool hasHevc = asksH265 ? rtc_.ensureHevcSupported() : rtc_.hevcSupported();
        const bool wantH265 = asksH265 && hasHevc;
        const bool wantMain10 = hdr && display_.hdr && wantH265;
        if (!autoSelect && (requested == "H265" || requested == "HEVC") && !hasHevc) {
            errOut = "Unsupported host codec: " + requested;
            return false;
        }
        if (!autoSelect && requested != "H264" && requested != "H265" && requested != "HEVC") {
            errOut = "Unsupported host codec: " + requested;
            return false;
        }

        tailrtc_set_preferred_codec(transport_, wantH265 ? "H265" : "H264");
        tailrtc_set_prefer_h265_main10(transport_, wantMain10 ? 1 : 0);
        const bool tailscaleOnly = !allowLan && !allLoopback;
        tailrtc_set_tailscale_only(transport_, tailscaleOnly ? 1 : 0);
        tailrtc_set_bitrate_limits(transport_, 300000u, static_cast<uint32_t>(std::max(300000, maxBitrate_)));

        int rc = tailrtc_handle_offer(transport_, offer.c_str(), ipPtrs, ipCount,
                                      answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            errOut = "Invalid SDP offer (code " + std::to_string(rc) + ")";
            return false;
        }
        remoteIceUfrag_ = extractSdpAttr(offer, "a=ice-ufrag:");
        remoteIcePwd_ = extractSdpAttr(offer, "a=ice-pwd:");
        offered_.store(true, std::memory_order_release);
        rateConfigured_ = true;

        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        negotiatedCodec_ = st.negotiated_codec;
        const VideoCodec encCodec = (negotiatedCodec_ == TAILRTC_CODEC_H265) ? VideoCodec::H265 : VideoCodec::H264;
        const H264Profile h264Profile = h264ProfileFromLevelId(st.negotiated_profile_level_id);
        const CaptureLimits limits = (encCodec == VideoCodec::H265)
            ? resolveHevcLimits(st.negotiated_fmtp, hevcLevel)
            : resolveH264Limits(st.negotiated_profile_level_id);
        fitPolicy_ = CaptureFitPolicy{limits, maxWidth, maxHeight};
        stats->maxSize.store((uint64_t(maxWidth) << 32) | uint32_t(maxHeight), std::memory_order_release);
        const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.right - display_.bounds.left)));
        const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.bottom - display_.bounds.top)));
        const PixelSize fitted = fittedPixelSize(nativeW, nativeH, fps_, fitPolicy_.limits,
                                                 fitPolicy_.maxWidth, fitPolicy_.maxHeight);
        startBitrate_ = std::clamp(int(double(fitted.width) * double(fitted.height) * fps_ * 0.06), 1500000, 16000000);
        configureStream(fps_, maxBitrate_, dataSaver, fitted);
        const bool hdrPipeline = wantMain10 &&
                                 negotiatedCodec_ == TAILRTC_CODEC_H265 &&
                                 st.negotiated_h265_profile_id == 2;
        if (waitingForGrant_) deferredVideo_ = DeferredVideo{encCodec, h264Profile, hdrPipeline};
        else startVideoLocked(encCodec, h264Profile, fitPolicy_, hdrPipeline);
        syncAudioLocked(audio && st.audio_enabled != 0);
    } else {
        const std::string newUfrag = extractSdpAttr(offer, "a=ice-ufrag:");
        const std::string newPwd = extractSdpAttr(offer, "a=ice-pwd:");
        if ((!remoteIceUfrag_.empty() && !newUfrag.empty() && newUfrag != remoteIceUfrag_) ||
            (!remoteIcePwd_.empty() && !newPwd.empty() && newPwd != remoteIcePwd_)) {
            errOut = "ICE restart requires a new session";
            return false;
        }
        int rc = tailrtc_renegotiate_offer(transport_, offer.c_str(), ipPtrs, ipCount,
                                           answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            errOut = "SDP renegotiation failed (code " + std::to_string(rc) + ")";
            return false;
        }
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        syncAudioLocked(audio && st.audio_enabled != 0);
    }

    answerBuf.resize(std::strlen(answerBuf.c_str()));
    sdpOut = std::move(answerBuf);
    return true;
}

void Session::updateLimitLocked(PixelSize pixels) {
    encodedSize_ = pixels;
    tr_video_budget_t budget{static_cast<uint32_t>(maxBitrate_), dataSaver_};
    const int cap = static_cast<int>(tr_video_limit(budget, pixels.width, pixels.height, static_cast<uint16_t>(fps_)));
    if (maxBitrateLimit_ != cap) {
        maxBitrateLimit_ = cap;
        lastTargetBitrate_ = std::min(lastTargetBitrate_, cap);
        if (video_ && video_->targetBitrate() > cap) video_->setTargetBitrate(cap);
        tailrtc_set_bitrate_limits(transport_, kMinBitrateBps, static_cast<uint32_t>(cap));
    }
    std::lock_guard lock(stats->mutex);
    stats->captureFps.store(fps_, std::memory_order_relaxed);
    stats->maxBitrate = cap;
    stats->motionLimit.store(dataSaver_ ? tr_video_motion_limit(cap) : 0, std::memory_order_relaxed);
}

void Session::configureStream(int fps, int cap, bool dataSaver, std::optional<PixelSize> pixels) {
    std::lock_guard lock(videoMutex_);
    fps_ = fps;
    maxBitrate_ = cap;
    dataSaver_ = dataSaver;
    updateLimitLocked(pixels.value_or(encodedSize_));
    if (video_) {
        const int target = hasTransportTarget_ ? lastTargetBitrate_ : startBitrate_;
        video_->setTargetBitrate(std::clamp(target, kMinBitrateBps, maxBitrateLimit_));
    }
}

bool Session::updateStream(std::optional<int> fps, std::optional<int> cap, std::optional<bool> showCursor, std::string* err, std::optional<PixelSize> maxSize, std::optional<bool> dataSaver) {
    std::lock_guard lock(negotiation_);
    if (!rateConfigured_) {
        if (err) *err = "Stream is not ready";
        return false;
    }
    if (maxSize) {
        fitPolicy_.maxWidth = maxSize->width;
        fitPolicy_.maxHeight = maxSize->height;
        stats->maxSize.store((uint64_t(maxSize->width) << 32) | uint32_t(maxSize->height), std::memory_order_release);
        stats->forceKeyFrame.store(true, std::memory_order_release);
    }
    if (showCursor && !windowInput_) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    const int nextFps = fps.value_or(fps_), nextCap = cap.value_or(maxBitrate_);
    const bool nextSaver = dataSaver.value_or(dataSaver_);
    if (fps_ != nextFps || maxBitrate_ != nextCap || dataSaver_ != nextSaver)
        configureStream(nextFps, nextCap, nextSaver);
    return true;
}

bool Session::switchDisplay(Display display, std::optional<int> fps, std::optional<int> cap,
                            std::optional<bool> showCursor,
                            std::optional<std::string> expectedDisplayId, std::optional<bool> dataSaver) {
    std::lock_guard lock(negotiation_);
    if (windowInput_ || display.target) return false;
    if (closed_.load(std::memory_order_acquire) || !rateConfigured_) return false;
    if (expectedDisplayId && display_.id != *expectedDisplayId && display_.id != display.id) return true;
    VideoPipeline* vp = nullptr;
    PixelSize previousSize;
    {
        std::lock_guard vlock(videoMutex_);
        vp = video_.get();
        previousSize = encodedSize_;
    }
    if (!vp) return false;

    const bool prevSaver = dataSaver_;
    const bool nextSaver = dataSaver.value_or(dataSaver_);
    const int prevFps = fps_;
    const int prevCap = maxBitrate_;
    const int prevStartBitrate = startBitrate_;
    const bool prevCursor = stats->showCursor.load(std::memory_order_relaxed);

    const int nextFps = fps.value_or(fps_);
    const int nextCap = cap.value_or(maxBitrate_);
    const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, display.bounds.right - display.bounds.left)));
    const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, display.bounds.bottom - display.bounds.top)));
    const PixelSize fitted = fittedPixelSize(nativeW, nativeH, nextFps, fitPolicy_.limits,
                                             fitPolicy_.maxWidth, fitPolicy_.maxHeight);
    startBitrate_ = std::clamp(int(double(fitted.width) * double(fitted.height) * nextFps * 0.06), 1500000, 16000000);
    const bool rateChanged = fps_ != nextFps || maxBitrate_ != nextCap || startBitrate_ != prevStartBitrate ||
                             prevSaver != nextSaver || (nextSaver && previousSize != fitted);
    if (showCursor) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    if (rateChanged) {
        configureStream(nextFps, nextCap, nextSaver, fitted);
    }

    if (!vp->switchDisplay(display)) {
        startBitrate_ = prevStartBitrate;
        stats->showCursor.store(prevCursor, std::memory_order_relaxed);
        if (rateChanged) {
            configureStream(prevFps, prevCap, prevSaver, previousSize);
        }
        return false;
    }

    display_ = std::move(display);
    {
        std::lock_guard dlock(displayIdMutex_);
        displayId_ = display_.id;
    }
    if (textFocus_) textFocus_->cancel();
    input_.release();
    input_.setBounds(display_.bounds);
    return true;
}

std::string Session::currentDisplayId() const {
    std::lock_guard dlock(displayIdMutex_);
    return displayId_;
}

void Session::displayChanged() {
    sendMessage("display-configuration-changed");
}

void Session::sendMessage(const std::string& text) {
    if (!transport_ || !dcOpen_.load(std::memory_order_acquire)) return;
    tailrtc_send_datachannel(transport_, text.data(), text.size());
}

void Session::sendBinary(const uint8_t* data, size_t len) {
    if (!transport_ || !dcOpen_.load(std::memory_order_acquire) || !data || len == 0) return;
    tailrtc_send_datachannel_binary(transport_, data, len);
}

void Session::sendBinary(const std::vector<uint8_t>& data) {
    sendBinary(data.data(), data.size());
}

bool Session::expired() const {
    if (closed_.load(std::memory_order_acquire)) return true;
    if (!connected_.load(std::memory_order_acquire)) {
        return std::chrono::steady_clock::now() - created_ > std::chrono::seconds(40);
    }
    if (!transport_) return true;
    // 只建立 ICE 而始终没有可靠控制通道，不能占用还原队列或长期保留未控制的连接。
    if (windowInput_ && !dcOpen_.load(std::memory_order_acquire) &&
        std::chrono::steady_clock::now() - created_ > std::chrono::seconds(40)) return true;
    tailrtc_stats_t st{};
    tailrtc_get_stats(transport_, &st);
    const uint64_t signals = st.rtcp_rr_received + st.pli_count + st.fir_count + st.nack_count +
                             peerEventCount_.load(std::memory_order_relaxed);
    std::lock_guard lock(livenessMutex_);
    return isActiveStreamPeerTimedOut(liveness_, GetTickCount64(), st.connected != 0,
                                      st.rtcp_rr_received, signals, st.frames_sent);
}

SessionDiag Session::diagnostics() const {
    SessionDiag d;
    if (closed_.load(std::memory_order_acquire)) {
        d.connectionState = "closed";
        d.iceState = "closed";
    } else if (transport_) {
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        if (st.connected) {
            d.connectionState = "connected";
            d.iceState = "connected";
        } else if (st.ice_connected) {
            d.connectionState = "connecting";
            d.iceState = "connected";
        } else if (offered_.load(std::memory_order_acquire)) {
            d.connectionState = "connecting";
            d.iceState = "checking";
        } else {
            d.connectionState = "new";
            d.iceState = "new";
        }
    } else {
        d.connectionState = "new";
        d.iceState = "new";
    }
    d.connectedAtMs = connectedAtMs_.load(std::memory_order_relaxed);
    std::lock_guard lock(stats->mutex);
    d.encoder = stats->backend;
    d.capture = stats->capture;
    d.colorConvert = stats->colorConvert;
    d.error = stats->error;
    d.errorCode = stats->errorCode;
    d.width = stats->width;
    d.height = stats->height;
    d.fps = stats->captureFps.load(std::memory_order_relaxed);
    d.framesEncoded = stats->frames;
    d.hdr = stats->hdr;
    d.dataSaver = stats->motionLimit.load(std::memory_order_relaxed) != 0;
    return d;
}

} // namespace tv
