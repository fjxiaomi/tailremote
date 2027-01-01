#pragma once
#include "GraphicsCapture.h"

namespace tv {
// 双窗口采集仅在本机确认托管游戏时创建。两个独立 WGC 帧池共用同一个 D3D 设备，
// 在编码之前合成，无需读取显示器像素，也不依赖两个窗口同时刷新。
class HostedCapture {
public:
    static std::unique_ptr<HostedCapture> create(const Display& source, ID3D11Device* device, std::string* err);
    ~HostedCapture();
    CaptureResult read(GraphicsCapture& main, ID3D11DeviceContext* context, unsigned timeout,
                       SIZE& mainSize, uint64_t& timestamp, std::string* err);
    // 完成颜色转换后再允许输入命中本帧，尺寸不匹配或转换失败时不更新。
    void publishLayout();
    // 原地刷新同一客户端的帧池，避免把浏览器手动刷新当作切换客户端。
    void refreshFollowing(ID3D11Device* device);
    ID3D11Texture2D* texture() const { return composite_.Get(); }
private:
    // 仅采集线程可以替换游戏帧池；主窗口及 WebRTC 会话不随客户端生命周期重建。
    void updateClient(ID3D11DeviceContext* context);
    void dropClient(ULONGLONG retryDelay);
    std::shared_ptr<WindowTarget> target_, client_;
    HMONITOR monitor_{};
    ULONGLONG nextSearch_ = 0; // 无游戏时限制窗口枚举频率，打开客户端后自动恢复。
    std::unique_ptr<GraphicsCapture> layer_;
    // 必须保留未叠加游戏的原始工作台纹理，以便移动或隐藏时恢复旧区域。
    ComPtr<ID3D11Texture2D> background_, game_, composite_;
    RECT previous_{};
    ULONGLONG waitingSince_ = 0;
};
}
