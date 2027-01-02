#include "../host/recovery/CurtainLayer.h"
#include <objbase.h>
#include <cstdio>

using namespace tv::recovery;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s (win32=%lu)\n", __LINE__, #x, GetLastError()); return 1; } } while(0)

namespace {
// 测试只在新建且未激活的专用 Win32 桌面上绘制小矩形，不接触任何真实应用或现场显示器。
std::wstring desktopName(HDESK desktop) {
    wchar_t name[128]{};
    DWORD size = 0;
    if (!desktop || !GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &size)) return {};
    return name;
}

std::vector<HWND> windows() {
    std::vector<HWND> list;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM data) -> BOOL {
        wchar_t name[128]{};
        if (GetClassNameW(h, name, ARRAYSIZE(name)) && wcscmp(name, curtainClass) == 0)
            reinterpret_cast<std::vector<HWND>*>(data)->push_back(h);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&list));
    return list;
}

int testLayer() {
    DisplayTopology layout;
    layout.surfaces = {{L"A", {0,0,80,60}, 96, true}, {L"B", {80,0,130,90}, 144, false}};
    layout.outputs = {{L"A", {1,0}, 0, DISPLAYCONFIG_ROTATION_IDENTITY}, {L"B", {1,0}, 1, DISPLAYCONFIG_ROTATION_ROTATE90}};
    {
        CurtainLayer layer;
        CHECK(!layer.verified(layout) && !layer.present(layout) && !layer.prepare({}));
        CHECK(layer.prepare(layout) && layer.prepare(layout));
        const auto prebuilt = windows();
        CHECK(prebuilt.size() == 2);
        for (const auto h : prebuilt) CHECK(!IsWindowVisible(h));
        CHECK(layer.present(layout));
        CHECK(layer.verified(layout));
        for (const auto h : prebuilt) {
            CHECK(!GetWindowTextLengthW(h));
            CHECK(GetClassLongPtrW(h, GCLP_HBRBACKGROUND) == reinterpret_cast<ULONG_PTR>(GetStockObject(BLACK_BRUSH)));
            CHECK(!(GetWindowLongPtrW(h, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)));
            CHECK(GetActiveWindow() != h);
        }
        // 增加复制输出时不先移除旧窗口；准备完成和绘制完成是两个不同的状态。
        layout.outputs.push_back({L"A", {1,0}, 2, DISPLAYCONFIG_ROTATION_IDENTITY});
        CHECK(!layer.verified(layout));
        CHECK(layer.prepare(layout) && windows().size() == 5);
        for (const auto h : prebuilt) CHECK(IsWindowVisible(h));
        CHECK(layer.present(layout) && layer.verified(layout) && windows().size() == 3);
        for (const auto h : prebuilt) CHECK(!IsWindow(h));
        // 外来置顶窗口穿过遮挡时必须拒绝验证，不能用重新置顶伪装成从未露出。
        HWND dialog = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"STATIC", L"", WS_POPUP,
                                      5, 5, 30, 20, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        CHECK(dialog && SetWindowPos(dialog, HWND_TOPMOST, 5, 5, 30, 20, SWP_NOACTIVATE | SWP_SHOWWINDOW));
        CHECK(!layer.verified(layout));
        CHECK(DestroyWindow(dialog));
        CHECK(layer.verified(layout));
        auto all = windows();
        CHECK(DestroyWindow(all[0]) && !layer.verified(layout));
        CHECK(windows().size() == 2);
    }
    CHECK(windows().empty());
    return 0;
}
}

int main() {
    GUID id{};
    wchar_t name[48]{};
    CHECK(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, name, ARRAYSIZE(name)));
    HDESK original = GetThreadDesktop(GetCurrentThreadId());
    HDESK isolated = CreateDesktopW(name, nullptr, nullptr, 0,
        DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE, nullptr);
    CHECK(isolated && SetThreadDesktop(isolated));
    CHECK(desktopName(GetThreadDesktop(GetCurrentThreadId())) == name);
    // 直接核实专用桌面未接收用户输入，不要求有权打开当前的锁屏或安全桌面。
    BOOL receivesInput = TRUE;
    DWORD size = 0;
    CHECK(GetUserObjectInformationW(isolated, UOI_IO, &receivesInput, sizeof(receivesInput), &size));
    CHECK(size == sizeof(receivesInput) && !receivesInput);
    CHECK(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
    const int result = testLayer();
    CHECK(SetThreadDesktop(original));
    CHECK(CloseDesktop(isolated));
    return result;
}
