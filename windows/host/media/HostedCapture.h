#pragma once
#include "GraphicsCapture.h"

namespace tv {
// 共享窗口、可选游戏、临时菜单按从下至上的顺序合成。各自的 WGC 帧池共用一个 D3D 设备，
// 不读取显示器像素；菜单出现、更新或关闭时不依赖主窗口重绘。
class HostedCapture {
public:
    static std::unique_ptr<HostedCapture> create(const Display& source, ID3D11Device* device, std::string* err);
    ~HostedCapture();
    CaptureResult read(GraphicsCapture& main, ID3D11DeviceContext* context, unsigned timeout,
                       SIZE& mainSize, uint64_t& timestamp, std::string* err);
    // 完成颜色转换后再允许输入命中本帧，尺寸不匹配或转换失败时不更新。
    void publishLayout();
    // 原地刷新同一客户端的帧池，避免把浏览器手动刷新当作切换客户端。
    void refreshGame(ID3D11Device* device);
    bool hostsGames() const { return target_->hostsGames(); }
    ID3D11Texture2D* texture() const { return composite_ ? composite_.Get() : background_.Get(); }
private:
    // 仅采集线程可以替换游戏帧池；主窗口及 WebRTC 会话不随客户端生命周期重建。
    void updateClient(ID3D11DeviceContext* context);
    void dropClient(ULONGLONG retryDelay);
    std::shared_ptr<WindowTarget> target_, client_;
    HMONITOR monitor_{};
    ULONGLONG nextSearch_ = 0; // 无游戏时限制窗口枚举频率，打开客户端后自动恢复。
    std::unique_ptr<GraphicsCapture> layer_;
    // 菜单和发布的命中区域同属于一个工作台客户端，不能跨客户端沿用。
    std::shared_ptr<WindowTarget> menuOwner_;
    std::shared_ptr<WindowMenu> menu_;
    std::unique_ptr<GraphicsCapture> menuCapture_;
    ComPtr<ID3D11Texture2D> menuImage_;
    ULONGLONG nextMenuSearch_ = 0;
    bool readMenu(ID3D11DeviceContext* context);
    void clearMenu();
    // 必须保留未叠加游戏的原始工作台纹理，以便移动或隐藏时恢复旧区域。
    ComPtr<ID3D11Texture2D> background_, game_, composite_;
    RECT previous_{};
    bool forceFrame_ = false; // 切换或撤销游戏后必须发布纯背景，即使主窗口完全静止。
    ULONGLONG waitingSince_ = 0;
};
}
