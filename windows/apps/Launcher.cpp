#include "ShareWorker.h"
#include "Launcher.h"
#include "LauncherView.h"
#include "recovery/RecoveryCheck.h"
#include "media/DesktopSync.h"
#include "ProtectedFs.h"
#include <shellapi.h>
#include <commctrl.h>
#include <roapi.h>
#include <algorithm>

namespace tv::apps {
namespace {
std::wstring wide(const std::string& text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring value(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), value.data(), n);
    return value;
}

// 下拉列表仅保留窗口标识和进程号。标题可能随文档或游戏帧率变化，不能作为身份依据。
struct Candidate {
    HWND handle;
    DWORD pid;
};

// 面板持有窗口授权，工作进程只借用一轮。保持面板响应，直到工作进程退出或达到停止期限。
class Launcher {
    HWND dialog_ = nullptr;
    AppServer server_;
    LauncherView view_;
    std::vector<Candidate> candidates_;
    std::shared_ptr<WindowTarget> selectedTarget_;
    // 与勾选框文案同时确定，添加时重新检查，禁止勾选后因切换会话而静默增加权限。
    DWORD selectedRdp_ = 0;
    // 失败原因随当前选择保留，防止点击添加时把权限不足误报为尚未选中窗口。
    WindowTarget::BindError bindError_ = WindowTarget::BindError::None;
    std::vector<std::string> addresses_;
    std::wstring baseUrl_;
    std::unique_ptr<ShareWorker> worker_;
    RecoveryCheck recoveryCheck_;
    bool running_ = false, closing_ = false;

    HWND control(int id) const { return GetDlgItem(dialog_, id); }
    void notice(const wchar_t* text, bool warning = false) {
        view_.setWarning(warning);
        SetDlgItemTextW(dialog_, IDC_NOTICE, text);
    }
    int selected() const { return int(SendDlgItemMessageW(dialog_, IDC_SHARES, LB_GETCURSEL, 0, 0)); }

    static BOOL CALLBACK enumerate(HWND window, LPARAM context) {
        DWORD pid = 0;
        wchar_t title[512]{};
        if (!IsWindowVisible(window) || WindowTarget::localApproval(window) || window == GetShellWindow() ||
            !GetWindowThreadProcessId(window, &pid) || pid == GetCurrentProcessId() ||
            !GetWindowTextW(window, title, ARRAYSIZE(title))) return TRUE;
        auto& panel = *reinterpret_cast<Launcher*>(context);
        std::wstring row = (IsIconic(window) ? L"[最小化] " : L"") + std::wstring(title) + L"   [" + std::to_wstring(pid) + L"]";
        if (SendMessageW(panel.control(IDC_WINDOWS), CB_ADDSTRING, 0, LPARAM(row.c_str())) >= 0)
            panel.candidates_.push_back({window, pid});
        return TRUE;
    }

    void updateSelectionControls() {
        const bool idle = !worker_;
        const bool admin = idle && bindError_ == WindowTarget::BindError::NeedsAdministrator;
        const bool editable = idle && bindError_ == WindowTarget::BindError::None;
        for (int id : {IDC_ALIAS, IDC_CODE, IDC_ADD}) EnableWindow(control(id), editable);
        EnableWindow(control(IDC_ALLOW_LOCKED), editable && selectedTarget_ != nullptr);
        ShowWindow(control(IDC_ALLOW_LOCKED), admin ? SW_HIDE : SW_SHOWNA);
        // 管理员入口不是默认添加按钮，按回车或选择窗口都不会申请提升。
        EnableWindow(control(IDC_OPEN_ADMIN), admin);
        ShowWindow(control(IDC_OPEN_ADMIN), admin ? SW_SHOWNA : SW_HIDE);
        ShowWindow(control(IDC_ADD), admin ? SW_HIDE : SW_SHOWNA);
    }

