#include "LauncherView.h"
#include "Launcher.h"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <dwmapi.h>
#include <string>

namespace tv::apps {
namespace {
using Microsoft::WRL::ComPtr;
using namespace D2D1;
// 以逻辑像素统一布局、描边和图标，原生输入控件只占圆角边框内的文字区域。
constexpr int width = 920, height = 616;
constexpr UINT fitComboFields = WM_APP + 37;
constexpr UINT32 page = 0xf3f6fc, white = 0xffffff, inkColor = 0x18243c, muted = 0x63728c;
constexpr UINT32 blue = 0x3265ed, blueDeep = 0x2254da, blueTint = 0xeaf1ff, lineColor = 0xd7dfec;
constexpr UINT32 strokeColor = 0xe2e8f2, green = 0x008469, red = 0xc04450;
constexpr COLORREF rgb(UINT32 c) { return RGB(c >> 16, (c >> 8) & 255, c & 255); }
struct Field { int id, x, y, w; };
constexpr Field edits[] = {{IDC_ALIAS,46,242,144}, {IDC_CODE,204,242,212}, {IDC_PORT,322,462,94},
                           {IDC_LINK,476,424,286}, {IDC_FINGERPRINT,476,501,398}};
constexpr int actions[] = {IDC_RESCAN, IDC_ADD, IDC_REMOVE, IDC_TOGGLE, IDC_COPYLINK, IDC_OPEN_ADMIN, IDC_RECOVERY_CHECK};
bool combo(int id) { return id == IDC_WINDOWS || id == IDC_ADDRESS; }
std::wstring caption(HWND window) {
    std::wstring text(GetWindowTextLengthW(window) + 1, L'\0');
    text.resize(GetWindowTextW(window, text.data(), int(text.size())));
    return text;
}
}

LauncherView::~LauncherView() {
    if (font_) DeleteObject(font_);
    if (smallFont_) DeleteObject(smallFont_);
    if (background_) DeleteObject(background_);
}

int LauncherView::px(int logical) const { return int(std::lround(logical * scale_)); }

bool LauncherView::attach(HWND dialog) {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf()))) return false;
    ComPtr<IDWriteFactory> text;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(text.GetAddressOf())))) return false;
    constexpr float sizes[] = {13, 14, 14, 17, 24};
    for (size_t i = 0; i < fonts_.size(); ++i) {
        const auto weight = i >= size_t(Font::Strong) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        auto& fmt = fonts_[i];
        if (FAILED(text->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                 DWRITE_FONT_STRETCH_NORMAL, sizes[i], L"zh-CN", &fmt))) return false;
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> mark;
        if (SUCCEEDED(text->CreateEllipsisTrimmingSign(fmt.Get(), &mark))) fmt->SetTrimming(&trim, mark.Get());
    }
    factory_->CreateStrokeStyle(StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND), nullptr, 0, &stroke_);
    background_ = CreateSolidBrush(rgb(page));
    if (!background_ || !createTarget()) return false;
    dialog_ = dialog;
    // 保持系统标题栏和系统菜单；不支持标题栏着色的系统仍使用原始外观。
    const COLORREF color = rgb(page);
    DwmSetWindowAttribute(dialog_, DWMWA_CAPTION_COLOR, &color, sizeof(color));
    SetDialogDpiChangeBehavior(dialog_, DDC_DISABLE_ALL, DDC_DISABLE_ALL);
    for (int id : actions) SetWindowSubclass(control(id), childProc, 1, DWORD_PTR(this));
    for (int id : {IDC_WINDOWS, IDC_ADDRESS}) SetWindowSubclass(control(id), childProc, 1, DWORD_PTR(this));
    layout(GetDpiForWindow(dialog_), nullptr);
    return true;
}

