#include "../host/recovery/ProtectionRound.h"
#include <cstdio>

using namespace tv::recovery;
using Phase = ProtectionRound::Phase;
using Action = ProtectionRound::Action;
using Observation = ProtectionRound::Observation;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 只校验监护决策。所有时间、工作进程和锁屏结果均由夹具提供，不执行系统操作。
int main() {
    constexpr Login owner{7, 8000}, other{8, 8000}, reused{7, 9200};
    constexpr Controller app{1,0,1}, replacement{1,0,2}, extra{1,1,1}, panel{2,0,1};
    constexpr auto open = Observation::Unlocked, locked = Observation::Locked;
    ProtectionRound round;
    CHECK(!round.begin({}, {}, 10) && !round.begin(owner, other, 10) && !round.begin(owner, reused, 10));
    CHECK(!round.connect(owner, app, 20) && round.poll(owner, open, true, 50) == Action::None);
    CHECK(round.begin(owner, owner, 100) && !round.begin(owner, owner, 110));
    CHECK(!round.connect(other, app, 110) && !round.connect(reused, app, 110));
    CHECK(round.connect(owner, app, 120) && !round.allowInput(app, 140, 150));
    CHECK(round.covered(200) && !round.allowInput(app, 195, 205) && round.allowInput(app, 201, 205));
    // 接管必须保持总数不变；新的控制者不能借用旧帧或被旧的退出/超时事件误伤。
    CHECK(round.connect(owner, replacement, 250) && round.count() == 1);
    CHECK(!round.connect(owner, app, 251) && !round.renew(app, 252));
    round.disconnect(app);
    CHECK(!round.allowInput(app, 253, 254) && !round.allowInput(replacement, 239, 254));
    CHECK(round.allowInput(replacement, 253, 254) && round.phase() == Phase::Active);
    CHECK(round.connect(owner, extra, 270) && round.connect(owner, panel, 300) && round.count() == 3);
    round.pause(310);
    CHECK(!round.allowInput(panel, 311, 312) && round.covered(325));
    CHECK(!round.allowInput(panel, 324, 345) && round.allowInput(panel, 340, 345));
    round.disconnect(extra);
    round.workerExited(1);
    CHECK(round.count() == 1 && round.poll(owner, open, false, 405) == Action::None);
    round.disconnect(panel);
    CHECK(round.phase() == Phase::Draining && !round.connect(owner, extra, 420));
    CHECK(round.poll(owner, open, false, 435) == Action::StopInput);
    CHECK(round.poll(owner, open, false, 445) == Action::None);
    CHECK(round.poll(owner, open, true, 460) == Action::RequestLock);
    CHECK(round.poll(owner, open, true, 470) == Action::None && round.phase() == Phase::Locking);
    CHECK(round.poll(reused, locked, true, 480) == Action::None);
    CHECK(round.poll(owner, locked, true, 490) == Action::RemoveCurtains);
    CHECK(round.poll(owner, locked, true, 500) == Action::None && round.phase() == Phase::Locked);
    // 最后一个工作进程无响应，超时后的续期不能撤销锁屏；三次请求都未获确认后保留遮挡。
    ProtectionRound lost;
    CHECK(lost.begin(owner, owner, 10) && lost.covered(20) && lost.connect(owner, app, 30));
    CHECK(lost.connect(owner, panel, 40) && lost.renew(panel, 4030));
    CHECK(lost.poll(owner, open, false, 5300) == Action::None && lost.count() == 1);
    CHECK(!lost.renew(panel, 9030) && lost.count() == 0);
    CHECK(lost.poll(owner, open, false, 9050) == Action::StopInput);
    for (uint64_t now : {9100, 11100, 13100}) {
        CHECK(lost.poll(owner, open, true, now) == Action::RequestLock);
        CHECK(lost.poll(owner, open, true, now+1999) == Action::None);
    }
    CHECK(lost.poll(owner, open, true, 15100) == Action::ReportFailure && lost.phase() == Phase::LockFailed);
    CHECK(lost.poll(owner, open, true, 20100) == Action::None && !lost.connect(owner, panel, 20200));
    CHECK(lost.poll(owner, locked, true, 20300) == Action::RemoveCurtains);
    // 交接期无人、遮挡准备超时以及注销分别收尾，不允许错误会话触发新请求。
    ProtectionRound waiting;
    CHECK(waiting.begin(owner, owner, 10) && waiting.covered(20));
    CHECK(waiting.poll(owner, open, false, 15009) == Action::None);
    CHECK(waiting.poll(owner, open, false, 15010) == Action::StopInput);
    CHECK(waiting.poll(reused, open, true, 15100) == Action::None);
    CHECK(waiting.poll(reused, open, true, 17100) == Action::ReportFailure);
    CHECK(waiting.poll(owner, Observation::SignedOut, true, 17110) == Action::RemoveCurtains);
    CHECK(waiting.phase() == Phase::SignedOut);
    ProtectionRound change;
    CHECK(change.begin(owner, owner, 100));
    change.pause(2900);
    CHECK(!change.covered(3100) && change.poll(owner, open, false, 3200) == Action::StopInput);
    CHECK(change.poll(owner, open, false, 5200) == Action::ReportFailure);
    CHECK(change.poll(owner, open, true, 5300) == Action::RequestLock);
    CHECK(change.poll(owner, locked, true, 5400) == Action::RemoveCurtains);
    return 0;
}
