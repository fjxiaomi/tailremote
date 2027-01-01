#pragma once
#include "media/WindowTarget.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace tv {
// 仅向已授权窗口的消息队列投递事件，不改变系统光标、键盘状态、焦点或输入桌面。
// 由每个会话单独持有；Input 的互斥锁将投递与断线释放串行化。
class WindowInput {
public:
    explicit WindowInput(std::shared_ptr<WindowTarget> target);
    // 点选合并按下和抬起；列表模式将两者错开供逐帧读取；直控保留原始时序。
    enum class GameMode { Tap, List, Direct };
    // 调用方先释放上一模式的按键。仅影响已获授权的托管游戏，不切换目标。
    void setGameMode(GameMode mode);
    static void receive(void* context, UINT count, const INPUT* events);
private:
    // 仅托管 SDL 左键需要区分点选和拖动。尚未确认的按下不计入 buttons_，取消时不能补发点击。
    struct GamePress {
        POINT client;
        RECT area;
        WORD modifiers;
        std::chrono::steady_clock::time_point deadline;
    };
    void waitForGesture(std::stop_token stop);
    void cancelGamePress();
    void finishListTap();
    bool commitGamePress(bool tap);
    bool handlePendingGamePress(DWORD flags, POINT screen);
    void keyboard(const KEYBDINPUT& key);
    void mouse(const MOUSEINPUT& event);
    HWND hit(POINT screen) const;
    HWND keyboardTarget() const;
    bool interactive(HWND dest) const;
    bool post(HWND dest, UINT message, WPARAM w, LPARAM l) const;
    UINT clickMessage(HWND dest, UINT down, WORD mask, POINT point);
    std::shared_ptr<WindowTarget> target_;
    const bool winit_; // 仅对工作台主客户区补送指针位置，不改变游戏层和标准控件的消息序列。
    // 记录上次工作台按下的投递时间，仅用于同一网络批次中连续到达的极短点击。
    std::chrono::steady_clock::time_point lastWorkbenchPress_{};
    POINT point_{}; // 以视频外框为基准的无符号 16 位比例坐标，不是系统绝对坐标。
    HWND focused_ = nullptr;
    HWND drag_ = nullptr;
    WORD buttons_ = 0;
    // 系统不会把投递的按下消息自动合成为双击，只能在当前会话及同一控件内配对。
    struct Click {
        HWND window = nullptr;
        WORD button = 0;
        POINT position{};
        ULONGLONG time = 0;
    } lastClick_;
    // 前 256 个位置按物理扫描码（含 E0）隔离；后 256 个位置保留给没有扫描码的虚拟键。
    // 左右修饰键与两个回车键分别释放，避免另一个按键仍被按住时误清状态。
    std::array<HWND, 512> held_{};
    // 所有状态由本会话的互斥锁串行保护。两种等待互斥，线程最后创建、最先停止并回收。
    GameMode gameMode_ = GameMode::Tap;
    std::optional<GamePress> gamePress_;   // 尚未给游戏发按下，超时转长按，取消时丢弃。
    std::optional<GamePress> listRelease_; // 浏览器已松手、游戏已收到按下，超时或退出时须补抬起。
    std::mutex gestureMutex_;
    std::condition_variable_any gestureChanged_;
    std::jthread gestureWorker_;
};
}
