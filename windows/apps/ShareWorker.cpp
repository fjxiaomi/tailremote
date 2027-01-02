#include "ShareWorker.h"
#include <ws2tcpip.h>
#include <roapi.h>
#include <tlhelp32.h>
#include <cstring>
#include <new>

namespace tv::apps {
namespace {
// 只传递定长数据，不传递进程内指针、明文授权码、TLS 私钥或浏览器会话。
struct Grant {
    WindowTarget::Binding binding;
    WindowAccess access{}; // 逐项传递原授权，工作进程不能在断开后自行猜测会话类型。
    char alias[49]{};
    char salt[33]{};
    char verifier[65]{};
};

// 工作入口仅接受由同一程序的面板直接创建并交付的本轮映射，不接受文件路径和网络配置参数。
bool fromPanel(DWORD panel) {
    HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (list == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{sizeof(entry)};
    DWORD parent = 0;
    for (BOOL ok = Process32FirstW(list, &entry); ok; ok = Process32NextW(list, &entry)) {
        if (entry.th32ProcessID == GetCurrentProcessId()) { parent = entry.th32ParentProcessID; break; }
    }
    CloseHandle(list);
    if (!parent || parent != panel) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, parent);
    if (!process) return false;
    std::wstring path(32768, L'\0'), self(32768, L'\0');
    DWORD n = DWORD(path.size()), m = DWORD(self.size());
    const bool ok = WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
        QueryFullProcessImageNameW(process, 0, path.data(), &n) &&
        QueryFullProcessImageNameW(GetCurrentProcess(), 0, self.data(), &m) &&
        _wcsicmp(path.c_str(), self.c_str()) == 0;
    CloseHandle(process);
    return ok;
}
}

// 面板在恢复子进程前填好配置。控制标记必须无锁，不能在进程间共享 C++ 运行库的锁。
static_assert(std::atomic_bool::is_always_lock_free);
struct ShareWorker::Page {
    DWORD panel{}, worker{};
    char ip[INET_ADDRSTRLEN]{};
    int port{};
    unsigned count{};
    Grant grants[maxShares];
    std::atomic_bool stop{false};
    ServerStatus status;
};

ShareWorker::~ShareWorker() {
    // 面板异常退出也会关闭唯一作业句柄。作业中没有被共享的应用和游戏。
    if (job_) CloseHandle(job_);
    if (process_) CloseHandle(process_);
    if (page_) UnmapViewOfFile(page_);
}

std::unique_ptr<ShareWorker> ShareWorker::start(const AppServer& server, const std::string& ip, int port) {
    std::unique_ptr<ShareWorker> worker(new ShareWorker);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Page), nullptr);
    if (!mapping) return {};
    struct MappingGuard { HANDLE handle; ~MappingGuard() { CloseHandle(handle); } } guard{mapping};
    void* view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Page));
    if (!view) return {};
    worker->page_ = new(view) Page{};
    Page& page = *worker->page_;
    if (!server.size() || server.size() > ARRAYSIZE(page.grants) || ip.size() >= sizeof(page.ip)) return {};
    page.panel = GetCurrentProcessId();
    strcpy_s(page.ip, ip.c_str());
    page.port = port;
    for (const auto& share : server.shares_) {
        auto& grant = page.grants[page.count++];
        grant.binding = share->target_->binding();
        grant.access = share->access_;
        strcpy_s(grant.alias, share->id().c_str());
        if (share->credential_.token.size() != 32 || share->credential_.customCodeHash.size() != 64) return {};
        strcpy_s(grant.salt, share->credential_.token.c_str());
        strcpy_s(grant.verifier, share->credential_.customCodeHash.c_str());
    }

    worker->job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!worker->job_ || !SetInformationJobObject(worker->job_, JobObjectExtendedLimitInformation,
                                                   &limits, sizeof(limits))) return {};
    // 创建时原子加入私有作业，唯一可继承的句柄是匿名映射，不能继承作业自身或其他应用的句柄。
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!bytes || !InitializeProcThreadAttributeList(attrs, 2, 0, &bytes)) return {};
    struct AttrGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttrGuard() { DeleteProcThreadAttributeList(list); }
    } cleanup{attrs};
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &mapping, sizeof(mapping), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &worker->job_, sizeof(HANDLE), nullptr, nullptr)) return {};
    std::wstring path(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size()) return {};
    path.resize(n);
    std::wstring cmd = L"\"" + path + L"\" --share-worker " + std::to_wstring(UINT_PTR(mapping));
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                        nullptr, nullptr, &si.StartupInfo, &pi)) return {};
    worker->process_ = pi.hProcess;
    page.worker = pi.dwProcessId;
    const DWORD result = ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (result == DWORD(-1)) return {};
    return worker;
}

