#include "ProtectionRound.h"
#include <algorithm>

namespace tv::recovery {
namespace {
constexpr uint64_t firstControlMs = 15000, checkMs = 3000, heartbeatMs = 5000, lockWaitMs = 2000;
constexpr unsigned maxRequests = 3;
// 时钟倒退时拒绝续期，不允许下溢把过期连接延长到下一轮。
bool elapsed(uint64_t now, uint64_t then, uint64_t budget) { return now < then || now - then >= budget; }
}

bool ProtectionRound::begin(Login authorized, Login unlocked, uint64_t now) {
    if (phase_ != Phase::Idle || !authorized.valid() || authorized != unlocked) return false;
    login_ = unlocked;
    phase_ = Phase::Waiting;
    started_ = now;
    pause(now);
    return true;
}

void ProtectionRound::pause(uint64_t now) {
    if (!accepting() || checkingLayout_) return;
    checkingLayout_ = true;
    checking_ = now;
}

bool ProtectionRound::covered(uint64_t now) {
    expire(now);
    if (!accepting() || !checkingLayout_) return false;
    checkingLayout_ = false;
    verified_ = now;
    return true;
}

void ProtectionRound::stop() {
    if (!accepting()) return;
    phase_ = Phase::Draining;
    controls_.clear();
}

void ProtectionRound::expire(uint64_t now) {
    if (!accepting()) return;
    std::erase_if(controls_, [&](const Entry& entry) { return elapsed(now, entry.last, heartbeatMs); });
    if ((checkingLayout_ && elapsed(now, checking_, checkMs)) ||
        (phase_ == Phase::Waiting && elapsed(now, started_, firstControlMs)) ||
        (phase_ == Phase::Active && controls_.empty())) stop();
}

bool ProtectionRound::connect(Login source, Controller id, uint64_t now) {
    expire(now);
    if (!accepting() || source != login_ || !id.worker || !id.generation) return false;
    const auto current = std::find_if(controls_.begin(), controls_.end(), [&](const Entry& entry) {
        return entry.id.worker == id.worker && entry.id.slot == id.slot;
    });
    if (current != controls_.end()) {
        if (current->id.generation >= id.generation) return false;
        *current = {id, now, now};
    } else {
        controls_.push_back({id, now, now});
    }
    phase_ = Phase::Active;
    return true;
}

bool ProtectionRound::renew(Controller id, uint64_t now) {
    expire(now);
    for (auto& entry : controls_) {
        if (entry.id != id) continue;
        entry.last = now;
        return true;
    }
    return false;
}

void ProtectionRound::disconnect(Controller id) {
    std::erase_if(controls_, [&](const Entry& entry) { return entry.id == id; });
    if (phase_ == Phase::Active && controls_.empty()) stop();
}

void ProtectionRound::workerExited(uint64_t worker) {
    std::erase_if(controls_, [&](const Entry& entry) { return entry.id.worker == worker; });
    if (phase_ == Phase::Active && controls_.empty()) stop();
}

bool ProtectionRound::allowInput(Controller id, uint64_t freshFrame, uint64_t now) const {
    if (phase_ != Phase::Active || checkingLayout_ || freshFrame <= verified_ || elapsed(now, freshFrame, checkMs))
        return false;
    return std::any_of(controls_.begin(), controls_.end(), [&](const Entry& entry) {
        return entry.id == id && freshFrame > entry.since && !elapsed(now, entry.last, heartbeatMs);
    });
}

ProtectionRound::Action ProtectionRound::poll(Login observed, Observation status, bool inputStopped, uint64_t now) {
    if (phase_ == Phase::Idle || phase_ == Phase::Locked || phase_ == Phase::SignedOut) return Action::None;
    expire(now);
    const bool same = observed == login_;
    if (!same || status != Observation::Unlocked) stop();
    if (accepting()) return Action::None;
    if (!stopSent_) {
        stopSent_ = true;
        lockAt_ = now;
        return Action::StopInput;
    }
    if (!inputStopped) {
        // 监护组件必须回收无响应的输入工作进程；确认停用前不把未完成的清理报告成成功。
        if (!drainReported_ && elapsed(now, lockAt_, lockWaitMs)) {
            drainReported_ = true;
            return Action::ReportFailure;
        }
        return Action::None;
    }
    // 仅接受针对原登录实例的明确锁屏或注销证据。查询失败、断开、会话号复用都不是成功。
    if (same && (status == Observation::Locked || status == Observation::SignedOut)) {
        phase_ = status == Observation::Locked ? Phase::Locked : Phase::SignedOut;
        return Action::RemoveCurtains;
    }
    if (phase_ == Phase::LockFailed) return Action::None;
    if (phase_ == Phase::Draining) {
        phase_ = Phase::Locking;
        lockAt_ = now;
    }
    if (attempts_ && !elapsed(now, lockAt_, lockWaitMs)) return Action::None;
    if (attempts_ >= maxRequests || ((!same || status != Observation::Unlocked) && elapsed(now, lockAt_, lockWaitMs))) {
        phase_ = Phase::LockFailed;
        return Action::ReportFailure;
    }
    if (!same || status != Observation::Unlocked) return Action::None;
    ++attempts_;
    lockAt_ = now;
    return Action::RequestLock;
}
}
