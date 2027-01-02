#pragma once
#include "../ShareWorker.h"
#include "../guard/GuardClient.h"
#include "RecoveryTrace.h"
#include "recovery/DisplayTopology.h"

namespace tv::apps {
// 在面板线程检查 Apps 原授权及当前 Windows 登录。监护服务的安装、卸载必须另经本机确认。
class RecoveryCheck final {
public:
    bool show(HWND owner, const AppServer& server, const std::unique_ptr<ShareWorker>& worker, size_t row);
private:
    static INT_PTR CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l);
    void update(bool begin, int deviceAction = 0);
    void updateDevice(LocalActivity* activity, DevicePairing::Context context, int action);
    DevicePairing device_;
    // 已配对时，控制台恢复后的证据必须来自经过再次核验的原手机页面。
    bool requireDevice_{}, recoveryIssued_{};
    uint64_t consoleAt_{}, promptedGeneration_{};
    void append(const wchar_t* text);
    // 只在已确认的物理控制台枚举输出，不将监视器信息发往网页。
    void checkDisplays(bool console, bool rdp, ULONGLONG now);
    recovery::DisplayTopology layout_;
    ULONGLONG nextLayoutCheck_{};
    // 安装器在独立的已授权进程中运行；面板只轮询句柄和只读的 SCM 状态。
    void updateGuard(DWORD session, bool interactive);
    HANDLE setup_{};
    bool prompting_{};
    guard::Snapshot events_{};
    void close();
    HWND window_{};
    const AppServer* server_{};
    const std::unique_ptr<ShareWorker>* worker_{};
    size_t row_{};
    std::wstring history_;
    RecoveryTrace trace_;
    // 首次记录时固定身份，不能在重新添加同一别名、重启进程或切换游戏时换成新实例。
    std::weak_ptr<WindowTarget> original_;
    std::shared_ptr<WindowTarget> game_;
    DWORD workerPid_{};
};
}
