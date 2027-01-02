#include "DisplayTopology.h"
#include "../media/ActiveDisplayPaths.h"
#include <shellscalingapi.h>
#include <algorithm>
#include <tuple>

namespace tv::recovery {
namespace {
// 目标号只在显卡内唯一，不能用显示名称、排列顺序或屏幕数量代表硬件身份。
auto key(const Output& o) { return std::tie(o.adapter.HighPart, o.adapter.LowPart, o.id); }

BOOL CALLBACK collect(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT x = 0, y = 0;
    if (!GetMonitorInfoW(monitor, &info) || FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) || x != y)
        return FALSE;
    auto& topology = *reinterpret_cast<DisplayTopology*>(data);
    topology.surfaces.push_back({info.szDevice, info.rcMonitor, x, (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
    return TRUE;
}

// 不依赖 DXGI 是否允许采集某个输出；获取不到名称、模式或几何信息时拒绝整个快照。
DisplayTopology snapshot() {
    DisplayTopology layout;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect, reinterpret_cast<LPARAM>(&layout))) return {};
    const auto config = activeDisplayPaths();
    for (const auto& path : config.paths) {
        const auto& src = path.sourceInfo;
        const auto& dst = path.targetInfo;
        if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || src.modeInfoIdx >= config.modes.size()) return {};
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), src.adapterId, src.id};
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return {};
        const auto& mode = config.modes[src.modeInfoIdx];
        if (mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || mode.id != src.id ||
            mode.adapterId.HighPart != src.adapterId.HighPart || mode.adapterId.LowPart != src.adapterId.LowPart) return {};
        const auto& m = mode.sourceMode;
        const auto found = std::find_if(layout.surfaces.begin(), layout.surfaces.end(), [&](const Surface& s) {
            const auto& r = s.bounds;
            return _wcsicmp(s.device.c_str(), name.viewGdiDeviceName) == 0 &&
                   r.left == m.position.x && r.top == m.position.y &&
                   static_cast<LONGLONG>(r.right)-r.left == m.width && static_cast<LONGLONG>(r.bottom)-r.top == m.height;
        });
        if (found == layout.surfaces.end()) return {};
        layout.outputs.push_back({found->device, dst.adapterId, dst.id, dst.rotation});
    }
    std::sort(layout.surfaces.begin(), layout.surfaces.end(), [](const Surface& a, const Surface& b) {
        return a.device < b.device;
    });
    std::sort(layout.outputs.begin(), layout.outputs.end(), [](const Output& a, const Output& b) {
        return key(a) < key(b);
    });
    return layout.valid() ? std::move(layout) : DisplayTopology{};
}
}

bool Surface::operator==(const Surface& other) const {
    return device == other.device && EqualRect(&bounds, &other.bounds) && dpi == other.dpi && primary == other.primary;
}

bool Output::operator==(const Output& other) const {
    return key(*this) == key(other) && device == other.device && rotation == other.rotation;
}

bool DisplayTopology::valid() const {
    unsigned primary = 0;
    for (const auto& s : surfaces) {
        if (s.device.empty() || !s.dpi || IsRectEmpty(&s.bounds)) return false;
        if (s.primary) ++primary;
        if (std::none_of(outputs.begin(), outputs.end(), [&](const Output& o) { return o.device == s.device; })) return false;
        for (const auto& other : surfaces) {
            if (&s == &other) break;
            RECT overlap{};
            if (s.device == other.device || IntersectRect(&overlap, &s.bounds, &other.bounds)) return false;
        }
    }
    for (const auto& o : outputs) {
        if (o.rotation < DISPLAYCONFIG_ROTATION_IDENTITY || o.rotation > DISPLAYCONFIG_ROTATION_ROTATE270) return false;
        if (std::none_of(surfaces.begin(), surfaces.end(), [&](const Surface& s) { return s.device == o.device; })) return false;
        for (const auto& other : outputs) {
            if (&o == &other) break;
            if (key(o) == key(other)) return false;
        }
    }
    return primary == 1;
}

DisplayTopology DisplayTopology::read() {
    // 不能把 RDP 的虚拟分辨率或经 DPI 虚拟化的坐标当作本机完整显示边界。
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session || session != WTSGetActiveConsoleSessionId() ||
        GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()) != DPI_AWARENESS_PER_MONITOR_AWARE) return {};
    auto first = snapshot();
    if (first.surfaces.empty() || first != snapshot() || session != WTSGetActiveConsoleSessionId()) return {};
    return first;
}
}
