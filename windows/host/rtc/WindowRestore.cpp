#include "WindowRestore.h"
#include "media/DesktopSync.h"

namespace tv {
void WindowRestore::reset() {
    if (turn_) CloseHandle(turn_);
    turn_ = nullptr;
    since_ = requested_ = visible_ = 0;
    maximized_ = activated_ = false;
    // 不清除短期频率限制，避免应用还原后立即最小化形成循环。
}

WindowRestore::Result WindowRestore::advance(const WindowTarget& target, ULONGLONG now, bool fresh) {
    const HWND hwnd = target.handle();
    // 巡检状态与实际执行存在时间差。真正提交还原前再次核对 WTS，不能沿用锁屏前的授权快照。
    if (!target.valid() || !IsWindowVisible(hwnd) ||
        currentProcessSessionState().windowMode({}) != WindowSessionMode::Interactive) return Result::Failed;
    if (!since_) {
        if (!interval_ || now-interval_ >= 15000) { interval_ = now; attempts_ = 0; }
        if (++attempts_ > 3) return Result::Failed;
        since_ = now;
    }
    if (now-since_ >= 12000 || (requested_ && now-requested_ >= 5000)) return Result::Failed;
    if (!turn_) {
        HANDLE ticket = CreateEventW(nullptr, TRUE, FALSE, L"Local\\TailRemote.Apps.RestoreWindow");
        if (!ticket) return Result::Failed;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(ticket);
            return Result::Waiting;
        }
        turn_ = ticket;
    }
    const bool minimized = IsIconic(hwnd) != FALSE;
    if (visible_ && minimized) return Result::Failed;
    if (!requested_) {
        requested_ = now;
        if (minimized) {
            WINDOWPLACEMENT placement{sizeof(placement)};
            if (!GetWindowPlacement(hwnd, &placement)) return Result::Failed;
            maximized_ = (placement.flags & WPF_RESTORETOMAXIMIZED) != 0;
            // 只向原 HWND 异步提交一次还原，不改变置顶属性、位置、显示器或系统指针。
            const auto input = checkThreadInputDesktop();
            if (!input.attachedToInput || input.isSecure || !target.valid() ||
                !ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE)) return Result::Failed;
            return Result::Waiting;
        }
    }
    RECT bounds{};
    if (!minimized && target.frame(bounds) && (!maximized_ || IsZoomed(hwnd))) {
        if (!visible_) {
            visible_ = now;
            return Result::Capture;
        }
        if (fresh) return Result::Ready;
    }
    // 个别程序只有在收到还原/激活消息后才绘制。不附加输入线程，也不反复抢占前台。
    if (!activated_ && now-(visible_ ? visible_ : requested_) >= (visible_ ? 1800u : 600u)) {
        const auto input = checkThreadInputDesktop();
        if (!input.attachedToInput || input.isSecure || !target.valid()) return Result::Failed;
        activated_ = true;
        if (!ShowWindowAsync(hwnd, maximized_ ? SW_SHOWMAXIMIZED : minimized ? SW_RESTORE : SW_SHOW))
            return Result::Failed;
    }
    return Result::Waiting;
}
}
