#pragma once
#include "TailHTTP.h"
#include "DirectNetwork.h"
#include "rtc/Session.h"
#include <mutex>

namespace tv::apps {
// 每个别名拥有独立的校验值、限速计数和控制权。启动完成后不可重新绑定目标。
class Share {
public:
    Share(std::string id, std::shared_ptr<WindowTarget> target) : id_(std::move(id)), target_(std::move(target)) {}
    const std::string& id() const { return id_; }
    HWND window() const { return target_->handle(); }
    // 仅启动监听前在本机设置，不保留明文。
    bool setCode(std::string_view code);
    void connect(Rtc& rtc, const std::string& ip, const http::Request& request, http::Response& response);
    void disconnect(const http::Request& request, http::Response& response);
    // 回收超时会话；返回 false 意味着本地授权的窗口实例已经消失。
    bool sweep();
private:
    bool selectDisplay(Display& out) const;
    const std::string id_;
    const std::shared_ptr<WindowTarget> target_;
    DirectConfig credential_;
    std::mutex mutex_;
    ULONGLONG period_ = 0;
    unsigned attempts_ = 0;
    ULONGLONG diagnosticAt_ = 0;
    // 每次成功协商都产生全新撤销凭据，旧页面无权结束后续连接。
    std::string lease_;
    std::unique_ptr<Session> session_;
};

// 专用 HTTPS 端口不注册任何桌面、文件、剪贴板或管理接口。
class AppServer {
public:
    // 由主线程在运行前逐项添加，运行中列表只读，各共享项独立串行处理连接。
    bool add(const std::string& id, std::shared_ptr<WindowTarget> target, std::string_view code);
    int run(const std::string& ip, int port, const std::atomic_bool& stop);
private:
    Share* find(const std::string& id) const;
    Rtc rtc_;
    std::vector<std::unique_ptr<Share>> shares_;
};
}
