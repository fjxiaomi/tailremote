#pragma once
#include "media/CapturePolicy.h"
#include "Input.h"
#include "WindowInput.h"
#include "WindowRestore.h"
#include "focus/TextFocusProbe.h"
#include "Loopback.h"
#include "RtcMedia.h"
#include <tailrtc.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace tv {
struct Rtc {
    Rtc();
    ~Rtc();
    Rtc(const Rtc&) = delete;
    Rtc& operator=(const Rtc&) = delete;
    void startHevcProbe();
    bool hevcSupported() const { return hevc_.load(std::memory_order_acquire); }
    bool ensureHevcSupported();
private:
    std::atomic_bool hevc_{false};
    std::atomic_bool probeStarted_{false};
    std::thread probeThread_;
};

struct SessionDiag {
    std::string connectionState;
    std::string iceState;
    std::string encoder;
    std::string capture;
    std::string colorConvert;
    std::string error;
    std::string errorCode;
    int width = 0;
    int height = 0;
    int fps = 0;
    int framesEncoded = 0;
    bool hdr = false;
    bool dataSaver = false;
    uint64_t connectedAtMs = 0;
};

// 只在本机验证原窗口恢复情况。记录采集、输入活动时间和已合成游戏的身份，不保存像素或输入内容。
struct WindowActivity {
    uint64_t frameAt{}, inputAt{};
    HWND game{};
};

struct ProcessSessionState;

class Session {
public:
    Session(Rtc&, Display, int fps, int maxBitrate, bool showCursor = false,
            Input::InputSink inputSink = nullptr, void* inputSinkCtx = nullptr);
    ~Session();
    // 立即停止接受输入和发送新画面，补发按键释放。无需先等待编码器或网络线程退出。
    void closeSession();
    // 仅由应用共享服务在协商和巡检时调用。返回假时应回收会话，不撤销本机窗口绑定。
    bool syncWindowState(const ProcessSessionState& state);
    // 仅统计当前已发送画面的交互代次，排除断开状态的缓存或还原中的暂态。
    WindowActivity windowActivity();
    // 仅由本行的连接巡检串行调用，不向未授权页面发送采集信息。
    void publishWindowRates();
    bool valid() const { return transport_ != nullptr; }
    // 必须在协商前预留接管；只做传输握手，旧控制者释放按键之前不启动新采集或投递输入。
    bool reserveWindowControl();
    bool grantWindowControl();
    // 传输就绪不代表已获控制权；候选连接不参与工作进程的控制者计数。
    bool controlConnected() const { return !waitingForGrant_.load(std::memory_order_acquire) && transportReady(); }
    bool transportReady() const {
        return connected_.load(std::memory_order_acquire) && dcOpen_.load(std::memory_order_acquire) &&
               !closed_.load(std::memory_order_acquire);
    }

