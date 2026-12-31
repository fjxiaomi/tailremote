#include "HostedCapture.h"
#include "MediaClock.h"
#include <algorithm>

namespace tv {
std::unique_ptr<HostedCapture> HostedCapture::create(const Display& source, ID3D11Device* device, std::string* err) {
    if (!source.target || !source.target->gameLayer() || !source.target->valid()) return {};
    auto result = std::make_unique<HostedCapture>();
    result->layer_ = GraphicsCapture::create(source.monitor, device, source.target->gameLayer(),
                                              false, false, err, nullptr, false, true);
    if (!result->layer_ || !source.target->valid()) return {};
    result->target_ = source.target;
    return result;
}

HostedCapture::~HostedCapture() {
    if (target_) target_->publishGameArea(std::nullopt);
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

CaptureResult HostedCapture::read(GraphicsCapture& main, ID3D11DeviceContext* context, unsigned timeout,
                                  SIZE& mainSize, uint64_t& timestamp, std::string* err) {
    if (!target_->valid()) return CaptureResult::Error;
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
    const bool present = target_->gameFrame(root, area);
    // 主界面静止时不等待主帧到达；将剩余等待时间留给正在刷新的游戏。
    const bool changed = readOne(main, background_, !background_ || !present ? timeout : 0, true);
    if (failed) return CaptureResult::Error;
    if (resized) return CaptureResult::Recreate;
    if (!background_) return CaptureResult::Timeout;
    bool gameChanged = false;
    if (present) {
        gameChanged = readOne(*layer_, game_, changed ? 0 : timeout, false);
        if (failed) return CaptureResult::Error;
        if (resized) return CaptureResult::Recreate;
    }
    if (!target_->valid()) return CaptureResult::Error;
    const bool show = present && target_->gameFrame(root, area);
    if (show) {
        OffsetRect(&area, -root.left, -root.top);
        if (!game_) {
            if (!waitingSince_) waitingSince_ = GetTickCount64();
            if (GetTickCount64() - waitingSince_ < 3000) return CaptureResult::Timeout;
            if (err) *err = "Hosted game frame timeout";
            return CaptureResult::Error;
        }
        D3D11_TEXTURE2D_DESC gameDesc{}, mainDesc{};
        game_->GetDesc(&gameDesc);
        background_->GetDesc(&mainDesc);
        if (area.left < 0 || area.top < 0 || area.right > LONG(mainDesc.Width) || area.bottom > LONG(mainDesc.Height) ||
            area.right-area.left != LONG(gameDesc.Width) || area.bottom-area.top != LONG(gameDesc.Height) ||
            gameDesc.Format != mainDesc.Format) {
            target_->publishGameArea(std::nullopt);
            return CaptureResult::Recreate;
        }
    } else {
        // 辅助窗口隐藏时清空旧帧；它再次出现时必须等到新帧才能接收输入。
        game_.Reset();
        area = {};
    }
    waitingSince_ = 0;
    if (composite_ && !changed && !gameChanged && EqualRect(&previous_, &area))
        return CaptureResult::Timeout;
    if (!copyFrame(context, background_.Get(), composite_, err)) return CaptureResult::Error;
    if (show) context->CopySubresourceRegion(composite_.Get(), 0, UINT(area.left), UINT(area.top), 0, game_.Get(), 0, nullptr);
    timestamp = changed || gameChanged ? std::max(main.captureTimeNs(), layer_->captureTimeNs()) : mediaNowNs();
    previous_ = area;
    return CaptureResult::Frame;
}
}
