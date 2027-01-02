#include "GuardPipe.h"
#include <sddl.h>

namespace tv::apps::guard {
HANDLE openPublisher(const wchar_t* endpoint) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    // 交互式登录用户仅可读；只允许本机连接且禁止冒用预先占用的管道名。
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;OW)(A;;GR;;;IU)", SDDL_REVISION_1, &sd, nullptr)) return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE pipe = CreateNamedPipeW(endpoint, PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 512, 0, 100, &sa);
    LocalFree(sd);
    return pipe;
}

namespace {
// 发生停止或超时时先取消并收回异步请求，再复用 OVERLAPPED；不能等待不读数据的客户端。
DWORD waitIo(HANDLE pipe, HANDLE stop, OVERLAPPED& io, DWORD timeout) {
    HANDLE waits[]{stop, io.hEvent};
    const DWORD index = WaitForMultipleObjects(2, waits, FALSE, timeout);
    if (index != WAIT_OBJECT_0 + 1) CancelIoEx(pipe, &io);
    DWORD bytes = 0;
    const bool done = GetOverlappedResult(pipe, &io, &bytes, TRUE) != FALSE;
    if (index == WAIT_OBJECT_0) return ERROR_OPERATION_ABORTED;
    return done ? ERROR_SUCCESS : GetLastError();
}
}

DWORD publishUntilStopped(HANDLE pipe, HANDLE stop, Lookup lookup) {
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return GetLastError();
    DWORD error = ERROR_SUCCESS;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        OVERLAPPED io{};
        io.hEvent = ready;
        ResetEvent(ready);
        DWORD result = ConnectNamedPipe(pipe, &io) ? ERROR_SUCCESS : GetLastError();
        if (result == ERROR_IO_PENDING) result = waitIo(pipe, stop, io, INFINITE);
        if (result == ERROR_OPERATION_ABORTED) break;
        if (result == ERROR_NO_DATA || result == ERROR_BROKEN_PIPE) { DisconnectNamedPipe(pipe); continue; }
        if (result != ERROR_SUCCESS && result != ERROR_PIPE_CONNECTED) { error = result; break; }
        DWORD session{};
        if (GetNamedPipeClientSessionId(pipe, &session) && session && session != WTS_CURRENT_SESSION) {
            const auto data = lookup(session);
            OVERLAPPED write{};
            write.hEvent = ready;
            ResetEvent(ready);
            DWORD bytes{};
            if (!WriteFile(pipe, &data, sizeof(data), &bytes, &write) && GetLastError() == ERROR_IO_PENDING)
                waitIo(pipe, stop, write, 100);
            // 出站管道不能无期限 FlushFileBuffers。通过客户端句柄关闭来确认读取完成。
            for (unsigned i = 0; i < 20 && WaitForSingleObject(stop, 5) == WAIT_TIMEOUT; ++i) {
                DWORD clients{};
                if (!GetNamedPipeClientProcessId(pipe, &clients)) break;
            }
        }
        DisconnectNamedPipe(pipe);
    }
    CloseHandle(ready);
    return error;
}
}