    void resetAccess() {
        CheckDlgButton(dialog_, IDC_ALLOW_LOCKED, BST_UNCHECKED);
        selectedRdp_ = activeRdpSessionId();
        SetDlgItemTextW(dialog_, IDC_ALLOW_LOCKED, selectedRdp_ ? L"锁屏或断开 RDP 后可控" : L"锁屏时允许控制（实验）");
    }

    void refresh() {
        resetAccess();
        selectedTarget_.reset();
        bindError_ = WindowTarget::BindError::None;
        updateSelectionControls();
        candidates_.clear();
        HWND windows = control(IDC_WINDOWS);
        SendMessageW(windows, CB_RESETCONTENT, 0, 0);
        SendMessageW(windows, CB_ADDSTRING, 0, LPARAM(L"选择应用或游戏窗口"));
        EnumWindows(enumerate, LPARAM(this));
        SendMessageW(windows, CB_SETCURSEL, 0, 0);
        SetDlgItemTextW(dialog_, IDC_CODE, L"");
        // 刷新网卡时仅保留仍然存在的明确选择，不能自动换到另一个网段。
        HWND addresses = control(IDC_ADDRESS);
        const auto old = size_t(SendMessageW(addresses, CB_GETCURSEL, 0, 0));
        const std::string previous = old < addresses_.size() ? addresses_[old] : "127.0.0.1";
        addresses_.clear();
        SendMessageW(addresses, CB_RESETCONTENT, 0, 0);
        auto insert = [&](const std::string& ip, const std::wstring& label) {
            if (SendMessageW(addresses, CB_ADDSTRING, 0, LPARAM(label.c_str())) >= 0) addresses_.push_back(ip);
        };
        insert("127.0.0.1", L"127.0.0.1  ·  仅本机");
        for (const auto& nic : listDirectInterfaces()) insert(nic.address, wide(nic.address + "  ·  " + nic.name));
        auto it = std::find(addresses_.begin(), addresses_.end(), previous);
        SendMessageW(addresses, CB_SETCURSEL, it == addresses_.end() ? 0 : it - addresses_.begin(), 0);
        notice(candidates_.empty() ? L"未找到可选窗口。请打开应用后点击刷新。" : L"每个窗口可设置独立的授权码。");
    }

    void suggestAlias() {
        for (unsigned n = 1;; ++n) {
            const auto alias = "app" + std::to_string(n);
            size_t i = 0;
            while (i < server_.size() && server_.item(i).id() != alias) ++i;
            if (i == server_.size()) {
                SetDlgItemTextW(dialog_, IDC_ALIAS, wide(alias).c_str());
                return;
            }
        }
    }

    void updateLink() {
        const int row = selected();
        const bool valid = row >= 0 && size_t(row) < server_.size();
        std::wstring url;
        if (valid && worker_ && running_ && !worker_->stopping() && server_.item(row).valid())
            url = baseUrl_ + wide(server_.item(row).id());
        SetDlgItemTextW(dialog_, IDC_LINK, url.c_str());
        EnableWindow(control(IDC_COPYLINK), !url.empty());
        EnableWindow(control(IDC_REMOVE), valid && !worker_);
        EnableWindow(control(IDC_TOGGLE), worker_ ? running_ && !worker_->stopping() : server_.size() > 0);
        using Phase = LauncherView::Phase;
        view_.update(server_.size(), !worker_ ? Phase::Idle : worker_->stopping() ? Phase::Stopping :
                     running_ ? Phase::Live : Phase::Starting);
    }

    void setEditing(bool enabled) {
        for (int id : {IDC_WINDOWS, IDC_RESCAN, IDC_ADDRESS, IDC_PORT}) EnableWindow(control(id), enabled);
        updateSelectionControls();
        SetDlgItemTextW(dialog_, IDC_TOGGLE, enabled ? L"开始共享" : L"停止共享");
        SetDlgItemTextW(dialog_, IDC_FINGERPRINT, L"");
        updateLink();
    }

