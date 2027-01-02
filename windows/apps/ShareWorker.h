#pragma once
#include "AppServer.h"

namespace tv::apps {
// 一个面板同时只管理一轮共享。网络、采集及编码均在这一轮的独立进程内运行，
// 面板保留原始窗口授权，停止后可复用列表，不必等驱动无限期退出。
class ShareWorker final {
public:
    static std::unique_ptr<ShareWorker> start(const AppServer& server, const std::string& ip, int port);
    static int run(HANDLE mapping);
    ~ShareWorker();
    ShareWorker(const ShareWorker&) = delete;
    ShareWorker& operator=(const ShareWorker&) = delete;
    void stop();
    bool stopping() const { return deadline_ != 0; }
    const char* fingerprint() const;
    // 仅读取本轮映射中的行状态，不等待网络线程或采集线程。
    bool controlled(size_t row) const;
    // 仅在面板线程当次轮询内使用，不能跨工作进程的退出或替换保留指针。
    LocalActivity* activity(size_t row);
    DWORD pid() const { return page_ ? GetProcessId(process_) : 0; }
    // 仅在界面定时器调用。未退出时立即返回 false，绝不在消息循环中等待工作进程。
    bool finished(std::string& error);
private:
    ShareWorker() = default;
    struct Page;
    Page* page_{};
    HANDLE job_{};
    HANDLE process_{};
    ULONGLONG deadline_{};
    bool timedOut_{};
};
}
