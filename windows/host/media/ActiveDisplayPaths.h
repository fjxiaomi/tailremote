#pragma once
#include <windows.h>
#include <vector>

namespace tv {
// 活动路径保留复制模式下的每个输出；显示设备热插拔时重新取容量，不使用部分填充的数据。
struct ActiveDisplayPaths {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

inline ActiveDisplayPaths activeDisplayPaths() {
    ActiveDisplayPaths result;
    for (int attempt = 0; attempt < 3; ++attempt) {
        UINT32 n = 0, m = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &n, &m) != ERROR_SUCCESS || !n || !m) return {};
        result.paths.resize(n);
        result.modes.resize(m);
        const LONG status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &n, result.paths.data(), &m,
                                               result.modes.data(), nullptr);
        if (status == ERROR_INSUFFICIENT_BUFFER) continue;
        if (status != ERROR_SUCCESS || !n) return {};
        result.paths.resize(n);
        result.modes.resize(m);
        return result;
    }
    return {};
}
}