    // 先绑定用户实际选中的窗口实例。即使输入授权码时窗口被销毁，复用的句柄也无法继承选择。
    void chooseWindow() {
        // 锁屏权限只适用于这一次选择，不能随刷新、换窗或添加下一项自动继承。
        resetAccess();
        selectedTarget_.reset();
        SetDlgItemTextW(dialog_, IDC_CODE, L"");
        bindError_ = WindowTarget::BindError::None;
        const auto index = SendMessageW(control(IDC_WINDOWS), CB_GETCURSEL, 0, 0);
        if (index > 0 && size_t(index) <= candidates_.size()) {
            const auto& candidate = candidates_[index - 1];
            DWORD pid = 0;
            if (!GetWindowThreadProcessId(candidate.handle, &pid) || pid != candidate.pid) {
                bindError_ = WindowTarget::BindError::Unavailable;
            } else {
                selectedTarget_ = WindowTarget::bindForShare(candidate.handle, &bindError_);
                if (!GetWindowThreadProcessId(candidate.handle, &pid) || pid != candidate.pid) {
                    selectedTarget_.reset();
                    bindError_ = WindowTarget::BindError::Unavailable;
                }
            }
        }
        updateSelectionControls();
        if (!selectedTarget_) return notice(wide(bindErrorMessage(bindError_)).c_str(), true);
        notice(IsIconic(selectedTarget_->handle()) ? L"此窗口已最小化。控制连接建立后才会还原窗口。" :
                                                L"请输入该窗口的授权码，然后点击“添加到列表”。");
    }

    // 仅响应本机面板的明确点击。另开空白实例，用户重新选择并授权，不传入目标、授权码或监听参数。
    void openAdminPanel() {
        if (bindError_ != WindowTarget::BindError::NeedsAdministrator || worker_ ||
            fs::isCurrentProcessElevated()) return;
        const int answer = MessageBoxW(dialog_,
            L"建议优先以普通权限运行目标应用。若确需共享管理员窗口，请仅授权给可信人员。\n\n"
            L"是否通过 Windows 权限确认打开新的管理员面板？新面板不会自动共享，请重新选择窗口并设置授权码。",
            L"TailRemote Apps · 管理员权限", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
        if (answer != IDYES) return;
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (!length || length >= path.size()) return notice(L"未能确定本程序路径，请手动以管理员身份打开。", true);
        path.resize(length);
        const auto dir = fs::parentPath(path);
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        info.hwnd = dialog_;
        info.lpVerb = L"runas";
        info.lpFile = path.c_str();
        info.lpDirectory = dir.c_str();
        info.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&info)) {
            return notice(GetLastError() == ERROR_CANCELLED ? L"已取消管理员授权，未共享该窗口。" :
                          L"无法打开管理员面板。请检查 Windows 权限设置。", true);
        }
        if (!server_.size()) EndDialog(dialog_, 0);
        else notice(L"已请求打开管理员面板。当前列表已保留，请勿在两个面板使用同一监听端口。");
    }

