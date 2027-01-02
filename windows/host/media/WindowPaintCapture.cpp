#include "WindowPaintCapture.h"
#include "WindowMenu.h"
#include "CapturePolicy.h"
#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace tv {
namespace {
// PrintWindow 是同步调用，目标无响应时不能让停止共享、换设备或其他窗口跟着阻塞。
// 每个会话最多挂起一帧，进程内再设总上限，防止反复重连产生无界的阻塞任务。
std::atomic_uint inFlight{};
constexpr ULONGLONG maxAgeMs = 1200;

bool permitsPaint(HWND window) {
    DWORD affinity{};
    return window && IsWindowVisible(window) && !IsIconic(window) &&
           GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_NONE;
}

// 位图按窗口外框分配，按与输入相同的可见边框取像素。任何源和目的区域越界均丢弃本帧。
struct Bitmap {
    HDC dc{};
    HBITMAP bitmap{};
    HGDIOBJ saved{};
    uint8_t* pixels{};
    int stride{}, width{}, height{};
    ~Bitmap() { clear(); }
    void clear() {
        if (saved) SelectObject(dc, saved);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        saved = nullptr;
        bitmap = nullptr;
        dc = nullptr;
        pixels = nullptr;
    }

    bool draw(HWND window, const RECT& frame, UINT flags = PW_RENDERFULLCONTENT) {
        RECT outer{}, clip{};
        if (!GetWindowRect(window, &outer) || !IntersectRect(&clip, &frame, &outer) || !EqualRect(&clip, &frame)) return false;
        const LONG w = outer.right - outer.left, h = outer.bottom - outer.top;
        if (w < 2 || h < 2 || w > 8192 || h > 8192 || int64_t(w)*h > 16777216) return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        void* bits{};
        bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap || !bits || !(saved = SelectObject(dc, bitmap))) return false;
        stride = w * 4;
        width = frame.right - frame.left;
        height = frame.bottom - frame.top;
        pixels = static_cast<uint8_t*>(bits) + (frame.top - outer.top)*stride + (frame.left - outer.left)*4;
        std::memset(bits, 0, size_t(stride)*h);
        if (!permitsPaint(window) || !PrintWindow(window, dc, flags)) return false;
        GdiFlush();
        RECT check{};
        if (!GetWindowRect(window, &check) || !EqualRect(&check, &outer) || !permitsPaint(window)) return false;
        // 部分硬件表面会返回成功但没有绘制客户区。空黑、纯白或统一灰底不作为可操作的首帧。
        RECT client{};
        POINT origin{};
        if (!GetClientRect(window, &client) || !ClientToScreen(window, &origin)) return false;
        OffsetRect(&client, origin.x, origin.y);
        if (!IntersectRect(&clip, &client, &frame)) return false;
        OffsetRect(&clip, -frame.left, -frame.top);
        const auto* first = pixels + clip.top*stride + clip.left*4;
        for (LONG y = clip.top; y < clip.bottom; y += 3) {
            for (LONG x = clip.left; x < clip.right; x += 3) {
                const auto* p = pixels + y*stride + x*4;
                if (p[0] != p[1] || p[1] != p[2] || p[0] != first[0]) return true;
            }
        }
        return false;
    }

    bool overlay(const Bitmap& layer, const RECT& pos) {
        const int w = pos.right-pos.left, h = pos.bottom-pos.top;
        if (pos.left < 0 || pos.top < 0 || pos.right > width || pos.bottom > height ||
            w < 1 || h < 1 || w > layer.width || h > layer.height) return false;
        for (int y = 0; y < h; ++y)
            std::memcpy(pixels + (pos.top+y)*stride + pos.left*4, layer.pixels + y*layer.stride, size_t(w)*4);
        return true;
    }
};
}

// 后台任务只持有这一帧的引用和私有输出，不引用 Desktop、编码器或网络会话。
// 即使窗口在停止后才响应，迟到结果也没有途径发布输入布局或视频包。
struct WindowPaintCapture::Frame {
    std::shared_ptr<WindowTarget> target, client;
    std::shared_ptr<WindowMenu> menu;
    RECT root{}, area{};
    int width{}, height{};
    ULONGLONG started = GetTickCount64();
    std::atomic_bool cancelled{false};
    std::mutex completionMutex;
    std::condition_variable completed;
    bool done{};

