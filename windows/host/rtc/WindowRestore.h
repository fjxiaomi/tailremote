#pragma once
#include "media/WindowTarget.h"

namespace tv {
// 一条控制连接只管理自己的根窗口。由会话巡检串行推进，不在网络或采集回调中等待 UI 线程。
class WindowRestore final {
public:
    enum class Result { Waiting, Capture, Ready, Failed };
    WindowRestore() = default;
    ~WindowRestore() { reset(); }
    WindowRestore(const WindowRestore&) = delete;
    WindowRestore& operator=(const WindowRestore&) = delete;
    bool pending() const { return since_ != 0; }
    void reset();
    // 调用前必须确认已建立控制通道、目标属于原登录会话且允许改变该窗口的显示状态。
    Result advance(const WindowTarget& target, ULONGLONG now, bool fresh);
private:
    // 同一登录会话中的所有工作进程共用还原队列，进程退出时系统回收其占位句柄。
    HANDLE turn_{};
    ULONGLONG since_ = 0, requested_ = 0, visible_ = 0;
    ULONGLONG interval_ = 0;
    unsigned attempts_ = 0;
    bool maximized_ = false, activated_ = false;
};
}
