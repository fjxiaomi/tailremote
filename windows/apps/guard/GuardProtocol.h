#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include <cstdint>
#include <string>

namespace tv::apps::guard {
inline constexpr wchar_t name[] = L"TailRemoteAppsGuard";
inline constexpr wchar_t image[] = L"TailRemote.Apps.Guard.exe";
inline constexpr wchar_t account[] = L"NT AUTHORITY\\LocalService";
inline constexpr wchar_t pipeName[] = LR"(\\.\pipe\TailRemote.Apps.Guard.v1)";
inline constexpr DWORD version = 1;

// 监护服务只输出调用方自己会话的系统事件，不接收窗口句柄、输入指令或登录凭据。
// 时间戳只用于判断该事件是否在本轮检查开始后发生，不能直接推断已解锁或已重新锁屏。
struct Snapshot {
    DWORD protocol{version}, session{};
    uint64_t boot{}, sequence{}, detached{}, attached{}, unlocked{}, locked{};
    bool valid(DWORD expected, uint64_t now) const {
        const auto validTime = [&](uint64_t stamp) { return !stamp || (stamp >= boot && stamp <= now); };
        return protocol == version && expected && expected != WTS_CURRENT_SESSION && session == expected &&
               boot && boot <= now && validTime(detached) && validTime(attached) && validTime(unlocked) && validTime(locked);
    }
};
static_assert(sizeof(Snapshot) == 56);

// 每次登录及注销都清除上一次记录，事件序号用于区分同一计时周期内的多次变化。
inline void record(Snapshot& row, DWORD event, uint64_t at) {
    switch (event) {
    case WTS_SESSION_LOGON: case WTS_SESSION_LOGOFF:
        row.detached = row.attached = row.unlocked = row.locked = 0;
        break;
    case WTS_REMOTE_DISCONNECT: row.detached = at; break;
    case WTS_CONSOLE_CONNECT: row.attached = at; break;
    case WTS_SESSION_UNLOCK: row.unlocked = at; break;
    case WTS_SESSION_LOCK: row.locked = at; break;
    default: return;
    }
    ++row.sequence;
}

// 本地端点必须由 SCM 当前报告的进程持有；调用者只获取只读句柄，不允许管道服务模拟面板身份。
bool readSnapshot(const wchar_t* endpoint, DWORD expectedPid, DWORD session, Snapshot& result);
}