    void add() {
        if (!selectedTarget_) return notice(wide(bindErrorMessage(bindError_)).c_str(), true);
        RECT bounds{};
        wchar_t title[512]{};
        if (!selectedTarget_->negotiationBounds(bounds) || !GetWindowTextW(selectedTarget_->handle(), title, ARRAYSIZE(title)))
            return notice(L"窗口已关闭、隐藏或尺寸不可用。请刷新后重新选择。", true);
        wchar_t alias[50]{};
        GetDlgItemTextW(dialog_, IDC_ALIAS, alias, ARRAYSIZE(alias));
        const std::wstring name(alias);
        if (name.empty() || name.size() > 48 || name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != name.npos)
            return notice(L"别名请使用 1 至 48 位英文字母、数字、下划线或短横线。", true);
        // 仅在本机逐次确认后，将额外的画面和输入窗口纳入这个别名的授权范围。
        auto sharingTarget = selectedTarget_;
        if (selectedTarget_->isWorkbench()) {
            const int answer = MessageBoxW(dialog_,
                L"是否允许同一授权码查看并操作这个工作台当前及以后显示的游戏客户端？\n\n"
                L"是：跟随客户端。允许在工作台内启动、关闭、切换客户端，关闭游戏不断开共享。\n"
                L"否：只共享工作台。\n取消：不添加。", L"跟随工作台客户端？",
                MB_ICONQUESTION | MB_YESNOCANCEL | MB_DEFBUTTON2);
            if (answer == IDYES) {
                sharingTarget = selectedTarget_->withClientFollowing();
                if (!sharingTarget) return notice(L"工作台窗口已变化，请刷新后重新添加。", true);
            } else if (answer != IDNO) return;
        } else if (auto combined = selectedTarget_->withHostedGame()) {
            const auto question = L"检测到工作台内的独立游戏窗口（进程 " + std::to_wstring(combined->gamePid()) +
                L"）。是否允许使用同一授权码查看并控制游戏？\n\n是：同时共享工作台和当前游戏。\n否：只共享工作台。\n取消：不添加。";
            const int answer = MessageBoxW(dialog_, question.c_str(), L"同时共享托管游戏？",
                                           MB_ICONQUESTION | MB_YESNOCANCEL | MB_DEFBUTTON2);
            if (answer == IDYES) sharingTarget = std::move(combined);
            else if (answer != IDNO) return;
        }
        // 明文只用于派生当前窗口的校验值，列表、链接和日志均不保存授权码。
        wchar_t password[130]{};
        char bytes[128]{};
        int n = GetDlgItemTextW(dialog_, IDC_CODE, password, ARRAYSIZE(password));
        int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, password, n, bytes, sizeof(bytes), nullptr, nullptr);
        SecureZeroMemory(password, sizeof(password));
        const std::string_view code(bytes, size);
        const bool validCode = size >= 8 && isValidDirectCode(code);
        std::string id;
        for (wchar_t ch : name) id.push_back(static_cast<char>(ch));
        const bool allowLocked = IsDlgButtonChecked(dialog_, IDC_ALLOW_LOCKED) == BST_CHECKED;
        const WindowAccess access{allowLocked, allowLocked ? selectedRdp_ : 0};
        const bool added = validCode && server_.add(id, sharingTarget, code, access);
        SecureZeroMemory(bytes, sizeof(bytes));
        if (!validCode) return notice(L"请输入 8 至 128 个 UTF-8 字节的非空白授权码。", true);
        // 选择窗口之后系统仍可能锁屏；不能悄悄降级授权，也不能将权限拒绝误报为别名冲突。
        if (!added && access.allowLocked && currentProcessSessionState().windowMode({}) != WindowSessionMode::Interactive)
            return notice(L"当前桌面未解锁，不能新增锁屏控制权限。请由机主解锁后重新选择窗口。", true);
        if (!added && access.rdpSessionId && activeRdpSessionId() != access.rdpSessionId)
            return notice(L"远程桌面会话已变化，请重新连接并选择窗口。", true);
        if (!added) return notice(L"添加失败。请检查别名或窗口是否重复，一次最多添加 16 项。", true);
        SetDlgItemTextW(dialog_, IDC_CODE, L"");
        const auto label = name + L"    ·    " + (access.rdpSessionId ? L"[锁屏/RDP断开可控] " : allowLocked ? L"[锁屏可控] " : L"") +
            (sharingTarget->followsClients() ? L"[跟随客户端] " : sharingTarget->gameLayer() ? L"[含托管游戏] " : L"") + title;
        auto row = SendMessageW(control(IDC_SHARES), LB_ADDSTRING, 0, LPARAM(label.c_str()));
        if (row < 0) {
            server_.remove(server_.size() - 1);
            return notice(L"无法更新共享列表，未添加该窗口。", true);
        }
        selectedTarget_.reset();
        CheckDlgButton(dialog_, IDC_ALLOW_LOCKED, BST_UNCHECKED);
        updateSelectionControls();
        SendMessageW(control(IDC_SHARES), LB_SETCURSEL, row, 0);
        SendMessageW(control(IDC_WINDOWS), CB_SETCURSEL, 0, 0);
        suggestAlias();
        updateLink();
        notice(L"窗口已添加。可继续添加，或点击右上角的“开始共享”。");
    }

    void remove(size_t index) {
        if (index >= server_.size()) return;
        server_.remove(index);
        SendMessageW(control(IDC_SHARES), LB_DELETESTRING, index, 0);
        if (server_.size()) SendMessageW(control(IDC_SHARES), LB_SETCURSEL, std::min(index, server_.size()-1), 0);
    }

    void start() {
        BOOL valid = FALSE;
        const UINT port = GetDlgItemInt(dialog_, IDC_PORT, &valid, FALSE);
        if (!valid || port < 1024 || port > 65535) return notice(L"请输入 1024 至 65535 之间的端口号。", true);
        auto index = size_t(SendMessageW(control(IDC_ADDRESS), CB_GETCURSEL, 0, 0));
        if (index >= addresses_.size() || !server_.size()) return notice(L"请选择监听地址并添加应用。", true);
        const auto ip = addresses_[index];
        baseUrl_ = L"https://" + wide(ip) + L":" + std::to_wstring(port) + L"/app/";
        if (!SetTimer(dialog_, 1, 100, nullptr)) return notice(L"无法启动状态监视，请重新打开程序。", true);
        notice(L"正在启动共享…");
        SetDlgItemTextW(dialog_, IDC_CODE, L"");
        worker_ = ShareWorker::start(server_, ip, int(port));
        if (!worker_) {
            KillTimer(dialog_, 1);
            return notice(L"无法启动独立共享进程，请检查系统权限。", true);
        }
        setEditing(false);
    }

    // 停止与关窗共用同一倒计时。关闭优先于返回编辑状态，不能在消息循环同步等待网络或采集。
    void stop(bool close) {
        closing_ |= close;
        worker_->stop();
        updateLink();
        notice(closing_ ? L"正在断开连接并关闭，通常不超过 3 秒…" : L"正在停止共享，可直接关闭面板…");
    }

    void poll() {
        if (!worker_) return;
        std::string error;
        if (worker_->finished(error)) {
            KillTimer(dialog_, 1);
            const bool stopped = worker_->stopping();
            worker_.reset();
            if (closing_) { EndDialog(dialog_, 0); return; }
            running_ = false;
            for (size_t i = server_.size(); i > 0; --i) if (!server_.item(i-1).valid()) remove(i-1);
            setEditing(true);
            notice(!error.empty() ? wide(error).c_str() : stopped ? L"共享已停止。" : L"共享窗口已关闭，请刷新后重新添加。", !error.empty());
        } else if (!worker_->stopping() && !running_ && worker_->fingerprint()) {
            running_ = true;
            SetDlgItemTextW(dialog_, IDC_FINGERPRINT, wide(worker_->fingerprint()).c_str());
            updateLink();
            notice(L"共享中。选择列表中的窗口即可复制对应链接；请单独告知对方授权码。");
        } else if (running_ && IsWindowEnabled(control(IDC_COPYLINK)) && selected() >= 0 && !server_.item(selected()).valid()) {
            updateLink();
            notice(L"所选窗口已关闭，其他共享不受影响。");
        }
        // 逐项更新，不能只看当前选中项。工作进程退出时同一轮轮询也会清除残留标记。
        for (size_t i = 0; i < server_.size(); ++i)
            view_.setControlled(i, worker_ && running_ && worker_->controlled(i));
    }

    INT_PTR handle(UINT msg, WPARAM w, LPARAM l) {
        if (auto handled = view_.handle(msg, w, l)) return handled;
        if (msg == WM_INITDIALOG) {
            if (fs::isCurrentProcessElevated()) SetWindowTextW(dialog_, L"TailRemote Apps  ·  管理员");
            HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
            SendMessageW(dialog_, WM_SETICON, ICON_BIG, LPARAM(icon));
            SetDlgItemInt(dialog_, IDC_PORT, 7450, FALSE);
            SendMessageW(control(IDC_ALIAS), EM_SETLIMITTEXT, 49, 0);
            SendMessageW(control(IDC_CODE), EM_SETLIMITTEXT, 129, 0);
            SendMessageW(control(IDC_PORT), EM_SETLIMITTEXT, 6, 0);
            if (!view_.attach(dialog_)) {
                MessageBoxW(dialog_, L"无法初始化 Windows 图形组件。", L"TailRemote Apps", MB_ICONERROR);
                EndDialog(dialog_, 2);
                return TRUE;
            }
            refresh();
            suggestAlias();
            setEditing(true);
            return TRUE;
        }
        if (msg == WM_TIMER && w == 1) { poll(); return TRUE; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            if (!worker_) EndDialog(dialog_, 0);
            else stop(true);
            return TRUE;
        }
        if (msg != WM_COMMAND) return FALSE;
        const int id = LOWORD(w);
        if (id == IDC_WINDOWS && HIWORD(w) == CBN_SELCHANGE && !worker_) {
            chooseWindow();
            return TRUE;
        }
        if (id == IDC_SHARES && HIWORD(w) == LBN_SELCHANGE) { updateLink(); return TRUE; }
        if (HIWORD(w) != BN_CLICKED) return FALSE;
        if (id == IDC_RECOVERY_CHECK && HWND(l) == control(id)) {
            if (!recoveryCheck_.show(dialog_, server_, worker_, size_t(selected())))
                notice(L"无法打开本机恢复检查窗口。", true);
        } else if (id == IDC_COPYLINK && IsWindowEnabled(control(id))) {
            SendMessageW(control(IDC_LINK), EM_SETSEL, 0, -1);
            SendMessageW(control(IDC_LINK), WM_COPY, 0, 0);
            notice(L"已复制访问链接，不包含授权码。");
        } else if (id == IDC_TOGGLE && worker_) {
            stop(false);
        } else if (!worker_) {
            if (id == IDC_RESCAN) refresh();
            else if (id == IDC_OPEN_ADMIN && HWND(l) == control(IDC_OPEN_ADMIN)) openAdminPanel();
            else if (id == IDC_ALLOW_LOCKED) {
                const bool checked = IsDlgButtonChecked(dialog_, id) == BST_CHECKED;
                if (checked && selectedRdp_)
                    notice(L"实验：锁屏或断开 RDP 后持码者仍可操作此应用。请勿注销；应用停止出画时不能控制。", true);
                else notice(checked ? L"锁屏后持码者仍可连接和操作此应用。请仅授权可信人员，部分窗口可能停止出画。" :
                                     L"锁屏或断开 RDP 后将断开此应用并拒绝新连接。", checked);
            }
            else if (id == IDC_ADD) add();
            else if (id == IDC_REMOVE) { remove(size_t(selected())); suggestAlias(); updateLink(); notice(L"已移除所选窗口。"); }
            else if (id == IDC_TOGGLE) start();
        }
        return TRUE;
    }

    static INT_PTR CALLBACK proc(HWND dialog, UINT msg, WPARAM w, LPARAM l) {
        auto* panel = reinterpret_cast<Launcher*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (msg == WM_INITDIALOG) {
            panel = reinterpret_cast<Launcher*>(l);
            panel->dialog_ = dialog;
            if (!SetPropW(dialog, WindowTarget::localOnly, HANDLE(1))) { EndDialog(dialog, 2); return TRUE; }
            SetWindowLongPtrW(dialog, DWLP_USER, LONG_PTR(panel));
        }
        return panel ? panel->handle(msg, w, l) : FALSE;
    }
public:
    int show() {
        INT_PTR rc = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SHARE), nullptr, proc, LPARAM(this));
        worker_.reset();
        if (rc != -1) return int(rc);
        MessageBoxW(nullptr, L"无法创建应用共享面板，请确认使用的是完整的 Windows 版本。", L"TailRemote Apps", MB_ICONERROR);
        return 2;
    }
};
}

int showLauncher() {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    // ShellExecuteEx 使用 UI 线程的单线程单元；后台共享仍在独立多线程单元运行。
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const int result = Launcher{}.show();
    if (SUCCEEDED(hr)) CoUninitialize();
    return result;
}
}