int ShareWorker::run(HANDLE mapping) {
    auto page = static_cast<Page*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Page)));
    if (!page) return 2;
    CloseHandle(mapping);
    struct ViewGuard { Page* view; ~ViewGuard() { UnmapViewOfFile(view); } } guard{page};
    IN_ADDR addr{};
    if (page->worker != GetCurrentProcessId() || !fromPanel(page->panel) ||
        !page->count || page->count > ARRAYSIZE(page->grants) || page->port < 1024 || page->port > 65535 ||
        page->ip[sizeof(page->ip)-1] || InetPtonA(AF_INET, page->ip, &addr) != 1 || !addr.S_un.S_addr) return 2;
    if (page->stop) return 0;
    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 2;
    struct Apartment { ~Apartment() { RoUninitialize(); } } apartment;
    AppServer server;
    for (unsigned i = 0; i < page->count; ++i) {
        auto& grant = page->grants[i];
        if (grant.alias[sizeof(grant.alias)-1] || strnlen(grant.salt, sizeof(grant.salt)) != 32 ||
            strnlen(grant.verifier, sizeof(grant.verifier)) != 64) return 2;
        auto share = std::make_unique<Share>(grant.alias, WindowTarget::borrow(grant.binding), grant.access);
        share->activity_ = &page->status.activity[i];
        share->credential_.token = grant.salt;
        share->credential_.customCodeHash = grant.verifier;
        SecureZeroMemory(&grant, sizeof(grant));
        if (!server.insert(std::move(share))) {
            strcpy_s(page->status.error, "共享窗口或游戏不可用，请还原窗口或刷新后重新添加。");
            return 2;
        }
    }
    return server.run(page->ip, page->port, page->stop, &page->status);
}

void ShareWorker::stop() {
    if (stopping()) return;
    // 先通知所有会话正常断开。重复点击关闭不能重置期限，否则卡住的驱动会一直阻止退出。
    deadline_ = GetTickCount64() + 2500;
    page_->stop.store(true, std::memory_order_release);
}

const char* ShareWorker::fingerprint() const {
    return page_->status.ready.load(std::memory_order_acquire) ? page_->status.fingerprint : nullptr;
}

bool ShareWorker::controlled(size_t row) const {
    if (stopping() || row >= page_->count || WaitForSingleObject(process_, 0) != WAIT_TIMEOUT) return false;
    const auto sample = page_->status.activity[row].read();
    return sample && sample->live(GetTickCount64());
}

LocalActivity* ShareWorker::activity(size_t row) {
    return !stopping() && row < page_->count ? &page_->status.activity[row] : nullptr;
}

bool ShareWorker::finished(std::string& error) {
    const auto now = GetTickCount64();
    if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) {
        if (!stopping() || now < deadline_) return false;
        if (!timedOut_) {
            // 网络或显卡驱动不返回时只回收本轮工作进程。先给系统释放套接字的时间，再复用端口。
            timedOut_ = true;
            TerminateJobObject(job_, ERROR_TIMEOUT);
            return false;
        }
        if (now - deadline_ < 500) return false;
    }
    DWORD code{};
    if (timedOut_) error = "共享进程停止超时，已请求结束本轮共享。";
    else if (page_->status.error[0]) error = page_->status.error;
    else if (!GetExitCodeProcess(process_, &code) || code) error = "共享进程异常退出，请重新启动共享。";
    return true;
}
}
