#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace tv::recovery {
// 显示源的完整桌面像素区域，区分主屏与副屏，不使用扣掉任务栏后的工作区。
struct Surface {
    std::wstring device;
    RECT bounds{};
    UINT dpi{};
    bool primary{};
    bool operator==(const Surface& other) const;
};

// 一个活动目标对应一块输出，复制模式允许多个目标引用同一个桌面区域。
struct Output {
    std::wstring device;
    LUID adapter{};
    UINT id{};
    DISPLAYCONFIG_ROTATION rotation{};
    bool operator==(const Output& other) const;
};

// 只有 GDI 与显示配置双向匹配、两次采样一致时才对外返回有效布局。空布局不能视作已覆盖。
struct DisplayTopology {
    std::vector<Surface> surfaces;
    std::vector<Output> outputs;
    bool valid() const;
    bool operator==(const DisplayTopology&) const = default;
    static DisplayTopology read();
};
}