    bool updateStream(std::optional<int> fps, std::optional<int> maxBitrate,
                      std::optional<bool> showCursor = std::nullopt, std::string* err = nullptr,
                      std::optional<PixelSize> maxSize = std::nullopt,
                      std::optional<bool> dataSaver = std::nullopt);
    bool switchDisplay(Display display, std::optional<int> fps, std::optional<int> maxBitrate,
                       std::optional<bool> showCursor = std::nullopt,
                       std::optional<std::string> expectedDisplayId = std::nullopt,
                       std::optional<bool> dataSaver = std::nullopt);
    std::string currentDisplayId() const;
    bool answer(const std::string& offer, const std::vector<std::string>& hostIps, bool audio,
                std::string& sdpOut, std::string& errOut,
                const std::string& codec = "", const std::string& preferredCodec = "",
                bool allowLan = false, int hevcLevel = 0, int maxWidth = 0, int maxHeight = 0,
                bool hdr = false, bool dataSaver = false);
    std::shared_ptr<StreamStats> stats = std::make_shared<StreamStats>();
    SessionDiag diagnostics() const;
    bool expired() const;
    void displayChanged();
    void sendMessage(const std::string& text);
    void sendBinary(const uint8_t* data, size_t len);
    void sendBinary(const std::vector<uint8_t>& data);

private:
    friend struct SessionBitrateTestAccess;
    friend struct AppInputTestAccess;
    static void onConnectedCb(void* ud);
    static void onDisconnectedCb(void* ud);
    static void onRequestKeyframeCb(void* ud);
    static void onTargetBitrateCb(void* ud, uint32_t bps);
    static void onDataChannelOpenCb(void* ud, const char* label);
    static void onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len);

    void configureStream(int fps, int maxBitrate, bool dataSaver, std::optional<PixelSize> pixels = std::nullopt);
    void updateLimitLocked(PixelSize pixels);
    void startVideoLocked(VideoCodec codec, H264Profile h264Profile, CaptureFitPolicy fitPolicy, bool hdr = false);
    void syncAudioLocked(bool wantAudio);

    Rtc& rtc_;
    Display display_;
    // 输入接收器需比 Input 活得更久，以处理断线释放。
    std::unique_ptr<WindowInput> windowInput_;
    Input input_;
    std::unique_ptr<TextFocusProbe> textFocus_;
    tailrtc_t* transport_ = nullptr;
    tailrtc_video_codec_t negotiatedCodec_ = TAILRTC_CODEC_H264;
    CaptureFitPolicy fitPolicy_{};
    std::unique_ptr<VideoPipeline> video_;
    Loopback loopback_;

    int fps_, maxBitrate_, startBitrate_;
    bool dataSaver_ = false;
    PixelSize encodedSize_{};
    // 只在 negotiation_ 内写入和取出延迟启动参数；网络回调仅查看原子门禁。
    struct DeferredVideo { VideoCodec codec; H264Profile profile; bool hdr; };
    std::optional<DeferredVideo> deferredVideo_;
    std::atomic_bool waitingForGrant_{false};
    std::atomic_bool offered_{false};
    bool rateConfigured_ = false;
    std::string remoteIceUfrag_;
    std::string remoteIcePwd_;
    std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
    std::atomic_bool connected_{false};
    std::atomic_bool closed_{false};
    // 输入检查和登录会话状态切换串行，避免刚释放按键又收到上一代的按下；编码线程仅发布已发送代次。
    std::mutex windowStateMutex_;
    WindowRestore restore_; // 受 windowStateMutex_ 保护；断线时由析构函数释放还原占位。
    bool restoreNotice_ = false;
    std::atomic_uint64_t windowReadyGeneration_{0};
    uint64_t windowInputAt_ = 0; // 仅在 windowStateMutex_ 内更新，不含按键或指针位置。
    WindowSessionMode windowMode_ = WindowSessionMode::Interactive;
    bool windowStalled_ = false; // 锁屏或断开 RDP 后没有新画面时暂停输入，刷新成功后恢复。
    uint64_t windowChangedAt_ = 0;
    // 采集线程也能因切换到离屏绘制而换代。只在输入线程完成旧按键释放后才接受新一代输入。
    uint64_t windowInputGeneration_ = 1;
    // 切换采集代次后重新采样，防止跨 RDP 断开/恢复的停顿被计入另一种模式。
    uint64_t rateAt_{}, rateGeneration_{}, rateCaptured_{};
    int rateEncoded_{};
    uint64_t nextWindowNotice_ = 0; // 等待首帧时限频发送诊断，避免数据通道稍晚建立时漏报。
    std::atomic_bool dcOpen_{false};
    std::atomic<uint64_t> connectedAtMs_{0};
    std::atomic<uint64_t> lastKeyframeReqMs_{0};
    std::atomic<uint64_t> lastSasReqMs_{0};
    std::atomic<uint64_t> peerEventCount_{0};
    bool timerPeriodActive_ = false;
    int maxBitrateLimit_ = 25000000;
    int lastTargetBitrate_ = 4000000;
    bool hasTransportTarget_ = false;
    mutable std::mutex negotiation_;
    std::mutex videoMutex_;
    mutable std::mutex displayIdMutex_;
    mutable std::mutex livenessMutex_;
    mutable ActiveStreamLivenessState liveness_;
    std::string displayId_;
};
} // namespace tv
