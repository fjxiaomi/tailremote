#pragma once
#include "Desktop.h"
#include <chrono>

namespace tv {
// 仅用于已授权的断开 RDP 会话。让窗口向私有位图绘制，不读取桌面或前台窗口。
class WindowPaintCapture final {
public:
    explicit WindowPaintCapture(std::shared_ptr<WindowTarget> target);
    ~WindowPaintCapture();
    WindowPaintCapture(const WindowPaintCapture&) = delete;
    WindowPaintCapture& operator=(const WindowPaintCapture&) = delete;
    // 按协商帧率调度一个在途任务。等待帧和等待下一次绘制共用本次预算，只有原窗口和布局仍匹配才交付。
    CaptureResult read(unsigned timeout, SIZE& size, int width, int height, std::vector<uint8_t>& nv12, int fps);
    WindowPaintStatus status() const { return status_; }
    bool usesFullPaint() const { return rootMethod_ == Method::Full || (client_ && gameMethod_ == Method::Full); }
private:
    // 工作台与游戏独立探测。普通绘制缺少内容时改用兼容绘制，切换游戏后重新选择。
    enum class Method { Probe, Confirm, Fast, Full };
    struct Frame;
    Method rootMethod_ = Method::Probe, gameMethod_ = Method::Probe;
    void clearMenu();
    std::shared_ptr<WindowTarget> target_, client_, menuOwner_;
    std::shared_ptr<WindowMenu> menu_;
    std::shared_ptr<Frame> pending_;
    // 精确到一帧的调度使用单调高精度时钟，避免 30 FPS 被系统毫秒计时粒度截断。
    std::chrono::steady_clock::time_point nextPaint_{};
    ULONGLONG nextSearch_ = 0;
    WindowPaintStatus status_ = WindowPaintStatus::Waiting;
};
}
