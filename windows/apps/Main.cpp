#include "ShareWorker.h"
#include "Launcher.h"
#include "guard/GuardClient.h"
#include "media/DesktopSync.h"
#include <ws2tcpip.h>
#include <roapi.h>
#include <charconv>
#include <cstdio>

namespace {
std::atomic_bool stopping{false};
BOOL WINAPI onClose(DWORD signal) {
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) return FALSE;
    stopping = true;
    return TRUE;
}

// 仅在本机显式执行 --list 时输出窗口列表，网络端不能枚举进程或窗口。
BOOL CALLBACK listWindow(HWND hwnd, LPARAM) {
    wchar_t title[512];
    DWORD pid = 0;
    if (!IsWindowVisible(hwnd) || tv::WindowTarget::localApproval(hwnd) || !GetWindowTextW(hwnd, title, 512) ||
        !GetWindowThreadProcessId(hwnd, &pid) || hwnd == GetShellWindow() || pid == GetCurrentProcessId()) return TRUE;
    char text[2048]{};
    WideCharToMultiByte(CP_UTF8, 0, title, -1, text, sizeof(text), nullptr, nullptr);
    // 窗口标题由其他程序控制，不能允许它向本地终端写入控制序列。
    for (char& c : text) if (c && static_cast<unsigned char>(c) < 32) c = ' ';
    std::printf("%llu\t%lu\t%s\n", reinterpret_cast<UINT_PTR>(hwnd), pid, text);
    return TRUE;
}

// 不从命令行或 URL 读取授权码；终端关闭回显，管道输入则每行对应一个共享项。
bool readCode(std::string& code) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(in, &mode)) {
        if (!SetConsoleMode(in, mode & ~ENABLE_ECHO_INPUT)) return false;
        wchar_t line[132]{};
        DWORD n = 0;
        const bool ok = ReadConsoleW(in, line, 131, &n, nullptr) && n && line[n-1] == L'\n';
        SetConsoleMode(in, mode);
        std::fputc('\n', stderr);
        while (n && (line[n-1] == L'\r' || line[n-1] == L'\n')) --n;
        char bytes[128];
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, line, int(n), bytes, 128, nullptr, nullptr);
        if (ok && size > 0) code.assign(bytes, size);
        SecureZeroMemory(bytes, sizeof(bytes));
        SecureZeroMemory(line, sizeof(line));
        return ok && size > 0;
    }
    for (int c; (c = std::getchar()) != EOF && c != '\n';) {
        if (code.size() >= 128) return false;
        code.push_back(char(c));
    }
    return !code.empty();
}

template<typename T> bool number(std::string_view text, T& value) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size() && value != 0;
}

