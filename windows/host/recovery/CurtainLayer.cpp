#include "CurtainLayer.h"
#include <dwmapi.h>
#include <algorithm>

namespace tv::recovery {
// 不保存用户屏幕内容。黑色类背景覆盖首次显示和重绘之间的空隙，客户区不含边框和标题。
struct CurtainLayer::Pane {
    HWND window{};
    RECT bounds{};
    bool painted{};
    ~Pane() { if (window) DestroyWindow(window); }
};

CurtainLayer::CurtainLayer() = default;
CurtainLayer::~CurtainLayer() = default;

LRESULT CALLBACK CurtainLayer::proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* pane = reinterpret_cast<Pane*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        pane = static_cast<Pane*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        if (!pane) return FALSE;
        pane->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pane));
    }
    if (!pane) return DefWindowProcW(window, message, w, l);
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT client{};
        const bool ok = dc && GetClientRect(window, &client) && !IsRectEmpty(&client) &&
                        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        pane->painted = ok && (pane->painted || EqualRect(&client, &paint.rcPaint));
        EndPaint(window, &paint);
        return 0;
    }
    case WM_SIZE: case WM_DPICHANGED: case WM_DISPLAYCHANGE:
        pane->painted = false;
        InvalidateRect(window, nullptr, TRUE);
        break;
    case WM_NCDESTROY:
        // 保留失效记录，防止 HWND 复用后把其他窗口当作遮挡或在清理时销毁。
        pane->window = nullptr;
        pane->painted = false;
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(window, message, w, l);
}

bool CurtainLayer::prepare(const DisplayTopology& layout) {
    if (failed_ || !layout.valid() || GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()) !=
        DPI_AWARENESS_PER_MONITOR_AWARE) return false;
    if (planned_ == layout && !next_.empty()) return true;
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = proc;
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = curtainClass;
    if (!RegisterClassW(&wc) && (GetLastError() != ERROR_CLASS_ALREADY_EXISTS ||
        !GetClassInfoW(instance, curtainClass, &wc) || wc.lpfnWndProc != proc)) return false;
    Group prepared;
    for (const auto& output : layout.outputs) {
        const auto src = std::find_if(layout.surfaces.begin(), layout.surfaces.end(), [&](const Surface& s) {
            return s.device == output.device;
        });
        if (src == layout.surfaces.end()) return false;
        auto pane = std::make_unique<Pane>();
        const RECT r = pane->bounds = src->bounds;
        HWND h = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, curtainClass, L"",
            WS_POPUP, r.left, r.top, r.right-r.left, r.bottom-r.top, nullptr, nullptr, instance, pane.get());
        if (!h || pane->window != h) return false;
        const BOOL disable = TRUE;
        // 系统不支持圆角首选项时无边框 WS_POPUP 仍然使用矩形背景。
        const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
        DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
        prepared.push_back(std::move(pane));
    }
    planned_ = layout;
    next_ = std::move(prepared);
    return true;
}

bool CurtainLayer::present(const DisplayTopology& layout) {
    if (failed_ || planned_ != layout || next_.empty()) return false;
    // 从第一扇窗口可见起不允许丢弃部分成功的这一组。失败时保留两组，等待监护组件收尾。
    failed_ = true;
    for (auto& pane : next_) {
        const RECT r = pane->bounds;
        HWND h = pane->window;
        if (!h || !SetWindowPos(h, HWND_TOPMOST, r.left, r.top, r.right-r.left, r.bottom-r.top,
                                SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER) ||
            !RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW)) return false;
    }
    if (FAILED(DwmFlush()) || !covers(next_, layout)) return false;
    showing_.swap(next_);
    active_ = std::move(planned_);
    next_.clear();
    failed_ = !covers(showing_, layout);
    return !failed_;
}

bool CurtainLayer::verified(const DisplayTopology& layout) const {
    return !failed_ && !showing_.empty() && active_ == layout && covers(showing_, layout);
}

bool CurtainLayer::covers(const Group& panes, const DisplayTopology& layout) {
    if (panes.empty() || panes.size() != layout.outputs.size()) return false;
    for (const auto& pane : panes) {
        HWND h = pane->window;
        RECT actual{};
        DWORD cloaked = 0;
        const auto style = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (!h || !pane->painted || !IsWindowVisible(h) || IsIconic(h) || !(style & WS_EX_TOPMOST) ||
            !(style & WS_EX_NOACTIVATE) || (style & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) ||
            !GetWindowRect(h, &actual) || !EqualRect(&actual, &pane->bounds) ||
            FAILED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) || cloaked) return false;
        // 从前向后逐个检查真实 Z 序；不仅检查主窗口，也拒绝弹窗、置顶菜单或其他可见窗口越过遮挡。
        HWND other = GetTopWindow(nullptr);
        for (unsigned seen = 0; other && other != h && seen < 4096; ++seen, other = GetWindow(other, GW_HWNDNEXT)) {
            if (!IsWindowVisible(other) || IsIconic(other) ||
                std::any_of(panes.begin(), panes.end(), [&](const auto& p) { return p->window == other; })) continue;
            RECT bounds{}, intersection{};
            if (!GetWindowRect(other, &bounds)) return false;
            if (!IntersectRect(&intersection, &bounds, &actual)) continue;
            DWORD hidden = 0;
            if (FAILED(DwmGetWindowAttribute(other, DWMWA_CLOAKED, &hidden, sizeof(hidden))) || !hidden) return false;
        }
        if (other != h) return false;
    }
    return true;
}
}
