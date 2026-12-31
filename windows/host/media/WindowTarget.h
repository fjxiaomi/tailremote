#pragma once
#include <windows.h>
#include <memory>
#include <string>

namespace tv {
// 一次本地授权只对应一个顶层窗口实例，窗口销毁后禁止自动跟随同名程序或复用的句柄。
class WindowTarget final {
public:
    // 只有确认目标以管理员权限运行、当前进程未提升且 Windows 拒绝访问时，才提示权限不匹配。
    enum class BindError { None, Unavailable, AccessDenied, NeedsAdministrator, NoFrame };
    static std::shared_ptr<WindowTarget> bind(HWND window, BindError* error = nullptr);
    ~WindowTarget();
    WindowTarget(const WindowTarget&) = delete;
    WindowTarget& operator=(const WindowTarget&) = delete;
    HWND handle() const { return window_; }
    bool valid() const;
    bool contains(HWND child) const;
    // 其他进程提供的禁用绘图表面只作命中判断，永远不是输入投递或单独采集的目标。
    bool embeddedSurface(HWND host, HWND surface) const;
    bool hasEmbeddedSurface() const;
    // 返回与 WGC 对齐的物理像素外框，不能用含透明缩放边缘的普通窗口矩形替代。
    bool frame(RECT& bounds) const;
private:
    WindowTarget(HWND window, DWORD pid, HANDLE process) : window_(window), pid_(pid), process_(process) {}
    HWND window_;
    DWORD pid_;
    HANDLE process_;
    // 窗口属性随 HWND 销毁；进程句柄同时防止 PID 回收造成授权漂移。
    std::wstring marker_;
};
}
