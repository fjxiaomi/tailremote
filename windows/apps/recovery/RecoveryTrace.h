#pragma once
#include <cstdint>

namespace tv::apps {
// 只记录本机能证实的里程碑；不能据此推测操作者是谁，或声称手机已经正确解码。
class RecoveryTrace {
public:
    enum class Step { Idle, Rdp, Disconnected, Console, Streaming, Relocked, Invalid, Timeout };
    enum class Protocol { Unknown, Rdp, Console };
    struct Sample {
        uint64_t now{};
        uint32_t session{}, console{};
        int64_t logonTime{};
        Protocol protocol{};
        bool detached{}, unlocked{}, locked{}, original{}, linked{};
        uint64_t frameAt{}, inputAt{};
        // 同一会话的系统通知：面板在断开期间若暂停调度，可用它们补证断开和控制台接回顺序。
        uint64_t remoteDisconnect{}, consoleConnect{};
    };
    Step step() const { return step_; }
    bool active() const { return step_ >= Step::Rdp && step_ <= Step::Streaming; }
    // 基线必须有原 RDP 会话和 Apps 实际控制。单独打开网页、空闲监听或接管询问不能开始检查。
    bool start(const Sample& s) {
        if (active() || !s.session || s.session == UINT32_MAX || s.logonTime <= 0 || s.protocol != Protocol::Rdp ||
            !s.unlocked || s.locked || s.detached || !s.original || !s.linked ||
            !s.frameAt || s.frameAt > s.now || s.now-s.frameAt > 10000) return false;
        *this = RecoveryTrace{};
        original_ = s.session;
        logonTime_ = s.logonTime;
        started_ = s.now;
        step_ = Step::Rdp;
        return true;
    }
    // 必须依次看到断开、同一会话成为物理控制台、恢复后的新画面和实际输入，再记录手动锁屏。
    Step observe(const Sample& s) {
        if (!active()) return step_;
        if (!s.original || (s.session && s.session != original_) || (s.logonTime > 0 && s.logonTime != logonTime_))
            return step_ = Step::Invalid;
        if (s.now < started_ || s.now-started_ >= 900000) return step_ = Step::Timeout;
        // 切换时控制台编号可临时为 0xffffffff，断开必须由 WTS 的明确状态证实。
        if (step_ == Step::Rdp) {
            if (!s.session || s.logonTime != logonTime_) return step_;
            if (s.detached && s.console != UINT32_MAX && s.console != original_) return step_ = Step::Disconnected;
            if (s.remoteDisconnect <= started_ || s.consoleConnect <= s.remoteDisconnect || s.consoleConnect > s.now ||
                s.protocol != Protocol::Console || s.console != original_ || !s.unlocked || s.locked || s.detached) return step_;
            step_ = Step::Disconnected;
        }
        // 不能把协议查询失败、重新接入 RDP 或不同的登录实例当作物理控制台恢复。
        if (!s.session || s.logonTime != logonTime_ || s.console != original_ || s.protocol != Protocol::Console) {
            consoleSince_ = 0;
            return step_ = Step::Disconnected;
        }
        if (s.locked && !s.unlocked && step_ == Step::Streaming) return step_ = Step::Relocked;
        if (!s.unlocked || s.locked || s.detached) {
            consoleSince_ = 0;
            return step_ = Step::Disconnected;
        }
        if (step_ == Step::Disconnected) {
            consoleSince_ = s.now;
            return step_ = Step::Console;
        }
        // 只认返回控制台后的活动；旧代次、缓存重发或只建立了传输的连接不满足条件。
        if (s.linked && s.inputAt > consoleSince_ && s.frameAt > s.inputAt && s.frameAt <= s.now &&
            s.now-s.frameAt <= 10000)
            step_ = Step::Streaming;
        return step_;
    }
private:
    Step step_ = Step::Idle;
    uint32_t original_ = 0;
    int64_t logonTime_ = 0;
    uint64_t started_ = 0, consoleSince_ = 0;
};
}