    // 回调执行期间不持有完成锁，目标程序即使不响应也不阻塞停止、切换或超时检查。
    bool waitUntil(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock(completionMutex);
        return done || (deadline > std::chrono::steady_clock::now() && completed.wait_until(lock, deadline, [&] { return done; }));
    }
    WindowPaintStatus result = WindowPaintStatus::Empty;
    std::vector<uint8_t> nv12;

    bool valid() const {
        RECT now{}, game{};
        if (cancelled.load() || GetTickCount64()-started > maxAgeMs || !target->frame(now) ||
            !EqualRect(&now, &root) || !permitsPaint(target->handle())) return false;
        if (client && (!client->gameFrame(now, game) || !EqualRect(&now, &root) || !EqualRect(&game, &area) ||
                       !permitsPaint(client->gameLayer()))) return false;
        return !menu || (menu->valid(client ? *client : *target) && permitsPaint(menu->popup->handle()));
    }

    Method rootMethod{}, gameMethod{};

    // 部分加速窗口普通绘制只返回边框或占位背景。开始时与完整内容比对；动画导致的一次差异再确认一次。
    static bool comparable(const Bitmap& a, const Bitmap& b) {
        if (a.width != b.width || a.height != b.height) return false;
        unsigned mismatch = 0;
        for (int row = 0; row < 12; ++row) {
            const int y = (2*row + 1) * a.height / 24;
            for (int col = 0; col < 16; ++col) {
                const int x = (2*col + 1) * a.width / 32;
                const auto* p = a.pixels + y*a.stride + 4*x;
                const auto* q = b.pixels + y*b.stride + 4*x;
                if (std::abs(p[0]-q[0]) + std::abs(p[1]-q[1]) + std::abs(p[2]-q[2]) > 72) ++mismatch;
            }
        }
        return mismatch <= 24;
    }

    bool render(Bitmap& output, HWND window, const RECT& rect, Method& method) const {
        if (!valid()) return false;
        if (method == Method::Full) return output.draw(window, rect);
        if (method == Method::Fast) {
            if (output.draw(window, rect, 0)) return true;
            // 快速路径突然变为空白时，只重新绘制原窗口，禁止使用上一帧填充。
            output.clear();
            method = Method::Full;
            return valid() && output.draw(window, rect);
        }
        Bitmap probe;
        const bool fast = probe.draw(window, rect, 0);
        if (!valid() || !output.draw(window, rect)) return false;
        if (fast && comparable(probe, output)) method = Method::Fast;
        else method = fast && method == Method::Probe ? Method::Confirm : Method::Full;
        return true;
    }

    void paint() {
        if (!valid()) { result = WindowPaintStatus::Rejected; return; }
        Bitmap base;
        if (!render(base, target->handle(), root, rootMethod)) return;
        if (client) {
            // 只合成当前授权的游戏实例。切换、移位、消失或保护标志变化时整帧作废。
            Bitmap game;
            RECT pos = area;
            OffsetRect(&pos, -root.left, -root.top);
            if (!render(game, client->gameLayer(), area, gameMethod) || !base.overlay(game, pos)) {
                result = WindowPaintStatus::GameEmpty;
                return;
            }
        }
        if (menu) {
            Bitmap popup;
            if (!valid() || !popup.draw(menu->popup->handle(), menu->actual) || !base.overlay(popup, menu->shown)) return;
        }
        if (!valid()) return;
        nv12.resize(size_t(width)*height*3/2);
        bgraToNv12Bt709Scaled(base.pixels, base.stride, base.width, base.height, width, height, nv12.data());
        result = WindowPaintStatus::Ready;
    }

    static void CALLBACK run(PTP_CALLBACK_INSTANCE, void* context) {
        std::unique_ptr<std::shared_ptr<Frame>> ref(static_cast<std::shared_ptr<Frame>*>(context));
        (*ref)->paint();
        --inFlight;
        {
            std::lock_guard lock((*ref)->completionMutex);
            (*ref)->done = true;
        }
        (*ref)->completed.notify_one();
    }
};

WindowPaintCapture::WindowPaintCapture(std::shared_ptr<WindowTarget> target) : target_(std::move(target)) {}

void WindowPaintCapture::clearMenu() {
    if (menuOwner_) menuOwner_->publishMenu(nullptr);
    menu_.reset();
    menuOwner_.reset();
}

WindowPaintCapture::~WindowPaintCapture() {
    if (pending_) pending_->cancelled.store(true);
    clearMenu();
    if (client_) client_->publishGameArea(std::nullopt);
    if (target_->followsClients()) target_->publishClient(nullptr);
}

