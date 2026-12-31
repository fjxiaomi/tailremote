#pragma once
#include "media/WindowTarget.h"
#include <array>

namespace tv {
// 仅向已授权窗口的消息队列投递事件，不改变系统光标、键盘状态、焦点或输入桌面。
// 由每个会话单独持有；Input 的互斥锁将投递与断线释放串行化。
class WindowInput {
public:
    explicit WindowInput(std::shared_ptr<WindowTarget> target) : target_(std::move(target)) {}
    static void receive(void* context, UINT count, const INPUT* events);
private:
    void keyboard(const KEYBDINPUT& key);
    void mouse(const MOUSEINPUT& event);
    HWND hit(POINT screen) const;
    HWND keyboardTarget() const;
    bool post(HWND dest, UINT message, WPARAM w, LPARAM l) const;
    std::shared_ptr<WindowTarget> target_;
    POINT point_{}; // 以视频外框为基准的无符号 16 位比例坐标，不是系统绝对坐标。
    HWND focused_ = nullptr;
    HWND drag_ = nullptr;
    WORD buttons_ = 0;
    // 按键释放必须送回原始控件，即使按住期间远程用户切换了输入框。
    std::array<HWND, 256> held_{};
};
}
