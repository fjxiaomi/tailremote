#pragma once
#include <windows.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace tv {
// 一次本地授权只对应已确认的窗口实例，窗口销毁后禁止自动跟随同名程序或复用的句柄。
class WindowTarget final {
public:
    // 只有确认目标以管理员权限运行、当前进程未提升且 Windows 拒绝访问时，才提示权限不匹配。
    enum class BindError { None, Unavailable, AccessDenied, NeedsAdministrator, NoFrame };
    static std::shared_ptr<WindowTarget> bind(HWND window, BindError* error = nullptr);
    // 面板持有窗口标记的所有权。每轮共享只能借用已确认的实例，不重新选择同名窗口或游戏。
    struct Identity { HWND window{}; DWORD pid{}; wchar_t marker[64]{}; };
    struct Binding { Identity main, layer, game; };
    Binding binding() const;
    static std::shared_ptr<WindowTarget> borrow(const Binding& binding);
    // 生成单独的候选授权，原窗口授权不因此扩大。仅由本机确认后交给共享服务。
    std::shared_ptr<WindowTarget> withHostedGame() const;
    HWND gameLayer() const { return layer_ ? layer_->handle() : nullptr; }
    HWND gameInput() const { return game_ ? game_->handle() : nullptr; }
    DWORD gamePid() const { return game_ ? game_->pid_ : 0; }
    bool gameFrame(RECT& workbench, RECT& layer) const;
    // 采集线程发布工作台内的相对坐标；输入线程仅在实时布局一致时取回屏幕坐标。
    void publishGameArea(std::optional<RECT> relative);
    bool inputGameArea(RECT& screen) const;
    ~WindowTarget();
    WindowTarget(const WindowTarget&) = delete;
    WindowTarget& operator=(const WindowTarget&) = delete;
    HWND handle() const { return window_; }
    bool valid() const;
    bool contains(HWND child) const;
    // 其他进程提供的禁用绘图表面只作命中判断，永远不是输入投递或单独采集的目标。
    bool embeddedSurface(HWND host, HWND surface) const;
    bool hasEmbeddedSurface() const;
    // 仅识别主窗口所属线程的事件框架，不赋予辅助窗口任何输入或画面权限。
    bool usesWinit() const;
    // 返回与 WGC 对齐的物理像素外框，不能用含透明缩放边缘的普通窗口矩形替代。
    bool frame(RECT& bounds) const;
private:
    WindowTarget(HWND window, DWORD pid, HANDLE process) : window_(window), pid_(pid), process_(process) {}
    // 只有显式组合授权才能绑定一个直接子窗口，不能从浏览器传入任意子窗口句柄。
    static std::shared_ptr<WindowTarget> pin(HWND window, HWND parent, BindError* error,
                                             const Identity* existing = nullptr);
    std::shared_ptr<WindowTarget> layer_, game_;
    mutable std::mutex layoutMutex_;
    // 无值表示尚无可用帧，空矩形表示当前画面只含工作台，非空矩形表示已合成的游戏区域。
    std::optional<RECT> paintedArea_;
    HWND parent_{};
    HWND window_;
    DWORD pid_;
    HANDLE process_;
    // 窗口属性随 HWND 销毁；进程句柄同时防止 PID 回收造成授权漂移。
    std::wstring marker_;
    bool ownsMarker_ = false;
};
}
