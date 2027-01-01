#include "HostedCapture.h"
#include "WindowMenu.h"
#include "MediaClock.h"
#include <algorithm>

namespace tv {
std::unique_ptr<HostedCapture> HostedCapture::create(const Display& source, ID3D11Device* device, std::string* err) {
    if (!source.target || !source.target->valid()) return {};
    auto result = std::make_unique<HostedCapture>();
    result->target_ = source.target;
    result->monitor_ = source.monitor;
    // 尚未添加客户端的工作台也能上线。固定授权仍须在初始化时成功绑定指定游戏。
    if (!source.target->gameLayer()) return result;
    result->layer_ = GraphicsCapture::create(source.monitor, device, source.target->gameLayer(),
                                              false, false, err, nullptr, false, true);
    if (!result->layer_ || !source.target->valid()) return {};
    result->client_ = source.target;
    return result;
}

HostedCapture::~HostedCapture() {
    clearMenu();
    if (client_) client_->publishGameArea(std::nullopt);
    if (target_->followsClients()) target_->publishClient(nullptr);
}

void HostedCapture::publishLayout() {
    if (menuOwner_ && menuImage_ && menu_ && menu_->valid(*menuOwner_)) menuOwner_->publishMenu(menu_);
    // 新游戏未出首帧时，不能复用前一代同位置的映射。
    if (client_ && (!target_->followsClients() || !IsRectEmpty(&previous_))) client_->publishGameArea(previous_);
    // 在纯工作台画面完成转换之前保留已封闭的旧快照，防止迟到点击穿透到旧游戏下方。
    if (!client_ && target_->followsClients()) target_->publishClient(nullptr);
}

void HostedCapture::refreshGame(ID3D11Device* device) {
    RECT root{}, area{};
    if (!client_ || !client_->gameFrame(root, area)) return;
    auto next = GraphicsCapture::create(monitor_, device, client_->gameLayer(), false, false, nullptr, nullptr, false, true);
    if (next && client_->gameFrame(root, area)) layer_ = std::move(next);
}

void HostedCapture::dropClient(ULONGLONG retryDelay) {
    // 先封闭输入，再销毁旧帧池。强制下一帧从纯工作台纹理重新合成，即使主界面没有重绘。
    if (client_) client_->publishGameArea(std::nullopt);
    client_.reset();
    layer_.reset();
    game_.Reset();
    composite_.Reset();
    forceFrame_ = true;
    previous_ = {};
    waitingSince_ = 0;
    nextSearch_ = GetTickCount64() + retryDelay;
}

void HostedCapture::updateClient(ID3D11DeviceContext* context) {
    RECT root{}, area{};
    if (client_ && client_->gameFrame(root, area)) return;
    if (client_) dropClient(0);
    if (GetTickCount64() < nextSearch_) return;
    nextSearch_ = GetTickCount64() + 150;
    auto candidate = target_->withHostedGame();
    if (!candidate) return;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    auto capture = GraphicsCapture::create(monitor_, device.Get(), candidate->gameLayer(), false,
                                           false, nullptr, nullptr, false, true);
    // 创建帧池期间用户仍可切换或关闭客户端，必须重新检查身份、显示标记和位置。
    if (!capture || !candidate->gameFrame(root, area)) {
        nextSearch_ = GetTickCount64() + 500;
        return;
    }
    client_ = std::move(candidate);
    layer_ = std::move(capture);
    target_->publishClient(client_);
}

namespace {
// WGC 在回调结束后即可重用帧池纹理，必须在回调内将其复制到各自的缓存。
bool copyFrame(ID3D11DeviceContext* context, ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& dest,
               std::string* err) {
    if (!dest) {
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = desc.MiscFlags = 0;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (!setHrError(device->CreateTexture2D(&desc, nullptr, &dest), "Create hosted texture", err)) return false;
    }
    context->CopyResource(dest.Get(), source);
    return true;
}
}

// 先撤销点击映射再丢弃纹理。菜单窗口消失时不触发整条视频重启。
void HostedCapture::clearMenu() {
    if (menuOwner_) menuOwner_->publishMenu(nullptr);
    menuOwner_.reset();
    menu_.reset();
    menuImage_.Reset();
    menuCapture_.reset();
}

bool HostedCapture::readMenu(ID3D11DeviceContext* context) {
    auto scope = client_ ? client_ : target_;
    bool changed = false;
    if (menu_ && (scope != menuOwner_ || !menu_->valid(*scope))) {
        changed = menuImage_ != nullptr;
        clearMenu();
    }
    if (!menu_ && GetTickCount64() >= nextMenuSearch_) {
        nextMenuSearch_ = GetTickCount64() + 45;
        auto candidate = WindowMenu::find(*scope);
        if (!candidate) return changed;
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        auto pool = GraphicsCapture::create(monitor_, device.Get(), candidate->popup->handle(),
                                            false, false, nullptr, nullptr, false, true);
        if (!pool || !candidate->valid(*scope)) return changed;
        menu_ = std::move(candidate);
        menuOwner_ = scope;
        menuCapture_ = std::move(pool);
    }
    if (!menuCapture_) return changed;
    // 主画面和菜单可能以不同的帧率更新。菜单自身失败时只撤销这一层，禁止回退到屏幕截取。
    bool failed = false, mismatch = false;
    const bool fresh = menuCapture_->read(0, [&](ID3D11Texture2D* frame, auto size) {
        D3D11_TEXTURE2D_DESC src{}, dst{};
        frame->GetDesc(&src);
        background_->GetDesc(&dst);
        const auto& rect = menu_->actual;
        mismatch = size.Width != rect.right-rect.left || size.Height != rect.bottom-rect.top ||
            src.Width != UINT(size.Width) || src.Height != UINT(size.Height) || src.Format != dst.Format ||
            !copyFrame(context, frame, menuImage_, nullptr);
    }, &failed, nullptr);
    if (failed || mismatch || !menu_->valid(*scope)) {
        changed |= menuImage_ != nullptr;
        clearMenu();
        return changed;
    }
    return changed || fresh;
}

CaptureResult HostedCapture::read(GraphicsCapture& main, ID3D11DeviceContext* context, unsigned timeout,
                                  SIZE& mainSize, uint64_t& timestamp, std::string* err) {
    if (!target_->valid()) return CaptureResult::Error;
    const bool following = target_->followsClients();
    if (following) updateClient(context);
    bool failed = false, resized = false;
    auto readOne = [&](GraphicsCapture& capture, ComPtr<ID3D11Texture2D>& cached, unsigned wait, bool primary) {
        bool readError = false;
        bool changed = capture.read(wait, [&](ID3D11Texture2D* texture, auto size) {
            D3D11_TEXTURE2D_DESC desc{}, old{};
            texture->GetDesc(&desc);
            if (cached) cached->GetDesc(&old);
            if (primary) mainSize = {size.Width, size.Height};
            if (size.Width < 2 || size.Height < 2 || int(desc.Width) != size.Width || int(desc.Height) != size.Height ||
                (cached && (desc.Width != old.Width || desc.Height != old.Height || desc.Format != old.Format))) {
                resized = true;
                return;
            }
            if (!copyFrame(context, texture, cached, err)) failed = true;
        }, &readError, err);
        failed |= readError;
        return changed;
    };
    RECT root{}, area{};
    const bool present = client_ && client_->gameFrame(root, area);
    // 主界面静止时不等待主帧到达；将剩余等待时间留给正在刷新的游戏。
    const bool changed = readOne(main, background_, !background_ || !present ? timeout : 0, true);
    if (failed) return CaptureResult::Error;
    if (resized) return CaptureResult::Recreate;
    if (!background_) return CaptureResult::Timeout;
    bool gameChanged = false;
    if (present) {
        // 临时关闭、换号及调整大小只使这一代客户端失效，不能让工作台的编码线程退出。
        gameChanged = readOne(*layer_, game_, changed ? 0 : timeout, false);
        if (failed || resized) {
            if (!following) return failed ? CaptureResult::Error : CaptureResult::Recreate;
            dropClient(150);
            gameChanged = false;
            if (err) err->clear();
        }
    }
    if (!target_->valid()) return CaptureResult::Error;
    bool show = present && client_ && client_->gameFrame(root, area);
    if (following && client_ && !show) dropClient(0);
    if (show && !game_) {
        if (!waitingSince_) waitingSince_ = GetTickCount64();
        const bool expired = GetTickCount64() - waitingSince_ >= 3000;
        if (!following) {
            if (!expired) return CaptureResult::Timeout;
            if (err) *err = "Hosted game frame timeout";
            return CaptureResult::Error;
        }
        if (expired) dropClient(500);
        show = false;
    }
    if (show) {
        waitingSince_ = 0;
        OffsetRect(&area, -root.left, -root.top);
        D3D11_TEXTURE2D_DESC gameDesc{}, mainDesc{};
        game_->GetDesc(&gameDesc);
        background_->GetDesc(&mainDesc);
        if (area.left < 0 || area.top < 0 || area.right > LONG(mainDesc.Width) || area.bottom > LONG(mainDesc.Height) ||
            area.right-area.left != LONG(gameDesc.Width) || area.bottom-area.top != LONG(gameDesc.Height) ||
            gameDesc.Format != mainDesc.Format) {
            if (!following) {
                target_->publishGameArea(std::nullopt);
                return CaptureResult::Recreate;
            }
            dropClient(150);
            show = false;
        }
    }
    if (!show) {
        game_.Reset();
        gameChanged = false;
        area = {};
        if (!client_ || !present) waitingSince_ = 0;
    }
    const bool menuChanged = readMenu(context);
    if (!changed && !gameChanged && !menuChanged && EqualRect(&previous_, &area) && !forceFrame_)
        return CaptureResult::Timeout;
    forceFrame_ = false;
    // 没有附加层时直接转换主纹理；菜单关闭时使用从未叠加过的背景，不能留下一张旧菜单。
    if (show || menuImage_) {
        if (!copyFrame(context, background_.Get(), composite_, err)) return CaptureResult::Error;
        if (show) context->CopySubresourceRegion(composite_.Get(), 0, UINT(area.left), UINT(area.top), 0, game_.Get(), 0, nullptr);
        if (menuImage_) {
            const RECT rect = menu_->shown;
            D3D11_TEXTURE2D_DESC desc{};
            composite_->GetDesc(&desc);
            if (rect.left < 0 || rect.top < 0 || rect.right > LONG(desc.Width) || rect.bottom > LONG(desc.Height)) {
                clearMenu();
            } else {
                D3D11_BOX box{0, 0, 0, UINT(rect.right-rect.left), UINT(rect.bottom-rect.top), 1};
                context->CopySubresourceRegion(composite_.Get(), 0, UINT(rect.left), UINT(rect.top), 0, menuImage_.Get(), 0, &box);
            }
        }
    } else composite_.Reset();
    timestamp = menuChanged || (!changed && !gameChanged) ? mediaNowNs() :
        std::max(main.captureTimeNs(), show ? layer_->captureTimeNs() : uint64_t{});
    previous_ = area;
    return CaptureResult::Frame;
}
}