int serve(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--list") {
        std::puts("HWND\tPID\t窗口标题");
        EnumWindows(listWindow, 0);
        return 0;
    }
    std::string ip = "127.0.0.1";
    int port = 7450;
    tv::apps::AppServer server;
    bool any = false;
    for (int i = 1; i < argc; i += 2) {
        std::string_view key(argv[i]);
        // 后缀只修饰当前共享项，允许同一进程中的其他窗口继续采用默认锁屏策略。
        constexpr std::string_view rdpSuffix = "-rdp", lockedSuffix = "-locked";
        const bool rdp = key.starts_with("--share") && key.ends_with(rdpSuffix);
        const bool locked = key.starts_with("--share") && key.ends_with(lockedSuffix);
        if (rdp || locked) key.remove_suffix(rdp ? rdpSuffix.size() : lockedSuffix.size());
        if (i + 1 >= argc) return 1;
        const std::string value(argv[i+1]);
        if (key == "--bind") {
            IN_ADDR addr{};
            if (InetPtonA(AF_INET, value.c_str(), &addr) != 1 || addr.S_un.S_addr == 0) return 1;
            ip = value;
        } else if (key == "--port") {
            if (!number(value, port) || port < 1024 || port > 65535) return 1;
        } else if (key == "--share" || key == "--share-game" || key == "--share-workbench") {
            const auto pos = value.find('=');
            UINT_PTR handle = 0;
            if (pos == value.npos || !number(std::string_view(value).substr(pos+1), handle)) return 1;
            const auto id = value.substr(0, pos);
            const auto window = reinterpret_cast<HWND>(handle);
            // 输入密码期间句柄可能被复用，先固定窗口实例再展示标题并授权。
            tv::WindowTarget::BindError error{};
            auto target = tv::WindowTarget::bindForShare(window, &error);
            if (!target) { std::fprintf(stderr, "%s\n", tv::apps::bindErrorMessage(error)); return 2; }
            // 普通共享不隐式扩大范围；明确要求组合共享时也不静默退回空白工作台。
            if (key == "--share-workbench") {
                target = target->withClientFollowing();
                if (!target) { std::fprintf(stderr, "无法绑定工作台主窗口。\n"); return 2; }
                std::fprintf(stderr, "授权跟随本工作台当前及之后显示的托管客户端。\n");
            } else if (key == "--share-game") {
                target = target->withHostedGame();
                if (!target) { std::fprintf(stderr, "未能绑定工作台内可见的托管游戏窗口。\n"); return 2; }
                std::fprintf(stderr, "同时共享并控制托管游戏（进程 %lu）。\n", target->gamePid());
            }
            const tv::WindowAccess access{rdp || locked, rdp ? tv::activeRdpSessionId() : 0};
            if (rdp && !access.rdpSessionId) {
                std::fprintf(stderr, "-rdp 只能在已连接且已解锁的远程桌面内授权。\n");
                return 2;
            }
            if (rdp) std::fprintf(stderr, "[%s] 实验功能：锁屏或断开原 RDP 后仍允许持码者查看和控制此应用。\n", id.c_str());
            else if (locked) std::fprintf(stderr, "[%s] 实验功能：锁屏后持码者仍可连接和操作此应用。\n", id.c_str());
            listWindow(window, 0);
            std::fflush(stdout);
            std::fprintf(stderr, "[%s] 请输入授权码（8 至 128 个 UTF-8 字节）：", id.c_str());
            std::string code;
            const bool ok = readCode(code) && server.add(id, std::move(target), code, access);
            SecureZeroMemory(code.data(), code.size());
            if (!ok) { std::fprintf(stderr, "共享失败，请检查授权码、别名、窗口句柄和进程权限。\n"); return 2; }
            any = true;
        } else return 1;
    }
    return any ? server.run(ip, port, stopping) : 1;
}
}

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // 提权副本只执行固定组件的安装或卸载，不能复用管理员令牌启动面板及共享服务。
    if (argc == 2 && (std::string_view(argv[1]) == "--install-apps-guard" || std::string_view(argv[1]) == "--remove-apps-guard")) {
        FreeConsole();
        return tv::apps::guard::setupFromResource(std::string_view(argv[1]) == "--install-apps-guard");
    }
    // 内部工作入口只接受本轮面板继承的匿名映射，命令行不携带任何授权信息。
    if (argc == 3 && std::string_view(argv[1]) == "--share-worker") {
        UINT_PTR mapping = 0;
        if (!number(argv[2], mapping)) return 2;
        return tv::apps::ShareWorker::run(reinterpret_cast<HANDLE>(mapping));
    }
    if (argc == 1) {
        // 双击时只释放系统为当前进程单独创建的控制台，不隐藏用户已有的终端。
        DWORD process = 0;
        if (GetConsoleProcessList(&process, 1) == 1 && process == GetCurrentProcessId()) FreeConsole();
        return tv::apps::showLauncher();
    }
    // 只临时设置共享控制台的输出编码，退出时恢复调用者原有设置。
    const UINT previous = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(onClose, TRUE);
    const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    const int result = SUCCEEDED(hr) ? serve(argc, argv) : 2;
    if (result == 1) std::puts("TailRemote.Apps.exe --list\nTailRemote.Apps.exe [--bind IPv4] [--port 7450] --share editor=HWND [--share-game fixed=HWND | --share-workbench workbench=HWND ...]\n可在单项 --share、--share-game、--share-workbench 后加 -locked 允许锁屏控制，或加 -rdp 允许锁屏和原远程桌面断开后控制（实验）。");
    if (SUCCEEDED(hr)) RoUninitialize();
    if (previous) SetConsoleOutputCP(previous);
    return result;
}
