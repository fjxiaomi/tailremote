#include "../host/recovery/DisplayTopology.h"
#include <cstdio>

using namespace tv::recovery;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 使用合成的原始像素坐标与显卡标识；不切换实际显示模式，不读取或改变任何用户窗口。
int main() {
    DisplayTopology layout;
    CHECK(!layout.valid());
    layout.surfaces.push_back({L"A", {0, 0, 3840, 2160}, 144, true});
    CHECK(!layout.valid());
    layout.outputs.push_back({L"A", {1, 0}, 0, DISPLAYCONFIG_ROTATION_IDENTITY});
    CHECK(layout.valid());
    // 左侧竖屏、上方横屏及复制输出：相同目标号在不同适配器上不能错误去重。
    layout.surfaces.push_back({L"B", {-1080, -400, 0, 1520}, 96, false});
    layout.outputs.push_back({L"B", {2, 0}, 0, DISPLAYCONFIG_ROTATION_ROTATE90});
    CHECK(layout.valid());
    layout.surfaces.push_back({L"C", {0, -1440, 2560, 0}, 120, false});
    layout.outputs.push_back({L"C", {1, 0}, 1, DISPLAYCONFIG_ROTATION_ROTATE180});
    CHECK(layout.valid());
    layout.outputs.push_back({L"A", {1, 0}, 2, DISPLAYCONFIG_ROTATION_IDENTITY});
    CHECK(layout.valid());
    // 覆盖期间任何变化均需重新验证，不能仅比较屏幕数量。
    auto trial = layout;
    trial.surfaces[1].dpi = 120;
    CHECK(trial.valid() && trial != layout);
    trial = layout;
    trial.outputs[1].rotation = DISPLAYCONFIG_ROTATION_ROTATE270;
    CHECK(trial.valid() && trial != layout);
    trial = layout;
    trial.surfaces[1].primary = true;
    CHECK(!trial.valid());
    trial.surfaces[0].primary = false;
    CHECK(trial.valid() && trial != layout);
    trial = layout;
    trial.outputs.back() = trial.outputs.front();
    CHECK(!trial.valid());
    trial = layout;
    trial.outputs.back().device = L"missing";
    CHECK(!trial.valid());
    trial = layout;
    trial.surfaces[1].bounds.right = 1;
    CHECK(!trial.valid());
    trial = layout;
    trial.surfaces[2].bounds.top = 0;
    CHECK(!trial.valid());
    trial = layout;
    trial.surfaces[0].dpi = 0;
    CHECK(!trial.valid());
    trial = layout;
    trial.surfaces.pop_back();
    CHECK(!trial.valid());
    return 0;
}
