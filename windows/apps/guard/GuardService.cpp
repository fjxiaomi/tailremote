#include "GuardPipe.h"
#include <array>
#include <cwchar>

namespace tv::apps::guard {
int manage(bool install);
namespace {
// 仅接受 SCM 会话通知。固定容量且只存数字，不枚举用户、不记录桌面内容，不开放网络监听。
SERVICE_STATUS_HANDLE registration{};
HANDLE stopEvent{};
SRWLOCK lock = SRWLOCK_INIT;
std::array<Snapshot, 64> events{};
uint64_t started{};

void report(DWORD state, DWORD error = NO_ERROR) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwWin32ExitCode = error;
    if (state == SERVICE_RUNNING)
        status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) {
        status.dwWaitHint = 3000;
        status.dwCheckPoint = 1;
    }
    SetServiceStatus(registration, &status);
}

Snapshot snapshot(DWORD session) {
    AcquireSRWLockShared(&lock);
    Snapshot data = events[session % events.size()];
    ReleaseSRWLockShared(&lock);
    if (data.session != session) data = {version, session, started};
    return data;
}

DWORD WINAPI handler(DWORD control, DWORD kind, void* payload, void*) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        report(SERVICE_STOP_PENDING);
        SetEvent(stopEvent);
    } else if (control == SERVICE_CONTROL_SESSIONCHANGE && payload) {
        const auto& note = *static_cast<const WTSSESSION_NOTIFICATION*>(payload);
        if (note.cbSize < sizeof(note) || !note.dwSessionId || note.dwSessionId == WTS_CURRENT_SESSION) return NO_ERROR;
        AcquireSRWLockExclusive(&lock);
        auto& data = events[note.dwSessionId % events.size()];
        if (data.session != note.dwSessionId) data = {version, note.dwSessionId, started};
        record(data, kind, GetTickCount64());
        ReleaseSRWLockExclusive(&lock);
    } else if (control != SERVICE_CONTROL_INTERROGATE) return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}

void WINAPI run(DWORD, wchar_t**) {
    registration = RegisterServiceCtrlHandlerExW(name, handler, nullptr);
    if (!registration) return;
    report(SERVICE_START_PENDING);
    started = GetTickCount64();
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent) { report(SERVICE_STOPPED, GetLastError()); return; }
    HANDLE pipe = openPublisher(pipeName);
    DWORD error = GetLastError();
    if (pipe != INVALID_HANDLE_VALUE) {
        report(SERVICE_RUNNING);
        error = publishUntilStopped(pipe, stopEvent, snapshot);
        CloseHandle(pipe);
    }
    report(SERVICE_STOPPED, error);
    CloseHandle(stopEvent);
}
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    using namespace tv::apps::guard;
    // 只有本地、已提升的安装器可以注册或卸载此组件。其他启动方式只接受 SCM 调度。
    if (wcscmp(args, L"--install") == 0) return manage(true);
    if (wcscmp(args, L"--remove") == 0) return manage(false);
    if (*args) return ERROR_INVALID_PARAMETER;
    SERVICE_TABLE_ENTRYW table[]{{const_cast<wchar_t*>(name), run}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : static_cast<int>(GetLastError());
}
