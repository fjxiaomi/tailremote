#pragma once
#include "DisplayTopology.h"
#include <memory>

namespace tv::recovery {
inline constexpr wchar_t curtainClass[] = L"TailRemote.Apps.PrivacyCurtain";

// 仅负责用户交互桌面的绘制和层级检查，不接受网络指令，也不具有登录或锁屏权限。
// 必须在同一个逐显示器感知的 UI 线程中使用，由独立监护组件持有至确认锁屏或注销。
class CurtainLayer final {
public:
    CurtainLayer();
    ~CurtainLayer();
    CurtainLayer(const CurtainLayer&) = delete;
    CurtainLayer& operator=(const CurtainLayer&) = delete;

    // 在解锁前按已核实的布局预建隐藏窗口。重排时旧窗口一直保留至全部新窗口通过检查。
    bool prepare(const DisplayTopology& layout);
    bool present(const DisplayTopology& layout);
    // 失败或布局变化时调用者必须立即停止输入。不得通过临时隐藏黑窗或提高应用层级恢复取画。
    bool verified(const DisplayTopology& layout) const;
private:
    struct Pane;
    using Group = std::vector<std::unique_ptr<Pane>>;
    static bool covers(const Group& panes, const DisplayTopology& layout);
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    DisplayTopology planned_, active_;
    Group next_, showing_;
    bool failed_{};
};
}
