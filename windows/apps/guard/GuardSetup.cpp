#include "GuardProtocol.h"
#include "ProtectedFs.h"
#include <shlobj.h>

namespace tv::apps::guard {
namespace {
struct ServiceHandle {
    SC_HANDLE value{};
    ~ServiceHandle() { if (value) CloseServiceHandle(value); }
};

// 仅操作本产品的固定路径和服务。既有服务即使同名，只要启动参数、账户或类型不同就拒绝变更。
bool ours(SC_HANDLE svc, const std::wstring& command) {
    DWORD needed{};
    QueryServiceConfigW(svc, nullptr, 0, &needed);
    if (!needed || needed > 8192) return false;
    std::vector<BYTE> buffer(needed);
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    return QueryServiceConfigW(svc, config, needed, &needed) && config->dwServiceType == SERVICE_WIN32_OWN_PROCESS &&
        config->lpBinaryPathName && !_wcsicmp(config->lpBinaryPathName, command.c_str()) &&
        config->lpServiceStartName && !_wcsicmp(config->lpServiceStartName, account);
}

DWORD waitFor(SC_HANDLE svc, DWORD expected) {
    const auto deadline = GetTickCount64() + 8000;
    while (GetTickCount64() < deadline) {
        SERVICE_STATUS state{};
        if (!QueryServiceStatus(svc, &state)) return GetLastError();
        if (state.dwCurrentState == expected) return ERROR_SUCCESS;
        if (state.dwCurrentState == SERVICE_STOPPED)
            return state.dwWin32ExitCode ? state.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
        Sleep(80);
    }
    return ERROR_TIMEOUT;
}

DWORD removeGuard(SC_HANDLE scm, const std::wstring& path, const std::wstring& command) {
    ServiceHandle service{OpenServiceW(scm, name, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_STOP | DELETE)};
    if (!service.value) return GetLastError();
    if (!ours(service.value, command) || !fs::isTrustedServiceExecutable(path)) return ERROR_ACCESS_DENIED;
    SERVICE_STATUS status{};
    if (!ControlService(service.value, SERVICE_CONTROL_STOP, &status) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE)
        return GetLastError();
    if (auto error = waitFor(service.value, SERVICE_STOPPED)) return error;
    if (!DeleteService(service.value)) return GetLastError();
    // SCM 已确认停止，但映像可能仍在释放。只删除已核实的单个文件，不清空目录或要求重启。
    for (int i = 0; i < 20; ++i) {
        if (DeleteFileW(path.c_str())) { RemoveDirectoryW(fs::parentPath(path).c_str()); return ERROR_SUCCESS; }
        const auto error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) return error;
        Sleep(50);
    }
    return ERROR_SHARING_VIOLATION;
}
}

int manage(bool install) {
    if (!fs::isCurrentProcessElevated()) return ERROR_ELEVATION_REQUIRED;
    PWSTR folder{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &folder))) return ERROR_PATH_NOT_FOUND;
    const auto directory = fs::join(folder, L"TailRemote Apps Guard");
    CoTaskMemFree(folder);
    if (!fs::isTrustedServiceParentPath(directory)) return ERROR_ACCESS_DENIED;
    const auto path = fs::join(directory, image);
    const auto command = L"\"" + path + L"\"";
    ServiceHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | (install ? SC_MANAGER_CREATE_SERVICE : 0))};
    if (!scm.value) return GetLastError();
    if (!install) return removeGuard(scm.value, path, command);

    ServiceHandle existing{OpenServiceW(scm.value, name, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_START)};
    if (existing.value) {
        if (!ours(existing.value, command) || !fs::isTrustedServiceExecutable(path)) return ERROR_ACCESS_DENIED;
        if (!StartServiceW(existing.value, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) return GetLastError();
        return waitFor(existing.value, SERVICE_RUNNING);
    }
    if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) return GetLastError();
    // 全新安装不重写未知目录的 ACL，也不替换任何已有文件。服务仅以 LocalService 身份按需运行。
    if (fs::exists(directory)) return ERROR_ALREADY_EXISTS;
    DWORD failure{};
    const auto sddl = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)(A;OICI;0x1200a9;;;LS)";
    if (!fs::ensureProtectedDirectory(directory, sddl, &failure)) return failure ? failure : ERROR_ACCESS_DENIED;
    if (!fs::isTrustedServiceDirectory(directory)) return ERROR_ACCESS_DENIED;
    wchar_t self[32768]{};
    const DWORD size = GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    if (!size || size == ARRAYSIZE(self) || !fs::copyFileNoReparse(self, path)) {
        RemoveDirectoryW(directory.c_str());
        return ERROR_WRITE_FAULT;
    }
    if (!fs::applyProtectedInstallSecurity(path, false, nullptr, true) || !fs::isTrustedServiceExecutable(path)) {
        DeleteFileW(path.c_str());
        RemoveDirectoryW(directory.c_str());
        return ERROR_ACCESS_DENIED;
    }
    ServiceHandle svc{CreateServiceW(scm.value, name, L"TailRemote Apps 会话监护", SERVICE_START | SERVICE_QUERY_STATUS |
        SERVICE_CHANGE_CONFIG | DELETE, SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
        command.c_str(), nullptr, nullptr, nullptr, account, nullptr)};
    failure = svc.value ? ERROR_SUCCESS : GetLastError();
    if (svc.value) {
        wchar_t description[] = L"向本机 TailRemote Apps 提供当前会话的连接和锁屏事件。无网络监听，不记录登录凭据。";
        SERVICE_DESCRIPTIONW desc{description};
        if (!ChangeServiceConfig2W(svc.value, SERVICE_CONFIG_DESCRIPTION, &desc) || !StartServiceW(svc.value, 0, nullptr))
            failure = GetLastError();
        else failure = waitFor(svc.value, SERVICE_RUNNING);
        if (!failure || failure == ERROR_TIMEOUT) return failure;
        if (!DeleteService(svc.value)) return failure;
    }
    DeleteFileW(path.c_str());
    RemoveDirectoryW(directory.c_str());
    return failure;
}
}
