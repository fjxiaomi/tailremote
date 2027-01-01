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
    // 普通点选支持定时转长按；列表以松手确认、禁止定时按下；直控立即投递。
    enum class GameMode { Tap, List, Direct };
    // 调用方先释放上一模式的按键。仅影响已获授权的游戏窗口，不切换目标。
    void setGameMode(GameMode mode);
    static void receive(void* context, UINT count, const INPUT* events);
    // 仅读取已投递到游戏窗口的落点，使用视频内比例坐标，不包含桌面位置或本机鼠标信息。
    std::optional<POINT> takeGamePoint();
private:
    // 游戏窗口的左右键都需区分点选和拖动。尚未确认的按下不计入 buttons_，取消时不能补发点击。
    struct GamePress {
        POINT client;
        RECT area;
        WORD button; // MK_LBUTTON 或 MK_RBUTTON，按下和释放必须成对投递。
        WORD modifiers;
        std::chrono::steady_clock::time_point deadline;
    };
    void waitForHold(std::stop_token stop);
    // 独立游戏仍按普通窗口逐层命中；只有命中根客户区才使用游戏手势。
    HWND gestureWindow() const;
    bool gestureArea(RECT& screen) const;
    void rememberGamePoint(POINT client);
    void syncClient();
    void cancelGamePress();
    bool commitGamePress(bool tap);
    bool handlePendingGamePress(DWORD flags, POINT screen);
    void keyboard(const KEYBDINPUT& key);
    void mouse(const MOUSEINPUT& event);
    bool menuInput(DWORD flags, POINT relative);
    // 菜单松手只作用于同一次展示，清理按键、失焦和重新打开时不得误触。
    std::shared_ptr<const WindowMenu> pressedMenu_;
    DWORD menuRelease_ = 0;
    std::vector<HWND> beforeRight_; // 在按下前记录，成功抬起后才允许采集新菜单。
    HWND hit(POINT screen) const;
    HWND keyboardTarget() const;
    bool interactive(HWND dest) const;
    bool post(HWND dest, UINT message, WPARAM w, LPARAM l) const;
    UINT clickMessage(HWND dest, UINT down, WORD mask, POINT point);
    // 根授权永不换窗。工作台模式下，target_ 是当前一代的输入快照或空工作台本身。
    const std::shared_ptr<WindowTarget> owner_;
    std::shared_ptr<WindowTarget> target_;
    bool needClick_ = false; // 游戏切换后须重新点击，不能将上一客户端的键盘焦点带过去。
    bool stoneAge_; // 只缓存本代窗口的输入策略，切换工作台客户端时重新识别。
    ULONGLONG nextGameHover_ = 0; // 仅限制九州的空闲移动，换客户端后第一条移动立即生效。
    const bool winit_; // 仅对工作台主客户区补送指针位置，不改变游戏层和标准控件的消息序列。
    // 记录上次工作台按下的投递时间，仅用于同一网络批次中连续到达的极短点击。
    std::chrono::steady_clock::time_point lastWorkbenchPress_{};
    POINT point_{}; // 以视频外框为基准的无符号 16 位比例坐标，不是系统绝对坐标。
    HWND focused_ = nullptr;
    HWND drag_ = nullptr;
    std::optional<POINT> gamePoint_; // 只保留本次松手的回执，由数据通道线程取走后清空。
    LPARAM lastGamePoint_ = 0; // 原游戏内最后一次有效的客户区坐标，仅供切换时释放。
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
    std::array<bool, 512> ignoreRepeat_{}; // 换窗时主动释放的按键，在浏览器真实松手前不接受重复包。
    // 输入回调与长按计时器只在此会话内部串行。等待线程最后创建、最先停止并回收。
    GameMode gameMode_ = GameMode::Tap;
    std::optional<GamePress> gamePress_;
    std::mutex gestureMutex_;
    std::condition_variable_any gestureChanged_;
    std::jthread holdWorker_;
};
}
