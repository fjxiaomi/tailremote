#include "../apps/ShareWorker.h"
#include "../apps/Launcher.h"
#include <cstdlib>

// 只用于回归测试：用同一套面板和监听服务，模拟已断开客户端但驱动清理迟迟不返回。
// 延迟逻辑单独编译，正式程序没有触发测试卡顿的参数或环境开关。
int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc == 1) return tv::apps::showLauncher();
    if (argc != 3 || std::string_view(argv[1]) != "--share-worker") return 2;
    const auto handle = std::strtoull(argv[2], nullptr, 10);
    const int result = tv::apps::ShareWorker::run(reinterpret_cast<HANDLE>(handle));
    if (!result) Sleep(15000);
    return result;
}
