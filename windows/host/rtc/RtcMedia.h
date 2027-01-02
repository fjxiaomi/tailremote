#pragma once
#include "media/CaptureFit.h"
#include "media/Encoder.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace tv {
struct StreamStats {
    std::mutex mutex;
    std::string backend;
    std::string capture;
    std::string colorConvert;
    std::string error;
    std::string errorCode;
    int frames = 0, targetBitrate = 0;
    std::atomic_int captureFps{60};
    std::atomic_uint64_t maxSize{0};
    std::atomic_bool showCursor{false};
    std::atomic_bool forceKeyFrame{false};
    // 数据通道只提交请求，WGC 对象仅在采集线程上操作。频繁输入合并成一个待确认的变化。
    std::atomic_bool windowInteraction{false};
    std::atomic_bool refreshWindow{false};
    // 锁屏、解锁和 RDP 连接状态变化均递增代次。旧帧池、旧编码器的迟到数据不能恢复新代次的输入权限。
    std::atomic_uint64_t windowGeneration{1};
    // 采集线程发现最小化时先封闭旧画面，巡检线程验证恢复后的尺寸并换代后才重开帧池。
    std::atomic_bool windowMinimized{false};
    // 只记录实际采集到的窗口帧，编码器周期重发的静止画面不更新计时。
    std::atomic_uint64_t windowFrameAt{0};
    // 窗口源交付次数，和采集目标帧率、编码器输出次数、浏览器解码次数分别统计。
    std::atomic_uint64_t windowFrames{0};
    // 采集线程发布离屏绘制状态，服务端据此区分应用空白、游戏空白和无响应。
    std::atomic<WindowPaintStatus> windowPaint{WindowPaintStatus::Off};
    std::atomic_int motionLimit{0};
    int maxBitrate = 0;
    int width = 0, height = 0;
    bool hdr = false;
    double seconds = 0;
};

class VideoPipeline {
public:
    using PacketCallback = std::function<void(const EncodedPacket& packet, uint32_t rtpTs90k, uint64_t generation)>;

    VideoPipeline(Display display,
                  std::shared_ptr<StreamStats> stats,
                  VideoCodec codec,
                  H264Profile h264Profile,
                  CaptureFitPolicy fitPolicy,
                  int initialBitrate,
                  PacketCallback onPacket,
                  std::function<void(RECT)> onBoundsChanged = {},
                  std::function<void()> onFatalStop = {},
                  std::function<void(bool)> onCursorEmbedded = {},
                  std::function<void(const char*)> onCursorShape = {},
                  bool hdr = false,
                  std::function<void(PixelSize)> onSize = {});
    ~VideoPipeline();

    void setTargetBitrate(int bps);
    int targetBitrate() const { return targetBitrate_.load(std::memory_order_relaxed); }
    bool switchDisplay(Display nextDisplay);

private:
    std::atomic_int targetBitrate_{4000000};
    std::mutex switchMutex_;
    std::condition_variable switchCv_;
    std::optional<Display> pendingDisplay_;
    uint64_t switchSeq_ = 0;
    uint64_t completedSeq_ = 0;
    uint64_t cancelledSeq_ = 0;
    bool switchOk_ = false;
    bool workerExited_ = false;
    std::jthread worker_;
};
} // namespace tv
