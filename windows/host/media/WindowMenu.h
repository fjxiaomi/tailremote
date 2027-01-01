#pragma once
#include "WindowTarget.h"

namespace tv {
// 右键菜单是临时顶层窗口，不属于主窗口的子树。保留单独的身份和映射，不放宽主窗口授权。
struct WindowMenu final {
    std::shared_ptr<WindowTarget> popup;
    WindowTarget::MenuRequest request;
    RECT actual{}; // 菜单自身的屏幕像素外框，投递前须再次匹配。
    RECT shown{};  // 合成在主画面内的相对位置，越过边界时向内收起。
    bool native = false;

    static std::vector<HWND> visiblePopups(HWND source);
    static std::shared_ptr<WindowMenu> find(const WindowTarget& target);
    bool valid(const WindowTarget& target) const;
    void hover(const WindowTarget& target, POINT point) const;
    void select(const WindowTarget& target, POINT point) const;
    void dismiss(const WindowTarget& target) const;
private:
    // 原生菜单循环会按本机光标处理鼠标消息，因此仅在能核实高亮项时才确认。
    void selectNative(const WindowTarget& target, POINT screen) const;
};
} // namespace tv
