#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <array>
#include <initializer_list>
#include <string_view>

namespace tv::apps {
// 面板由对话框线程独占，保留 Win32 子控件，仅负责布局、外观和视觉状态。
class LauncherView {
public:
    enum class Phase { Idle, Starting, Live, Stopping };
    ~LauncherView();
    bool attach(HWND dialog);
    void update(size_t count, Phase phase);
    // 只重绘连接状态有变化的行，不改选中项、滚动位置和复制链接。
    void setControlled(size_t row, bool controlled);
    void setWarning(bool warn);
    INT_PTR handle(UINT message, WPARAM w, LPARAM l);
private:
    enum class Font { Small, Body, Strong, Heading, Title, Count };
    enum class Icon { Window, Controlled, List, Network, Plus, Trash, Refresh, Play, Stop, Copy, Shield, Info, Lock, Check };
    HWND dialog_{};
    HWND hot_{};
    Phase phase_ = Phase::Idle;
    size_t count_ = 0;
    bool warning_ = false;
    float scale_ = 1;
    HFONT font_{};
    HFONT smallFont_{};
    HBRUSH background_{};
    Microsoft::WRL::ComPtr<ID2D1Factory> factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> stroke_;
    std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, size_t(Font::Count)> fonts_;

    static LRESULT CALLBACK childProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    HWND control(int id) const { return GetDlgItem(dialog_, id); }
    int px(int logical) const;
    void layout(UINT dpi, const RECT* suggested);
    void layoutList();
    bool createTarget();
    bool begin(HDC dc, const RECT& bounds);
    void end();
    ID2D1SolidColorBrush* ink(UINT32 rgb, float opacity = 1);
    void box(float x, float y, float w, float h, float r, UINT32 fill, UINT32 edge = 0);
    void dot(float x, float y, float radius, UINT32 color);
    void line(float x, float y, float x2, float y2, UINT32 color, float width = 1.6f);
    void polygon(std::initializer_list<D2D1_POINT_2F> path, UINT32 color);
    void label(std::wstring_view value, float x, float y, float w, float h, Font style, UINT32 color, bool center = false);
    void icon(Icon kind, float x, float y, UINT32 color);
    void emptyArt();
    void drawPanel(HDC dc);
    void drawControl(HWND control, HDC dc);
    void drawRow(const DRAWITEMSTRUCT& item);
};
}
