#include "../apps/guard/GuardPipe.h"
#include <cstdio>
#include <thread>

using namespace tv::apps::guard;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s (win32=%lu)\n", __LINE__, #x, GetLastError()); return 1; } } while(0)

namespace {
// 只提供合成样本。运行测试不调用服务管理器、身份验证、桌面切换或系统锁屏。
Snapshot sample(DWORD session) {
    Snapshot value{version, session, 1};
    record(value, WTS_REMOTE_DISCONNECT, 11);
    record(value, WTS_CONSOLE_CONNECT, 15);
    record(value, WTS_SESSION_UNLOCK, 17);
    record(value, WTS_SESSION_LOCK, 25);
    return value;
}
}

int main() {
    DWORD session{};
    const auto pid = GetCurrentProcessId();
    CHECK(ProcessIdToSessionId(pid, &session) && session);
    auto row = sample(session);
    CHECK(row.valid(session, 26) && !row.valid(session + 1, 26) && !row.valid(session, 22));
    row.boot = 12;
    CHECK(!row.valid(session, 26));
    row.boot = 1;
    CHECK(row.sequence == 4 && row.attached == 15 && row.detached == 11 && row.locked == 25 && row.unlocked == 17);
    record(row, WTS_SESSION_LOGOFF, 31);
    CHECK(row.sequence == 5 && !row.attached && !row.detached && !row.locked && !row.unlocked);
    record(row, WTS_SESSION_UNLOCK, 35);
    record(row, WTS_SESSION_LOGON, 38);
    CHECK(!row.unlocked && row.sequence == 7);
    row.protocol++;
    CHECK(!row.valid(session, 50));

    const std::wstring path = std::wstring(pipeName) + L".test." + std::to_wstring(pid);
    HANDLE pipe = openPublisher(path.c_str());
    CHECK(pipe != INVALID_HANDLE_VALUE && openPublisher(path.c_str()) == INVALID_HANDLE_VALUE);
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(stop);
    DWORD result{};
    std::jthread worker([&] { result = publishUntilStopped(pipe, stop, sample); });
    struct Cancel {
        HANDLE stop;
        ~Cancel() { if (stop) SetEvent(stop); }
    } cancel{stop};
    Snapshot message{};
    auto receive = [&](DWORD expectedPid, DWORD expectedSession) {
        if (!WaitNamedPipeW(path.c_str(), 2000)) return false;
        return readSnapshot(path.c_str(), expectedPid, expectedSession, message);
    };
    CHECK(receive(pid, session));
    CHECK(message.sequence == 4 && message.session == session && message.attached == 15 && message.locked == 25);
    message = {};
    CHECK(!receive(pid + 1, session) && !message.session);
    CHECK(!receive(pid, session + 1) && !message.session);
    CHECK(receive(pid, session));
    CHECK(WaitNamedPipeW(path.c_str(), 2000));
    HANDLE writer = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(writer == INVALID_HANDLE_VALUE);
    SetEvent(stop);
    worker.join();
    CloseHandle(pipe);
    CloseHandle(stop);
    cancel.stop = nullptr;
    CHECK(result == ERROR_SUCCESS);
    return 0;
}
