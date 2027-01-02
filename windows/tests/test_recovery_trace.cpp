#include "../apps/recovery/RecoveryTrace.h"
#include <cstdio>

using Trace = tv::apps::RecoveryTrace;
using Step = Trace::Step;
using Protocol = Trace::Protocol;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 以确定性的事件序列测试，既不访问登录接口也不改变真实 RDP 和控制台状态。
int main() {
    Trace history;
    Trace::Sample baseline{50000, 7, 1, 9400, Protocol::Rdp, false, true, false, true, true, 49999, 49993};
    for (int i = 0; i < 8; ++i) {
        auto invalid = baseline;
        switch (i) {
        case 0: invalid.session = 0; break;
        case 1: invalid.protocol = Protocol::Unknown; break;
        case 2: invalid.linked = false; break;
        case 3: invalid.frameAt = 0; break;
        case 4: invalid.original = false; break;
        case 5: invalid.frameAt = 39999; break;
        case 6: invalid.logonTime = 0; break;
        case 7: invalid.session = UINT32_MAX; break;
        }
        CHECK(!history.start(invalid));
    }
    CHECK(history.start(baseline) && !history.start(baseline));
    const Trace::Sample console{64000, 7, 7, 9400, Protocol::Console, false, true, false, true, true, 63996, 63995};
    // 必须看到断开再恢复；RDP 重连、新用户控制台、旧视频重发都不能算原桌面恢复。
    CHECK(history.observe(console) == Step::Rdp);
    // 面板未采到瞬时断开时，只接受本轮且严格有序的监护事件，并重新核实控制台登录实例。
    auto missed = history;
    auto events = console;
    events.remoteDisconnect = 49000;
    events.consoleConnect = 60000;
    CHECK(missed.observe(events) == Step::Rdp);
    events.remoteDisconnect = 61000;
    CHECK(missed.observe(events) == Step::Rdp);
    events.consoleConnect = 69000;
    CHECK(missed.observe(events) == Step::Rdp);
    events.consoleConnect = 62000;
    events.protocol = Protocol::Rdp;
    CHECK(missed.observe(events) == Step::Rdp);
    events.protocol = Protocol::Console;
    CHECK(missed.observe(events) == Step::Console);
    auto disconnected = Trace::Sample{65000, 7, UINT32_MAX, 9400, Protocol::Unknown, true, false, true, true};
    CHECK(history.observe(disconnected) == Step::Rdp);
    disconnected.console = 1;
    CHECK(history.observe(disconnected) == Step::Disconnected);
    auto other = console;
    other.now = 66000;
    other.console = 9;
    CHECK(history.observe(other) == Step::Disconnected);
    other.console = 7;
    other.protocol = Protocol::Rdp;
    CHECK(history.observe(other) == Step::Disconnected);
    other.protocol = Protocol::Unknown;
    CHECK(history.observe(other) == Step::Disconnected);
    auto sample = console;
    sample.now = 67000;
    CHECK(history.observe(sample) == Step::Console);
    sample.now = 70000;
    CHECK(history.observe(sample) == Step::Console);
    sample.inputAt = 68000;
    CHECK(history.observe(sample) == Step::Console);
    sample.frameAt = 69000;
    sample.linked = false;
    CHECK(history.observe(sample) == Step::Console);
    sample.linked = true;
    CHECK(history.observe(sample) == Step::Streaming);
    sample.unlocked = false;
    sample.locked = true;
    CHECK(history.observe(sample) == Step::Relocked && !history.active());
    // 窗口销毁、会话更换和超时必须终止，不能让新进程继承本轮记录。
    CHECK(history.start(baseline));
    disconnected.logonTime++;
    CHECK(history.observe(disconnected) == Step::Invalid);
    disconnected.logonTime--;
    CHECK(history.start(baseline));
    CHECK(history.observe(disconnected) == Step::Disconnected);
    CHECK(history.observe(sample) == Step::Disconnected);
    sample.unlocked = true;
    sample.locked = false;
    CHECK(history.observe(sample) == Step::Console);
    sample.now += 500;
    sample.inputAt = sample.now-30;
    sample.frameAt = sample.now-1;
    CHECK(history.observe(sample) == Step::Streaming);
    sample.protocol = Protocol::Unknown;
    sample.unlocked = false;
    sample.locked = true;
    CHECK(history.observe(sample) == Step::Disconnected);
    disconnected.original = false;
    CHECK(history.observe(disconnected) == Step::Invalid);
    CHECK(history.start(baseline));
    disconnected.original = true;
    disconnected.session = 8;
    CHECK(history.observe(disconnected) == Step::Invalid);
    CHECK(history.start(baseline));
    disconnected.session = 7;
    disconnected.now = baseline.now + 900000;
    CHECK(history.observe(disconnected) == Step::Timeout);
    return 0;
}