// 将对话框限制在当前显示器工作区内。在小屏或高缩放设备上同比例缩小，避免按钮被任务栏挡住。
void LauncherView::layout(UINT dpi, const RECT* suggested) {
    MONITORINFO mi{sizeof(mi)};
    auto monitor = suggested ? MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST) : MonitorFromWindow(dialog_, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &mi)) return;
    const RECT work = mi.rcWork;
    RECT frame{};
    AdjustWindowRectExForDpi(&frame, DWORD(GetWindowLongPtrW(dialog_, GWL_STYLE)), FALSE,
                             DWORD(GetWindowLongPtrW(dialog_, GWL_EXSTYLE)), dpi);
    const int dw = frame.right - frame.left, dh = frame.bottom - frame.top;
    scale_ = std::min({dpi / 96.f, (work.right - work.left - dw - 24) / float(width),
                       (work.bottom - work.top - dh - 24) / float(height)});
    scale_ = std::max(.5f, scale_);
    const int w = px(width) + dw, h = px(height) + dh;
    const LONG left = suggested ? suggested->left : (work.left + work.right - w) / 2;
    const LONG top = suggested ? suggested->top : (work.top + work.bottom - h) / 2;
    SetWindowPos(dialog_, nullptr, std::clamp(left, work.left, std::max(work.left, work.right-w)),
                 std::clamp(top, work.top, std::max(work.top, work.bottom-h)), w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    auto makeFont = [&](int size) {
        return CreateFontW(-px(size),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Microsoft YaHei UI");
    };
    const HFONT old = font_, oldSmall = smallFont_;
    font_ = makeFont(14);
    smallFont_ = makeFont(13);
    for (int id = IDC_WINDOWS; id <= IDC_RECOVERY_CHECK; ++id) {
        const auto f = id == IDC_NOTICE || id == IDC_FINGERPRINT || id == IDC_LINK ? smallFont_ : font_;
        SendMessageW(control(id), WM_SETFONT, WPARAM(f), FALSE);
    }
    if (old) DeleteObject(old);
    if (oldSmall) DeleteObject(oldSmall);
    auto place = [&](int id, int x, int y, int cw, int ch) {
        MoveWindow(control(id), px(x), px(y), px(x+cw)-px(x), px(y+ch)-px(y), FALSE);
    };
    place(IDC_RECOVERY_CHECK, 618, 21, 122, 42);
    place(IDC_TOGGLE, 754, 21, 142, 42);
    place(IDC_RESCAN, 344, 99, 72, 32);
    place(IDC_ALLOW_LOCKED, 46, 302, 192, 41);
    place(IDC_ADD, 246, 302, 170, 41);
    place(IDC_OPEN_ADMIN, 46, 302, 370, 41);
    place(IDC_REMOVE, 800, 99, 74, 32);
    place(IDC_COPYLINK, 772, 424, 102, 40);
    place(IDC_NOTICE, 48, 580, 715, 24);
    for (auto f : edits) place(f.id, f.x+12, f.y+10, f.w-24, 22);
    for (int id : {IDC_WINDOWS, IDC_ADDRESS}) {
        const int y = id == IDC_WINDOWS ? 164 : 462;
        const int cw = id == IDC_WINDOWS ? 370 : 262;
        place(id, 46, y, cw, 280);
        SendMessageW(control(id), CB_SETDROPPEDWIDTH, px(id == IDC_WINDOWS ? 480 : 340), 0);
    }
    // 系统在对话框初始化和 DPI 变化结束时可能重设组合框高度，待默认布局完成后再校准。
    PostMessageW(dialog_, fitComboFields, 0, 0);
    SendMessageW(control(IDC_SHARES), LB_SETITEMHEIGHT, 0, px(60));
    layoutList();
    RedrawWindow(dialog_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void LauncherView::layoutList() {
    const bool live = phase_ == Phase::Live;
    HWND list = control(IDC_SHARES);
    MoveWindow(list, px(472), px(148), px(406), px(60) * (live ? 4 : 5), FALSE);
    ShowWindow(list, count_ ? SW_SHOWNA : SW_HIDE);
    ShowWindow(control(IDC_REMOVE), count_ && phase_ == Phase::Idle ? SW_SHOWNA : SW_HIDE);
    for (int id : {IDC_LINK, IDC_COPYLINK, IDC_FINGERPRINT}) ShowWindow(control(id), live ? SW_SHOWNA : SW_HIDE);
    const auto row = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (row >= 0) SendMessageW(list, LB_SETCURSEL, row, 0);
}

void LauncherView::update(size_t count, Phase phase) {
    if (!dialog_ || (count == count_ && phase == phase_)) return;
    count_ = count;
    phase_ = phase;
    layoutList();
    RedrawWindow(dialog_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void LauncherView::setControlled(size_t row, bool controlled) {
    // 使用列表项自身的数据保存图标状态；删除行时状态随行移除，不用重新匹配别名。
    HWND list = control(IDC_SHARES);
    const LPARAM state = controlled ? 1 : 0;
    if (SendMessageW(list, LB_GETITEMDATA, row, 0) == state) return;
    SendMessageW(list, LB_SETITEMDATA, row, state);
    RECT bounds{};
    if (SendMessageW(list, LB_GETITEMRECT, row, LPARAM(&bounds)) != LB_ERR)
        InvalidateRect(list, &bounds, FALSE);
}

void LauncherView::setWarning(bool warn) {
    if (warn == warning_ || !dialog_) return;
    warning_ = warn;
    InvalidateRect(dialog_, nullptr, FALSE);
}

// 软件渲染目标不要求主机存在可用的 3D 显卡。每次绘制只绑定当前控件的 DC，不缓存跨窗口的像素。
bool LauncherView::createTarget() {
    const auto props = RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(factory_->CreateDCRenderTarget(&props, &target_))) return false;
    return SUCCEEDED(target_->CreateSolidColorBrush(ColorF(0u), &brush_));
}

bool LauncherView::begin(HDC dc, const RECT& bounds) {
    if (!target_ && !createTarget()) return false;
    if (!dc || !brush_ || FAILED(target_->BindDC(dc, &bounds))) return false;
    target_->SetDpi(96 * scale_, 96 * scale_);
    target_->BeginDraw();
    target_->SetTransform(Matrix3x2F::Identity());
    return true;
}

void LauncherView::end() {
    if (target_->EndDraw() == D2DERR_RECREATE_TARGET) {
        brush_.Reset();
        target_.Reset();
        RedrawWindow(dialog_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

ID2D1SolidColorBrush* LauncherView::ink(UINT32 color, float opacity) {
    brush_->SetColor(ColorF(color, opacity));
    return brush_.Get();
}

void LauncherView::box(float x, float y, float w, float h, float r, UINT32 fill, UINT32 edge) {
    target_->FillRoundedRectangle(RoundedRect(RectF(x,y,x+w,y+h),r,r), ink(fill));
    if (edge) target_->DrawRoundedRectangle(RoundedRect(RectF(x+.5f,y+.5f,x+w-.5f,y+h-.5f),r,r), ink(edge),1);
}
void LauncherView::dot(float x, float y, float radius, UINT32 color) {
    target_->FillEllipse(D2D1::Ellipse(Point2F(x,y),radius,radius),ink(color));
}
void LauncherView::line(float x, float y, float x2, float y2, UINT32 color, float weight) {
    target_->DrawLine(Point2F(x,y),Point2F(x2,y2),ink(color),weight,stroke_.Get());
}
void LauncherView::polygon(std::initializer_list<D2D1_POINT_2F> path, UINT32 color) {
    ComPtr<ID2D1PathGeometry> shape;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory_->CreatePathGeometry(&shape)) || FAILED(shape->Open(&sink))) return;
    sink->BeginFigure(*path.begin(), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(path.begin()+1, UINT32(path.size()-1));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close())) target_->FillGeometry(shape.Get(), ink(color));
}
void LauncherView::label(std::wstring_view value, float x, float y, float w, float h, Font style, UINT32 color, bool center) {
    auto fmt = fonts_[size_t(style)].Get();
    fmt->SetTextAlignment(center ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
    target_->DrawText(value.data(), UINT32(value.size()), fmt, RectF(x,y,x+w,y+h), ink(color), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// 统一使用 20×20 逻辑像素的线性图标，避免系统图标字体随 Windows 版本变化。
void LauncherView::icon(Icon kind, float x, float y, UINT32 color) {
    auto seg = [&](float a, float b, float c, float d) { line(x+a,y+b,x+c,y+d,color); };
    auto frame = [&](float a, float b, float w, float h, float radius) {
        target_->DrawRoundedRectangle(RoundedRect(RectF(x+a,y+b,x+a+w,y+b+h),radius,radius),ink(color),1.6f);
    };
    switch (kind) {
    case Icon::Window:
        frame(1.5f,3,17,14,2.5f); seg(2,7,18,7); seg(6.5f,7,6.5f,16); break;
    case Icon::Controlled:
        // 绿色底上的显示器与指针，轮廓也与未连接的窗口图标区分。
        frame(1,2,17,12,2); seg(7,14,7,18); seg(4,18,10,18);
        box(x+9,y+7,11,9,0,green);
        polygon({{x+10,y+7},{x+20,y+11},{x+16,y+12.5f},{x+20,y+16.5f},
                 {x+18,y+18.5f},{x+14,y+14.5f},{x+12.5f,y+18}},color);
        break;
    case Icon::List:
        for (int i : {4,10,16}) { dot(x+3,y+i,1.35f,color); seg(7,float(i),18,float(i)); } break;
    case Icon::Network:
        frame(7,1.5f,6,5,1); seg(10,7,10,10); seg(4,10,16,10); seg(4,10,4,13); seg(16,10,16,13);
        frame(1.5f,13,5,5,1); frame(13.5f,13,5,5,1); break;
    case Icon::Plus: seg(4,10,16,10); seg(10,4,10,16); break;
    case Icon::Trash:
        seg(3,5,17,5); seg(8,2.5f,12,2.5f); seg(5,5,6,17); seg(6,17,14,17); seg(14,17,15,5);
        seg(8.5f,8,8.5f,14); seg(11.5f,8,11.5f,14); break;
    case Icon::Refresh:
        for (int i = 0; i < 32; ++i) {
            float a = i*.16f, b = a+.16f;
            seg(10+6.6f*std::cos(a),10+6.6f*std::sin(a),10+6.6f*std::cos(b),10+6.6f*std::sin(b));
        }
        seg(9,6,13,4); seg(13,4,10,1); break;
    case Icon::Play: polygon({{x+5,y+3},{x+17,y+10},{x+5,y+17}},color); break;
    case Icon::Stop: box(x+4,y+4,12,12,2,color); break;
    case Icon::Copy:
        frame(6.5f,6.5f,11,11,2); seg(3,12,3,3); seg(3,3,12,3); break;
    case Icon::Shield:
        seg(10,1,17,4); seg(17,4,17,10); seg(17,10,15,14.5f); seg(15,14.5f,10,18.5f);
        seg(10,18.5f,5,14.5f); seg(5,14.5f,3,10); seg(3,10,3,4); seg(3,4,10,1);
        seg(7,9,9,11); seg(9,11,13,7); break;
    case Icon::Info:
        target_->DrawEllipse(D2D1::Ellipse(Point2F(x+10,y+10),7.5f,7.5f),ink(color),1.5f);
        dot(x+10,y+6.5f,1,color); seg(10,10,10,14); break;
    case Icon::Lock:
        frame(6,2,8,10,4); box(x+3,y+8,14,10,2,page); frame(3.5f,8,13,10,2); seg(10,12,10,14); break;
    case Icon::Check: seg(4,10,8,14); seg(8,14,16,6); break;
    }
}

// 空列表用叠放的应用窗口与鼠标指针表示共享对象，所有形状按 DPI 重绘。
void LauncherView::emptyArt() {
    dot(675,250,90,0xf5f8ff);
    for (int i : {-1,1}) for (int a = 0; a < 4; ++a) for (int b = 0; b < 5; ++b)
        dot(675.f+i*(87+a*10),225.f+b*10,1.2f,0xd9e5ff);
    auto sparkle = [&](float x, float y, float r, UINT32 c) {
        polygon({{x,y-r},{x+r*.24f,y-r*.24f},{x+r,y},{x+r*.24f,y+r*.24f},
                 {x,y+r},{x-r*.24f,y+r*.24f},{x-r,y},{x-r*.24f,y-r*.24f}},c);
    };
    sparkle(584,206,9,0x759afa); sparkle(761,185,6,0x9abaff); sparkle(599,305,5,0x86a9fb);
    dot(611,185,3,0xc8d8fc); dot(766,294,3,0x88acf9);
    target_->SetTransform(Matrix3x2F::Rotation(10,Point2F(691,235)));
    box(624,192,135,92,12,0xd6e5ff,0xb7d0ff);
    box(631,200,121,76,7,0xe8f0ff);
    target_->SetTransform(Matrix3x2F::Rotation(-6,Point2F(664,255)));
    box(598,213,138,96,12,0xe0eafe);
    box(598,207,138,96,12,white,0xb8cdfb);
    box(598,207,138,24,12,0x5283fa);
    box(598,220,138,9,0,0x5283fa);
    for (int i : {610,619,628}) dot(float(i),218,2.2f,white);
    box(609,240,59,51,6,0xe6eeff);
    dot(625,254,6,0xffb64b);
    polygon({{612,286},{633,264},{645,276},{657,263},{665,271},{665,286}},0x94b6ff);
    polygon({{624,286},{649,257},{665,276},{665,286}},0x5a8cf9);
    box(679,244,43,6,3,0xa3bff9); box(679,258,31,5,2.5f,0xd3e3ff); box(679,271,36,5,2.5f,0xd3e3ff);
    target_->SetTransform(Matrix3x2F::Identity());
    polygon({{697,259},{749,284},{728,291},{742,311},{728,321},{714,301},{703,317}},white);
    polygon({{701,265},{740,283},{723,289},{737,310},{729,316},{714,295},{705,307}},0x2254d6);
    line(687,264,680,263,0x356cf5,2.4f); line(691,255,686,249,0x356cf5,2.4f); line(701,253,703,247,0x356cf5,2.4f);
}

void LauncherView::drawPanel(HDC dc) {
    RECT client{};
    GetClientRect(dialog_, &client);
    if (!begin(dc,client)) return;
    target_->Clear(ColorF(page));
    box(24,22,42,42,12,blue);
    target_->DrawRoundedRectangle(RoundedRect(RectF(33,33,57,50),3,3),ink(white),2);
    line(41,55,49,55,white,2); line(45,51,45,55,white,2);
    line(41,45,49,38,white,2); line(43,38,49,38,white,2); line(49,38,49,44,white,2);
    label(L"应用共享",80,18,110,48,Font::Title,inkColor);
    const bool live = phase_ == Phase::Live;
    const bool idle = phase_ == Phase::Idle;
    const auto status = live ? L"共享中" : idle ? L"未启动" : phase_ == Phase::Starting ? L"启动中" : L"停止中";
    box(193,30,81,26,13,live ? 0xdaf6ee : 0xe5eaf3);
    dot(207,43,3.5f,live ? 0x0dab83 : 0x8493a9);
    label(status,218,30,52,26,Font::Small,live ? green : 0x53647e);

    auto card = [&](float x, float y, float w, float h) {
        box(x,y+3,w,h,16,0xeaf0fa);
        box(x,y,w,h,16,white,strokeColor);
    };
    card(24,84,414,280); card(24,380,414,180); card(454,84,442,476);
    auto heading = [&](Icon kind, const wchar_t* text, float x, float y) {
        icon(kind,x,y,blue);
        label(text,x+30,y-6,150,32,Font::Heading,inkColor);
    };
    heading(Icon::Window,L"添加窗口",46,105);
    heading(Icon::Network,L"连接设置",46,401);
    heading(Icon::List,L"共享列表",476,105);
    box(586,104,30,22,11,blueTint);
    label(std::to_wstring(count_),586,103,30,24,Font::Small,blueDeep,true);
    line(476,143,874,143,strokeColor,1);
    const auto fieldColor = idle ? 0x394964 : muted;
    label(L"应用窗口",46,137,140,22,Font::Body,fieldColor);
    label(L"访问别名",46,215,144,22,Font::Body,fieldColor);
    label(L"授权码",204,215,62,22,Font::Body,fieldColor);
    label(L"至少 8 字节",260,215,156,22,Font::Small,muted);
    label(L"监听地址",46,435,150,22,Font::Body,fieldColor);
    label(L"端口",322,435,90,22,Font::Body,fieldColor);
    const bool local = SendMessageW(control(IDC_ADDRESS),CB_GETCURSEL,0,0) == 0;
    label(local ? L"其他设备连接时，请选择局域网或 VPN 地址。" : L"请仅在受信任的局域网或 VPN 中共享。",46,513,370,28,Font::Small,muted);
    for (auto f : edits) {
        const bool output = f.id == IDC_LINK || f.id == IDC_FINGERPRINT;
        if (output && !live) continue;
        const bool focus = GetFocus() == control(f.id);
        if (focus) box(f.x-2.f,f.y-2.f,f.w+4.f,44,11,0xdfe9ff);
        box(float(f.x),float(f.y),float(f.w),40,9,white,focus ? blue : lineColor);
    }
    if (!count_) {
        emptyArt();
        label(L"还没有共享窗口",476,344,398,32,Font::Heading,inkColor,true);
        label(L"在左侧选择应用并添加到列表",476,379,398,24,Font::Body,muted,true);
    }
    if (live) {
        line(476,391,874,391,strokeColor,1);
        label(L"访问链接",476,396,300,24,Font::Body,inkColor);
        label(L"公钥指纹",476,473,88,24,Font::Body,inkColor);
        label(L"SPKI SHA-256",552,473,260,24,Font::Small,muted);
    } else {
        box(476,465,398,74,11,0xf1f6ff);
        box(492,484,36,36,11,0xe0ebff);
        icon(Icon::Shield,500,492,blueDeep);
        label(L"仅共享指定窗口",542,477,320,24,Font::Strong,0x24416d);
        label(L"桌面和其他应用不会出现在共享画面中。",542,503,323,23,Font::Small,0x536c94);
    }
    icon(Icon::Info,24,582,warning_ ? red : muted);
    icon(Icon::Lock,800,582,muted);
    label(L"TLS 加密",827,579,70,26,Font::Small,muted);
    end();
}

// 仅重绘组合框收起时的外观，展开、键盘搜索、选择通知仍由系统组合框实现。
void LauncherView::drawControl(HWND child, HDC dc) {
    RECT bounds{};
    GetClientRect(child,&bounds);
    const int id = GetDlgCtrlID(child);
    const bool enabled = IsWindowEnabled(child);
    const bool hover = enabled && hot_ == child;
    const bool focused = enabled && GetFocus() == child;
    const bool keyboard = focused && !(SendMessageW(child,WM_QUERYUISTATE,0,0) & UISF_HIDEFOCUS);
    const auto title = caption(child);
    const bool field = combo(id);
    const bool prompt = id == IDC_WINDOWS && SendMessageW(child,CB_GETCURSEL,0,0) == 0;
    const bool pressed = enabled && (field ? SendMessageW(child,CB_GETDROPPEDSTATE,0,0) != 0 :
                                          (SendMessageW(child,BM_GETSTATE,0,0) & BST_PUSHED) != 0);
    if (!begin(dc,bounds)) return;
    const float w = bounds.right / scale_, h = bounds.bottom / scale_;
    target_->Clear(ColorF((id == IDC_TOGGLE || id == IDC_RECOVERY_CHECK) ? page : white));
    if (field) {
        box(0,0,w,h,9,enabled ? white : 0xf7f9fc,pressed || focused ? blue : hover ? 0x90abf5 : lineColor);
        label(title,13,0,w-47,h,Font::Body,prompt || !enabled ? muted : inkColor);
        line(w-25,h/2-2,w-20,h/2+3,muted);
        line(w-20,h/2+3,w-15,h/2-2,muted);
    } else {
        const bool stop = id == IDC_TOGGLE && phase_ != Phase::Idle;
        const bool primary = (id == IDC_TOGGLE && !stop) || (id == IDC_ADD && !count_) || id == IDC_COPYLINK;
        const bool textOnly = id == IDC_REMOVE || id == IDC_RESCAN;
        const auto glyph = (id == IDC_OPEN_ADMIN || id == IDC_RECOVERY_CHECK) ? Icon::Shield : id == IDC_RESCAN ? Icon::Refresh : id == IDC_ADD ? Icon::Plus :
                           id == IDC_REMOVE ? Icon::Trash : id == IDC_COPYLINK ? Icon::Copy : stop ? Icon::Stop : Icon::Play;
        UINT32 fill = white, text = blueDeep;
        if (!enabled) {
            fill = textOnly ? white : 0xe7ecf5;
            text = 0x8492aa;
        } else if (stop || id == IDC_REMOVE) {
            fill = pressed ? 0xffd4d9 : hover ? 0xffe6e9 : stop ? 0xffebee : white;
            text = red;
        } else if (primary) {
            fill = pressed ? 0x1945c3 : hover ? 0x2556df : blue;
            text = white;
        } else {
            fill = pressed ? 0xdce7ff : hover ? 0xe4edff : textOnly ? white : blueTint;
        }
        box(.5f,.5f,w-1,h-1,9,fill);
        if (keyboard) target_->DrawRoundedRectangle(RoundedRect(RectF(3,3,w-3,h-3),6,6),ink(text,.85f),1);
        const float left = (w-26-14*title.size())/2;
        const float dy = pressed ? 1.f : 0.f;
        icon(glyph,left,(h-20)/2+dy,text);
        label(title,left+26,dy,w-left-26,h,textOnly ? Font::Body : Font::Strong,text);
    }
    end();
}

void LauncherView::drawRow(const DRAWITEMSTRUCT& item) {
    if (item.itemID == UINT(-1)) return;
    const auto size = SendMessageW(item.hwndItem,LB_GETTEXTLEN,item.itemID,0);
    if (size < 0) return;
    std::wstring text(size+1,L'\0');
    SendMessageW(item.hwndItem,LB_GETTEXT,item.itemID,LPARAM(text.data()));
    text.resize(size);
    constexpr std::wstring_view sep = L"    ·    ";
    const auto at = text.find(sep);
    const auto alias = std::wstring_view(text).substr(0,at);
    const auto name = at == text.npos ? alias : std::wstring_view(text).substr(at+sep.size());
    if (!begin(item.hDC,item.rcItem)) return;
    const float w = (item.rcItem.right-item.rcItem.left)/scale_;
    const bool selected = item.itemState & ODS_SELECTED;
    target_->Clear(ColorF(white));
    if (selected) box(1,2,w-2,56,10,0xeff5ff,(item.itemState & ODS_FOCUS) ? blue : 0xc8d9ff);
    if (phase_ == Phase::Live && item.itemData) {
        box(13,12,36,36,10,green);
        icon(Icon::Controlled,21,20,white);
    } else {
        box(13,12,36,36,10,selected ? white : 0xf0f4fb);
        icon(Icon::Window,21,20,selected ? blue : muted);
    }
    label(alias,61,7,w-105,22,Font::Strong,selected ? blueDeep : inkColor);
    label(name,61,30,w-105,22,Font::Small,muted);
    if (selected) icon(Icon::Check,w-34,20,blue);
    end();
}

// 不接管鼠标或键盘输入。由原控件维持按下、焦点及可用状态，绘制层只在视觉状态变化时刷新。
LRESULT CALLBACK LauncherView::childProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    auto& view = *reinterpret_cast<LauncherView*>(ref);
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd,&ps);
        view.drawControl(hwnd,dc);
        EndPaint(hwnd,&ps);
        return 0;
    }
    case WM_PRINTCLIENT:
    case WM_PRINT:
        view.drawControl(hwnd,reinterpret_cast<HDC>(w));
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE:
        if (view.hot_ != hwnd) {
            view.hot_ = hwnd;
            TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,hwnd,0};
            TrackMouseEvent(&track);
            InvalidateRect(hwnd,nullptr,FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        if (view.hot_ == hwnd) view.hot_ = nullptr;
        InvalidateRect(hwnd,nullptr,FALSE);
        break;
    case WM_SETCURSOR:
        if (IsWindowEnabled(hwnd) && LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr,IDC_HAND)); return TRUE; }
        break;
    case WM_SETFOCUS: case WM_KILLFOCUS: case WM_ENABLE: case WM_SETTEXT:
    case CB_SETCURSEL: case CB_SHOWDROPDOWN: case BM_SETSTATE: case WM_UPDATEUISTATE: {
        auto result = DefSubclassProc(hwnd,msg,w,l);
        InvalidateRect(hwnd,nullptr,FALSE);
        return result;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd,childProc,id);
        break;
    }
    return DefSubclassProc(hwnd,msg,w,l);
}

INT_PTR LauncherView::handle(UINT msg, WPARAM w, LPARAM l) {
    if (!dialog_) return FALSE;
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(dialog_,&ps);
        drawPanel(dc);
        EndPaint(dialog_,&ps);
        return TRUE;
    }
    case WM_PRINTCLIENT:
        drawPanel(reinterpret_cast<HDC>(w));
        return TRUE;
    case WM_ERASEBKGND: return TRUE;
    case fitComboFields:
        for (int id : {IDC_WINDOWS, IDC_ADDRESS}) {
            HWND field = control(id);
            RECT rect{};
            GetWindowRect(field, &rect);
            const auto inner = SendMessageW(field, CB_GETITEMHEIGHT, WPARAM(-1), 0);
            const auto desired = inner + px(40) - (rect.bottom - rect.top);
            if (inner > 0 && desired > 0 && desired != inner)
                SendMessageW(field, CB_SETITEMHEIGHT, WPARAM(-1), desired);
        }
        return TRUE;
    case WM_DPICHANGED:
        layout(LOWORD(w),reinterpret_cast<const RECT*>(l));
        return TRUE;
    case WM_DRAWITEM:
        if (w == IDC_SHARES) { drawRow(*reinterpret_cast<DRAWITEMSTRUCT*>(l)); return TRUE; }
        break;
    case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: {
        const auto child = reinterpret_cast<HWND>(l);
        const auto dc = reinterpret_cast<HDC>(w);
        const bool notice = child == control(IDC_NOTICE);
        SetTextColor(dc, rgb(notice ? (warning_ ? red : muted) : IsWindowEnabled(child) ? inkColor : muted));
        SetBkColor(dc, rgb(notice ? page : white));
        return notice ? INT_PTR(background_) : INT_PTR(GetStockObject(WHITE_BRUSH));
    }
    case WM_COMMAND:
        if (HIWORD(w) == EN_SETFOCUS || HIWORD(w) == EN_KILLFOCUS ||
            (combo(LOWORD(w)) && (HIWORD(w) == CBN_SELCHANGE || HIWORD(w) == CBN_CLOSEUP))) {
            InvalidateRect(dialog_,nullptr,FALSE);
            if (l) InvalidateRect(reinterpret_cast<HWND>(l),nullptr,FALSE);
        }
        break;
    }
    return FALSE;
}
}
