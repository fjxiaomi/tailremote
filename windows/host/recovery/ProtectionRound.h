#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tv::recovery {
// 只绑定同一登录实例，不凭会话号或同名 Windows 账户决定锁定对象。
struct Login {
    uint32_t session{};
    int64_t logonTime{};
    bool valid() const { return session && session != UINT32_MAX && logonTime > 0; }
    bool operator==(const Login&) const = default;
};

// 由监护进程为通过身份核验的工作进程实例分配 worker，绝不使用可复用的裸 PID。
// slot 是固定的本机授权行；generation 随同一行每次实际取得控制权而递增。
struct Controller {
    uint64_t worker{}, slot{}, generation{};
    bool operator==(const Controller&) const = default;
};

// 仅用于已通过独立桌面授权且实际解锁的这一轮。所有事件由同一监护线程串行提交，
// 时间使用主机单调时钟；不得将浏览器请求、页面心跳或面板存活直接作为事件来源。
class ProtectionRound final {
public:
    enum class Phase { Idle, Waiting, Active, Draining, Locking, LockFailed, Locked, SignedOut };
    enum class Observation { Unknown, Unlocked, Locked, SignedOut };
    enum class Action { None, StopInput, RequestLock, ReportFailure, RemoveCurtains };
    Phase phase() const { return phase_; }
    std::size_t count() const { return controls_.size(); }
    // 授权范围、实际解锁实例必须一致。普通应用连接、现场解锁和其他登录不能启动保护周期。
    bool begin(Login authorized, Login unlocked, uint64_t now);
    // 布局变更前立即冻结。重绘失败、遮挡越界或监护丢失时调用 stop，不能仅报告进度。
    void pause(uint64_t now);
    bool covered(uint64_t now);
    void stop();
    // 建立和接管只能在可靠控制通道就绪后上报。新代次原位替换，旧通知不能清除新连接。
    bool connect(Login source, Controller id, uint64_t now);
    bool renew(Controller id, uint64_t now);
    void disconnect(Controller id);
    void workerExited(uint64_t worker);
    // 调用者还须检查原 HWND、托管游戏及输入坐标归属；这里只判断本轮和新帧门槛。
    bool allowInput(Controller id, uint64_t freshFrame, uint64_t now) const;
    // 先停输入并释放全部按键，再由交互会话的代理执行锁定。请求返回成功不是锁定确认。
    Action poll(Login observed, Observation status, bool inputStopped, uint64_t now);
private:
    struct Entry { Controller id; uint64_t since, last; };
    bool accepting() const { return phase_ == Phase::Waiting || phase_ == Phase::Active; }
    void expire(uint64_t now);
    Login login_{};
    Phase phase_{Phase::Idle};
    std::vector<Entry> controls_;
    uint64_t started_{}, checking_{}, verified_{}, lockAt_{};
    bool checkingLayout_{}, stopSent_{}, drainReported_{};
    unsigned attempts_{};
};
}
