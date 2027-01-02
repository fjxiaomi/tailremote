#pragma once
#include <windows.h>

namespace tv {
// 每个本机授权的窗口独立保存。只有在已解锁的 RDP 会话中明确选择后才记录其编号，
// 编号为零表示不允许在 RDP 断开后控制；普通锁屏授权不能自动扩大到断开的会话。
struct WindowAccess {
    bool allowLocked = false;
    DWORD rdpSessionId = 0;
};

// 断开 RDP 和锁屏是两个独立的状态，互相切换时也要释放按键并等待新画面。
enum class WindowSessionMode { Unavailable, Interactive, Locked, RdpDisconnected };

// 仅记录当前采集阶段，不包含窗口句柄、标题、画面或授权信息。
enum class WindowPaintStatus { Off, Waiting, Rejected, Empty, GameEmpty, Busy, Ready };
}
