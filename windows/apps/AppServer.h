#pragma once
#include "TailHTTP.h"
#include "DirectNetwork.h"
#include "rtc/Session.h"
#include "recovery/DevicePairing.h"
#include <array>
#include <mutex>
#include <thread>

namespace tv::apps {
// 每轮授权、工作进程配置和连接状态按同一列表顺序逐项对应。
inline constexpr size_t maxShares = 16;

// 控制台和图形面板必须使用相同的窗口绑定失败原因。
const char* bindErrorMessage(WindowTarget::BindError error);

// 本机面板只读取同一次巡检的样本。工作进程是唯一写入方，奇数版本表示发布尚未完成。
struct LocalActivity {
    static_assert(std::atomic_uint64_t::is_always_lock_free && std::atomic_uintptr_t::is_always_lock_free);
    // generation 为控制租约代次，独立于采集重建和画面代次；heartbeat 只由实际连接巡检刷新。
    struct Sample {
        uint64_t generation{}, heartbeat{};
        WindowActivity window{};
        bool live(uint64_t now) const { return generation && heartbeat && now >= heartbeat && now-heartbeat < 5000; }
    };
    std::atomic_uint64_t sequence{}, generation{}, heartbeat{}, frameAt{}, inputAt{};
    std::atomic_uintptr_t game{};
    std::atomic_bool observing{};
    DevicePort device; // 本行的机主核验通道，不含任何桌面权限。

    void publish(const Sample& sample) {
        ++sequence;
        generation = sample.generation;
        heartbeat = sample.heartbeat;
        frameAt = sample.window.frameAt;
        inputAt = sample.window.inputAt;
        game = reinterpret_cast<UINT_PTR>(sample.window.game);
        ++sequence;
    }
    // 正在写入不是断开。监护端遇到不一致样本保留上一次的时间戳，绝不能用重读延长心跳。
    std::optional<Sample> read() const {
        for (int i = 0; i < 3; ++i) {
            const auto start = sequence.load();
            if (start & 1) continue;
            Sample sample{generation.load(), heartbeat.load(),
                          {frameAt.load(), inputAt.load(), reinterpret_cast<HWND>(game.load())}};
            if (start == sequence.load()) return sample;
        }
        return std::nullopt;
    }
};

// 每个别名拥有独立的校验值、限速计数和控制权。启动完成后不可重新绑定目标。
class Share {
public:
    Share(std::string id, std::shared_ptr<WindowTarget> target, WindowAccess access)
        : id_(std::move(id)), target_(std::move(target)), access_(access) {}
    const std::string& id() const { return id_; }
    HWND window() const { return target_->handle(); }
    HWND gameLayer() const { return target_->gameLayer(); }
    bool valid() const { return target_->valid(); }
    // 停止监听时先撤销控制并释放按键，不等待正在协商的请求。
    void beginStop();
    // 回收会话及其凭据。调用时须持有本应用的锁，或已等待所有 HTTP 请求退出。
    void stop();
    // 仅启动监听前在本机设置，不保留明文。
    bool setCode(std::string_view code);
    void connect(Rtc& rtc, const std::string& ip, const http::Request& request, http::Response& response,
                 const std::atomic_bool& stopping);
    void disconnect(const http::Request& request, http::Response& response);
    // 只允许已在控制本窗口的当前租约回复本机发出的挑战，网络端不能开始或批准配对。
    void deviceReply(const http::Request& request, http::Response& response);
    // 回收超时会话；返回 false 意味着本地授权的窗口实例已经消失。
    bool sweep();
private:
    friend class ShareWorker;
    friend class AppServer;
    friend class RecoveryCheck;
    friend struct AppShareTestAccess;
    // 以下方法仅在本行持锁时使用。撤销候选连接不影响已在控制的连接。
    // 输入同步关闭后，等待驱动及 RTC 线程的工作转交给回收槽，不阻塞本行后续协商。
    void retire(std::unique_ptr<Session> session);
    bool hasCapacity() const;
    void cancelPending();
    void advanceTakeover(const ProcessSessionState& state, ULONGLONG now);
    void publishControl();
    bool selectDisplay(Display& out) const;
    const std::string id_;
    const std::shared_ptr<WindowTarget> target_;
    // 锁屏与原 RDP 会话断开后的权限由主机固定，浏览器的请求及接管不能扩大范围。
    const WindowAccess access_;
    DirectConfig credential_;
    // 授权码检查不能被旧视频会话的退出阻塞，失败计数也不能因竞争、接管或 RDP 切换增加。
    std::timed_mutex authMutex_;
    std::timed_mutex mutex_;
    ULONGLONG period_ = 0;
    unsigned attempts_ = 0;
    ULONGLONG diagnosticAt_ = 0;
    // 每次成功协商都产生全新撤销凭据，旧页面无权结束后续连接。
    std::string lease_;
    // 首次冲突时生成，只标识本次待接管的连接，不能代替授权码或撤销凭据。
    std::string takeoverToken_;
    std::unique_ptr<Session> session_;
    // 等待新的输入通道建立，最多一个候选。确认框、错误授权和协商中的候选均不占控制名额。
    std::unique_ptr<Session> pending_;
    std::string pendingLease_;
    ULONGLONG deadline_{};
    uint64_t generation_{};
    std::string lastDeviceMessage_, answeredNonce_; // 避免重复弹窗和覆盖已提交的签名。
    // 本行状态映射在所有会话和请求退出后才解除；仅本机打开检查窗口时发布窗口观测值。
    LocalActivity* activity_ = nullptr;
    // 每行合计最多三个实例：一份尚在收尾的采集、一份当前控制和一份候选。
    // 线程由共享项持有，析构时先等待线程退出，再销毁窗口绑定和 RTC 上下文。
    struct Cleanup {
        std::atomic_bool busy{};
        std::jthread thread;
    };
    std::array<Cleanup, 3> cleanup_{};
};

// 每轮监听独占一块匿名共享内存。面板在 ready 发布后读取指纹，进程退出后读取错误。
struct ServerStatus {
    std::atomic_bool ready{false};
    // 只向本机面板发布各行是否有控制连接，不暴露会话内容或凭据。
    LocalActivity activity[maxShares];
    char fingerprint[96]{};
    char error[320]{};
};

// 专用 HTTPS 端口不注册任何桌面、文件、剪贴板或管理接口。
class AppServer {
public:
    // 由主线程在运行前逐项添加，运行中列表只读，各共享项独立串行处理连接。
    bool add(const std::string& id, std::shared_ptr<WindowTarget> target, std::string_view code,
             WindowAccess access = {});
    size_t size() const { return shares_.size(); }
    const Share& item(size_t i) const { return *shares_.at(i); }
    // 与 add 一样只能在停止状态调用，避免网络回调持有的引用失效。
    void remove(size_t i) { if (i < shares_.size()) shares_.erase(shares_.begin() + i); }
    int run(const std::string& ip, int port, const std::atomic_bool& stop, ServerStatus* status = nullptr);
private:
    friend class ShareWorker;
    bool insert(std::unique_ptr<Share> share);
    Share* find(const std::string& id) const;
    Rtc rtc_;
    std::vector<std::unique_ptr<Share>> shares_;
};
}