CaptureResult WindowPaintCapture::read(unsigned timeout, SIZE& size, int width, int height, std::vector<uint8_t>& nv12, int fps) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono;
    const auto deadline = Clock::now() + milliseconds(std::min(timeout, 40u));
    if (!target_->valid()) return CaptureResult::Error;
    if (!pending_) {
        if (Clock::now() < nextPaint_) {
            if (timeout) std::this_thread::sleep_until(std::min(deadline, nextPaint_));
            if (Clock::now() < nextPaint_) return CaptureResult::Timeout;
        }
        // 按提交时刻而不是交付时刻排期。编码和窗口绘制的耗时已经包含在一帧内，不再叠加固定休眠。
        // 偶发调度抖动沿用原节拍；若严重落后，放弃积压的时间槽，不密集补发跨进程请求。
        const auto start = Clock::now();
        const auto interval = nanoseconds(1000000000LL / std::clamp(fps, 1, 30));
        if (nextPaint_ == Clock::time_point{} || start - nextPaint_ > interval/4) nextPaint_ = start;
        nextPaint_ += interval;
        const auto now = GetTickCount64();
        RECT root{}, area{};
        if (!target_->frame(root)) { status_ = WindowPaintStatus::Rejected; return CaptureResult::Timeout; }
        if (size.cx != root.right-root.left || size.cy != root.bottom-root.top) {
            size = {root.right-root.left, root.bottom-root.top};
            return CaptureResult::Recreate;
        }
        if (client_ && !client_->gameFrame(root, area)) {
            client_->publishGameArea(std::nullopt);
            client_.reset();
            gameMethod_ = Method::Probe;
            nextSearch_ = 0;
        }
        if (!client_ && now >= nextSearch_) {
            nextSearch_ = now + 150;
            auto client = target_->followsClients() ? target_->withHostedGame() : target_;
            if (client && client->gameFrame(root, area)) {
                client_ = std::move(client);
                if (target_->followsClients()) target_->publishClient(client_);
            }
        }
        auto owner = client_ ? client_ : target_;
        if (menu_ && (owner != menuOwner_ || !menu_->valid(*owner))) clearMenu();
        if (!menu_ && (menu_ = WindowMenu::find(*owner))) menuOwner_ = owner;
        if (++inFlight > 8) {
            --inFlight;
            status_ = WindowPaintStatus::Busy;
            return CaptureResult::Timeout;
        }
        pending_ = std::make_shared<Frame>();
        pending_->target = target_;
        pending_->client = client_;
        pending_->menu = menu_;
        pending_->root = root;
        pending_->area = area;
        pending_->width = width;
        pending_->height = height;
        pending_->rootMethod = rootMethod_;
        pending_->gameMethod = gameMethod_;
        auto ref = new std::shared_ptr<Frame>(pending_);
        if (!TrySubmitThreadpoolCallback(Frame::run, ref, nullptr)) {
            --inFlight;
            delete ref;
            pending_.reset();
            status_ = WindowPaintStatus::Busy;
            return CaptureResult::Timeout;
        }
    }
    if (!pending_->waitUntil(deadline)) {
        const auto now = GetTickCount64();
        if (now >= pending_->started && now-pending_->started > maxAgeMs) status_ = WindowPaintStatus::Busy;
        return CaptureResult::Timeout;
    }
    auto frame = std::move(pending_);
    status_ = frame->result;
    if (status_ != WindowPaintStatus::Ready || frame->width != width || frame->height != height || !frame->valid()) {
        if (status_ == WindowPaintStatus::Ready) status_ = WindowPaintStatus::Rejected;
        if (client_) client_->publishGameArea(std::nullopt);
        nextPaint_ = Clock::now() + milliseconds(200);
        return CaptureResult::Timeout;
    }
    rootMethod_ = frame->rootMethod;
    gameMethod_ = frame->gameMethod;
    nv12.swap(frame->nv12);
    if (client_) {
        RECT relative = frame->area;
        OffsetRect(&relative, -frame->root.left, -frame->root.top);
        client_->publishGameArea(relative);
    } else if (target_->gameLayer()) target_->publishGameArea(RECT{});
    if (target_->followsClients()) target_->publishClient(client_);
    if (menuOwner_) menuOwner_->publishMenu(menu_);
    return CaptureResult::Frame;
}
}
