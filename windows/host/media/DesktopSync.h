#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include "WindowAccess.h"
#include <string>
#include <optional>

namespace tv {

struct DesktopSyncState {
    bool changed = false;
    bool attachedToInput = false;
    bool isSecure = false;
    bool mismatch = false;
    DWORD lastError = ERROR_SUCCESS;
};

inline std::wstring desktopObjectName(HDESK desk, DWORD* errOut = nullptr) {
    if (errOut) *errOut = ERROR_SUCCESS;
    if (!desk) {
        if (errOut) *errOut = ERROR_INVALID_HANDLE;
        return {};
    }
    DWORD needed = 0;
    if (!GetUserObjectInformationW(desk, UOI_NAME, nullptr, 0, &needed)) {
        const DWORD err = GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
            if (errOut) *errOut = err != ERROR_SUCCESS ? err : ERROR_GEN_FAILURE;
            return {};
        }
    }
    if (!needed) {
        if (errOut) *errOut = ERROR_GEN_FAILURE;
        return {};
    }
    std::wstring name(needed / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desk, UOI_NAME, name.data(), needed, &needed)) {
        if (errOut) *errOut = GetLastError();
        return {};
    }
    if (!name.empty() && name.back() == L'\0') name.pop_back();
    if (name.empty() && errOut) *errOut = ERROR_INVALID_DATA;
    return name;
}

// Inspects whether the calling thread is attached to the active input desktop without switching it.
inline DesktopSyncState checkThreadInputDesktop() {
    DesktopSyncState state{};
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) {
        state.lastError = GetLastError();
        return state;
    }

    DWORD inputNameErr = ERROR_SUCCESS;
    const std::wstring inputName = desktopObjectName(input, &inputNameErr);
    CloseDesktop(input);

    HDESK current = GetThreadDesktop(GetCurrentThreadId());
    DWORD currentNameErr = ERROR_SUCCESS;
    const std::wstring currentName = desktopObjectName(current, &currentNameErr);
    if (inputName.empty() || currentName.empty()) {
        state.lastError = inputNameErr != ERROR_SUCCESS ? inputNameErr : currentNameErr;
        return state;
    }

    state.isSecure = (_wcsicmp(inputName.c_str(), L"Default") != 0);
    if (_wcsicmp(inputName.c_str(), currentName.c_str()) == 0) {
        state.attachedToInput = true;
    } else {
        state.mismatch = true;
    }
    return state;
}

// Switches the current thread to the active input desktop and retains the assigned HDESK.
// When ownedOut is provided, transfers handle ownership to the caller (to close after thread exit).
inline DesktopSyncState syncThreadInputDesktopDetailed(HDESK* ownedOut = nullptr) {
    struct Holder {
        HDESK owned = nullptr;
        ~Holder() {
            if (owned) CloseDesktop(owned);
        }
    };

    DesktopSyncState state{};
    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) {
        input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP);
    }
    if (!input) {
        state.lastError = GetLastError();
        return state;
    }

    DWORD inputNameErr = ERROR_SUCCESS;
    const std::wstring inputName = desktopObjectName(input, &inputNameErr);
    HDESK current = GetThreadDesktop(GetCurrentThreadId());
    const std::wstring currentName = desktopObjectName(current);

    if (!inputName.empty() && !currentName.empty() &&
        _wcsicmp(inputName.c_str(), currentName.c_str()) == 0) {
        CloseDesktop(input);
        state.attachedToInput = true;
        state.isSecure = (_wcsicmp(inputName.c_str(), L"Default") != 0);
        return state;
    }

    if (!SetThreadDesktop(input)) {
        state.lastError = GetLastError();
        state.mismatch = !inputName.empty() && !currentName.empty();
        state.isSecure = !inputName.empty() && (_wcsicmp(inputName.c_str(), L"Default") != 0);
        CloseDesktop(input);
        return state;
    }

    if (ownedOut) {
        if (*ownedOut && *ownedOut != input) {
            CloseDesktop(*ownedOut);
        }
        *ownedOut = input;
    } else {
        thread_local Holder holder;
        if (holder.owned && holder.owned != input) {
            CloseDesktop(holder.owned);
        }
        holder.owned = input;
    }
    state.changed = true;
    state.attachedToInput = true;
    state.isSecure = !inputName.empty() && (_wcsicmp(inputName.c_str(), L"Default") != 0);
    if (inputName.empty() && inputNameErr != ERROR_SUCCESS) {
        state.lastError = inputNameErr;
    }
    return state;
}

inline bool syncThreadInputDesktop() {
    return syncThreadInputDesktopDetailed().changed;
}

// 只查询当前进程所在的登录会话，不枚举其他用户，也不把断开连接当成解锁。
struct ProcessSessionState {
    LONG flags = -1;
    WTS_CONNECTSTATE_CLASS connection = WTSDown;
    DWORD id = 0;
    bool console = false;
    // 同一个会话号在注销后可以复用；恢复检查还必须匹配本次 Windows 登录时间。
    LONGLONG logonTime = 0;

    bool locked() const { return flags == WTS_SESSIONSTATE_LOCK; }

    WindowSessionMode windowMode(WindowAccess access) const {
        using Mode = WindowSessionMode;
        if (!id || id == WTS_CURRENT_SESSION || (access.rdpSessionId && access.rdpSessionId != id) ||
            (!locked() && flags != WTS_SESSIONSTATE_UNLOCK)) return Mode::Unavailable;
        if (connection == WTSActive && !locked()) return Mode::Interactive;
        if (!access.allowLocked) return Mode::Unavailable;
        if (connection == WTSActive || (connection == WTSDisconnected && console && locked()))
            return Mode::Locked;
        // RDP 断开时 SessionFlags 可能仍为 UNLOCK。仅放行已在该 RDP 会话内授权的窗口。
        if (connection == WTSDisconnected && !console && access.rdpSessionId == id)
            return Mode::RdpDisconnected;
        return Mode::Unavailable;
    }
};

inline ProcessSessionState currentProcessSessionState() {
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx,
                                     reinterpret_cast<LPWSTR*>(&info), &bytes) || !info) return {};
    ProcessSessionState state;
    if (bytes >= sizeof(WTSINFOEXW) && info->Level == 1) {
        const auto& session = info->Data.WTSInfoExLevel1;
        state = {session.SessionFlags, session.SessionState, session.SessionId,
                 session.SessionState == WTSDisconnected && session.SessionId == WTSGetActiveConsoleSessionId(),
                 session.LogonTime.QuadPart};
    }
    WTSFreeMemory(info);
    return state;
}

// 无法读取客户端协议与明确报告物理控制台是两种状态，不能把查询失败解释为协议 0。
inline std::optional<USHORT> currentClientProtocol() {
    USHORT* protocol = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSClientProtocolType,
                                     reinterpret_cast<LPWSTR*>(&protocol), &bytes) || !protocol) return {};
    std::optional<USHORT> result;
    if (bytes >= sizeof(USHORT)) result = *protocol;
    WTSFreeMemory(protocol);
    return result;
}

// 仅在本机配置共享时确认协议，断开后不再依赖可能已消失的客户端信息。
inline DWORD activeRdpSessionId() {
    const auto state = currentProcessSessionState();
    return state.windowMode({}) == WindowSessionMode::Interactive && currentClientProtocol() == WTS_PROTOCOL_TYPE_RDP
           ? state.id : 0;
}

// 完整桌面版仍只在 Windows 明确报告锁屏时返回真，不沿用应用共享的授权规则。
inline bool isCurrentProcessSessionLocked() {
    return currentProcessSessionState().locked();
}

} // namespace tv
