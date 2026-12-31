#pragma once
#include <cstdint>
#include "Json.h"
#include <string>
#include <string_view>
#include <vector>

namespace tv {

struct DirectConfig {
    static constexpr uint16_t kDefaultPort = 7444;
    bool enabled = false;
    uint16_t port = kDefaultPort;
    // 随机模式下 token 也是短码；自定义模式下仅用作分享凭据和派生盐，不用作会话 Cookie。
    std::string token, deviceId, hostKey;
    // 仅持久化授权码的校验值，不传给客户端。
    std::string customCodeHash;
};

struct DirectInterface {
    std::string name;
    std::string address;
    std::string label;
};

bool isValidDirectPort(int port);
std::string generateDirectToken(std::string* err = nullptr);
bool isValidDirectCode(std::string_view code);
bool setCustomDirectCode(DirectConfig& cfg, std::string_view code);
bool directCodeMatches(std::string_view candidate, const DirectConfig& cfg);
bool isShortDirectToken(std::string_view token);
std::string normalizeShortDirectCandidate(std::string_view candidate);
bool directTokenMatches(std::string_view candidate, std::string_view expected);
bool constantTimeEqual(std::string_view a, std::string_view b);

DirectConfig parseDirectConfig(JsonVal root, bool tailscaleInstalled);
DirectConfig loadDirectConfig();
void writeDirectConfig(MutJsonVal root, const DirectConfig& cfg);
bool saveDirectConfig(const DirectConfig& cfg, std::string* err = nullptr);

bool isExcludedDirectIPv4(std::string_view ip);
bool isLinkLocalDirectIPv4(std::string_view ip);
int directInterfaceRank(const DirectInterface& item, uint32_t ifType, bool isHardware, bool hasGateway);

std::vector<DirectInterface> listDirectInterfaces();
std::string resolveDirectHostIP(const std::string& hostHeader, const std::string& clientIP);
std::string resolveDirectHostIP(const std::string& hostHeader,
                                const std::string& clientIP,
                                const std::vector<DirectInterface>& active,
                                const std::vector<DirectInterface>& linkLocal);
std::string directBaseURL(const std::string& ip, uint16_t port);
std::string directShareURL(const std::string& ip, const DirectConfig& cfg);
std::string directQRURL(const std::string& ip, const DirectConfig& cfg);
void writeDirectStatus(MutJsonVal out, const DirectConfig& cfg, const std::string& error, bool includeToken);
MutJsonDoc directStatusDoc(const DirectConfig& cfg, const std::string& error, bool includeToken);

} // namespace tv
