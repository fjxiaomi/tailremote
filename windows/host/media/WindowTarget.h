#pragma once
#include <windows.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tv {
struct WindowMenu;
// 一次本地授权只对应已确认的窗口实例，窗口销毁后禁止自动跟随同名程序或复用的句柄。
class WindowTarget final {
public:
    // 机主确认窗口及其所有附属对话框是本机授权边界，不得在另一个共享面板中作为应用添加。
    static constexpr wchar_t localOnly[] = L"TailRemote.Apps.LocalApproval";
    static bool localApproval(HWND window) {
        return window && (GetPropW(window, localOnly) || GetPropW(GetAncestor(window, GA_ROOTOWNER), localOnly));
    }
    // 只有确认目标以管理员权限运行、当前进程未提升且 Windows 拒绝访问时，才提示权限不匹配。
    enum class BindError { None, Unavailable, AccessDenied, NeedsAdministrator, NoFrame };
    static std::shared_ptr<WindowTarget> bind(HWND window, BindError* error = nullptr);
    // 仅供本机选择共享主窗口，不允许把隐藏窗口、菜单或最小化的游戏子层当作候选。
    static std::shared_ptr<WindowTarget> bindForShare(HWND window, BindError* error = nullptr);
    // 协商期间只读原始尺寸，不激活窗口。最小化时的估计值绝不能用作实际点击坐标。
    bool negotiationBounds(RECT& bounds) const;
    // 面板持有窗口标记的所有权。工作进程借用原实例，不能按标题重选；跟随权限仅由本机授予。
    struct Identity { HWND window{}; DWORD pid{}; wchar_t marker[64]{}; };
    struct Binding { Identity main, layer, game; bool follow = false; };
    Binding binding() const;
    static std::shared_ptr<WindowTarget> borrow(const Binding& binding);
    // 生成单独的候选授权，原窗口授权不因此扩大。仅由本机确认后交给共享服务。
    std::shared_ptr<WindowTarget> withHostedGame() const;
    // 固定共享锁定单个游戏。跟随共享只锁定工作台，每一代客户端单独验证并持有独立标记。
    std::shared_ptr<WindowTarget> withClientFollowing() const;
    bool isWorkbench() const;
    // 仅识别已绑定的独立窗口或本代游戏，不参与窗口发现与授权。
    bool isStoneAge() const;
    bool followsClients() const { return follow_; }
    bool hostsGames() const { return follow_ || game_ != nullptr; }
    // 只交换完整的不可变身份快照。输入端保留旧快照用于释放已经按下的键。
    std::shared_ptr<WindowTarget> currentClient() const;
    void publishClient(std::shared_ptr<WindowTarget> client);
    HWND gameLayer() const { return layer_ ? layer_->handle() : nullptr; }
    HWND gameInput() const { return game_ ? game_->handle() : nullptr; }
    DWORD gamePid() const { return game_ ? game_->pid_ : 0; }
    bool gameFrame(RECT& workbench, RECT& layer) const;
    // 采集线程发布工作台内的相对坐标；输入线程仅在实时布局一致时取回屏幕坐标。
    void publishGameArea(std::optional<RECT> relative);
    bool inputGameArea(RECT& screen) const;
    // 只有本次会话投递过的右击才能开启短暂的菜单识别窗口，不能从浏览器指定弹出窗口句柄。
    struct MenuRequest {
        HWND source{};
        POINT anchor{};
        ULONGLONG until{};
        std::vector<HWND> existing; // 右击前已可见的浮窗即使位置重合，也不得纳入本次共享。
    };
    void requestMenu(HWND source, POINT client, std::vector<HWND> existing);
    MenuRequest menuRequest() const;
    void publishMenu(std::shared_ptr<const WindowMenu> menu);
    std::shared_ptr<const WindowMenu> menu() const;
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
    // 统一输入和两种窗口采集的物理外框，几何查询本身不能替代窗口授权或归属验证。
    static bool visualBounds(HWND window, RECT& bounds);
    bool frame(RECT& bounds) const;
private:
    WindowTarget(HWND window, DWORD pid, HANDLE process) : window_(window), pid_(pid), process_(process) {}
    // 只有显式组合授权才能绑定一个直接子窗口，不能从浏览器传入任意子窗口句柄。
    static std::shared_ptr<WindowTarget> pin(HWND window, HWND parent, BindError* error,
                                             const Identity* existing = nullptr, bool allowMinimized = false);
    bool follow_ = false; // 仅根授权使用；没有活动游戏时仍能控制原工作台。
    bool linked_ = false; // 跟随模式下的客户端还须实时满足工作台提供的承载关系。
    std::shared_ptr<WindowTarget> current_; // 由 layoutMutex_ 保护，不指向根授权自己。
    std::shared_ptr<WindowTarget> layer_, game_;
    mutable std::mutex layoutMutex_;
    // 无值表示尚无可用帧，空矩形表示当前画面只含工作台，非空矩形表示已合成的游戏区域。
    std::optional<RECT> paintedArea_;
    MenuRequest menuRequest_{}; // 下列两个字段与游戏布局共用锁，跨线程只传递不可变的命中快照。
    std::shared_ptr<const WindowMenu> menu_;
    HWND parent_{};
    HWND window_;
    DWORD pid_;
    HANDLE process_;
    // 窗口属性随 HWND 销毁；进程句柄同时防止 PID 回收造成授权漂移。
    std::wstring marker_;
    bool ownsMarker_ = false;
};
}
