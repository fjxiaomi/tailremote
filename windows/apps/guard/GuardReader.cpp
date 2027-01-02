#include "GuardProtocol.h"

namespace tv::apps::guard {
bool readSnapshot(const wchar_t* endpoint, DWORD expectedPid, DWORD session, Snapshot& result) {
    if (!expectedPid || !session || session == WTS_CURRENT_SESSION) return false;
    HANDLE pipe = CreateFileW(endpoint, GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    DWORD pid{};
    OVERLAPPED io{};
    Snapshot received{};
    DWORD bytes = 0;
    bool ok = false;
    if (GetNamedPipeServerProcessId(pipe, &pid) && pid == expectedPid && (io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr))) {
        ok = ReadFile(pipe, &received, sizeof(received), &bytes, &io) != FALSE;
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            const bool signaled = WaitForSingleObject(io.hEvent, 80) == WAIT_OBJECT_0;
            if (!signaled) CancelIoEx(pipe, &io);
            ok = GetOverlappedResult(pipe, &io, &bytes, TRUE) && signaled;
        }
        CloseHandle(io.hEvent);
    }
    CloseHandle(pipe);
    if (!ok || bytes != sizeof(received) || !received.valid(session, GetTickCount64())) return false;
    result = received;
    return true;
}
}
