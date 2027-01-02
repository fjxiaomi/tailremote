#include "GuardClient.h"
#include "ProtectedFs.h"
#include "media/DesktopSync.h"
#include <shellapi.h>

namespace tv::apps::guard {
namespace {
// 本机 UI 和提权后的入口均须核实当前是已解锁的普通交互桌面。
bool canManage() {
    const auto desktop = checkThreadInputDesktop();
    return desktop.attachedToInput && !desktop.isSecure &&
           currentProcessSessionState().windowMode({}) == WindowSessionMode::Interactive;
}
}

Availability query(DWORD session, Snapshot& sample) {
    sample = {};
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return Availability::Unknown;
    SC_HANDLE service = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    const auto err = GetLastError();
    CloseServiceHandle(scm);
    if (!service) return err == ERROR_SERVICE_DOES_NOT_EXIST ? Availability::Missing : Availability::Unknown;
    SERVICE_STATUS_PROCESS state{};
    DWORD bytes{};
    const bool ok = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&state), sizeof(state), &bytes);
    CloseServiceHandle(service);
    if (!ok || state.dwServiceType != SERVICE_WIN32_OWN_PROCESS) return Availability::Unknown;
    if (state.dwCurrentState != SERVICE_RUNNING) return Availability::Stopped;
    DWORD serviceSession{};
    if (!ProcessIdToSessionId(state.dwProcessId, &serviceSession) || serviceSession) return Availability::Unknown;
    readSnapshot(pipeName, state.dwProcessId, session, sample);
    return Availability::Running;
}

HANDLE requestChange(HWND owner, bool install) {
    if (!canManage()) return nullptr;
    const auto question = install ?
        L"安装或启动 Apps 自带的会话监护服务？它将以 LocalService 身份按需运行，仅读取 Windows 会话事件。\n\n"
        L"不启动完整版、不开放新网络端口。本版本尚不能远程解锁或自动锁屏。需要管理员确认。" :
        L"停止并卸载 Apps 会话监护服务？这不会关闭应用共享、断开 RDP 或注销 Windows。";
    if (MessageBoxW(owner, question, L"TailRemote Apps · 会话监护", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES)
        return nullptr;
    wchar_t path[32768]{};
    DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length == ARRAYSIZE(path) || !canManage()) return nullptr;
    SHELLEXECUTEINFOW launch{sizeof(launch)};
    launch.hwnd = owner;
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = path;
    launch.lpParameters = install ? L"--install-apps-guard" : L"--remove-apps-guard";
    launch.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&launch) ? launch.hProcess : nullptr;
}

int setupFromResource(bool install) {
    if (!fs::isCurrentProcessElevated() || !canManage()) return ERROR_ACCESS_DENIED;
    // 只释放此进程内置的固定组件；不接受命令行指定安装源、程序、目录或服务名。
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(303), RT_RCDATA);
    HGLOBAL payload = resource ? LoadResource(nullptr, resource) : nullptr;
    const auto* bytes = payload ? LockResource(payload) : nullptr;
    const DWORD size = resource ? SizeofResource(nullptr, resource) : 0;
    if (!bytes || !size) return ERROR_RESOURCE_DATA_NOT_FOUND;
    const auto staging = fs::createProtectedStagingDir(L"TailRemoteAppsGuard", true);
    if (staging.empty()) return ERROR_ACCESS_DENIED;
    const auto exe = fs::join(staging, image);
    DWORD result = ERROR_WRITE_FAULT;
    if (fs::writeFileAtomicExclusive(exe, L"guard", bytes, size)) {
        std::wstring cmd = L"\"" + exe + (install ? L"\" --install" : L"\" --remove");
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, staging.c_str(), &startup, &process)) {
            CloseHandle(process.hThread);
            // 仅等待一次性安装进程，不阻塞普通面板的消息或采集线程。
            if (WaitForSingleObject(process.hProcess, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(process.hProcess, &result))
                result = ERROR_GEN_FAILURE;
            CloseHandle(process.hProcess);
        } else result = GetLastError();
        DeleteFileW(exe.c_str());
    }
    RemoveDirectoryW(staging.c_str());
    return static_cast<int>(result);
}
}
