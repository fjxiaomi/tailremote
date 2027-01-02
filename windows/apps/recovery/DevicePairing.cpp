#include "DevicePairing.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cstring>

namespace tv::apps {
namespace {
template<size_t N> void writeText(std::array<std::atomic_char, N>& dest, std::string_view text) {
    for (size_t i = 0; i < N; ++i) dest[i] = text.size() == N ? text[i] : 0;
}
template<size_t N> std::string readText(const std::array<std::atomic_char, N>& source) {
    std::string text(N, '\0');
    for (size_t i = 0; i < N; ++i) text[i] = source[i];
    return text;
}
std::string hex(const UCHAR* bytes, size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(2 * count);
    for (size_t i = 0; i < count; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}
// 仅允许约定的固定长度小写十六进制编码，拒绝截断、前后缀及嵌入的空字符。
template<size_t N> bool decode(std::string_view text, UCHAR (&out)[N]) {
    if (text.size() != 2*N) return false;
    auto digit = [](char v) { return v >= '0' && v <= '9' ? v-'0' : v >= 'a' && v <= 'f' ? v-'a'+10 : -1; };
    for (size_t i = 0; i < N; ++i) {
        const int a = digit(text[2*i]), b = digit(text[2*i+1]);
        if (a < 0 || b < 0) return false;
        out[i] = static_cast<UCHAR>((a << 4) | b);
    }
    return true;
}

// 浏览器 Web Crypto 的 P-256 原始公钥和签名直接交给系统 CNG 校验；配对和复核使用不同用途前缀。
std::string checkSignature(const DevicePort::Reply& reply, DevicePairing::Phase purpose) {
    UCHAR raw[65]{}, signature[64]{}, digest[32]{};
    if (!decode(reply.key, raw) || raw[0] != 4 || !decode(reply.signature, signature)) return {};
    const char* prefix = purpose == DevicePairing::Phase::Pairing ? "TailRemote Apps pair v1:" :
                         purpose == DevicePairing::Phase::Recovery ? "TailRemote Apps presence v1:" : "TailRemote Apps check v1:";
    std::string message = prefix + reply.nonce;
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(message.data()),
                   static_cast<ULONG>(message.size()), digest, sizeof(digest)) < 0) return {};
    struct PublicBlob { BCRYPT_ECCKEY_BLOB header; UCHAR coordinates[64]; } blob{{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
    std::memcpy(blob.coordinates, raw+1, sizeof(blob.coordinates));
    BCRYPT_KEY_HANDLE handle{};
    if (BCryptImportKeyPair(BCRYPT_ECDSA_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPUBLIC_BLOB, &handle,
                            reinterpret_cast<PUCHAR>(&blob), sizeof(blob), 0) < 0) return {};
    const auto status = BCryptVerifySignature(handle, nullptr, digest, sizeof(digest), signature, sizeof(signature), 0);
    BCryptDestroyKey(handle);
    if (status < 0 || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, raw, sizeof(raw), digest, sizeof(digest)) < 0) return {};
    // 短指纹只供两台设备人工比对；后续校验必须比较完整公钥并验证本次签名。
    const auto tag = hex(digest, 6);
    return tag.substr(0,4) + " " + tag.substr(4,4) + " " + tag.substr(8,4);
}
}

void DevicePort::send(const Notice& notice) {
    ++sent_;
    kind_ = static_cast<uint64_t>(notice.kind);
    generation_ = notice.generation;
    expires_ = notice.expires;
    writeText(nonce_, notice.nonce);
    ++sent_;
}
DevicePort::Notice DevicePort::notice() const {
    const auto version = sent_.load();
    if (!version || (version & 1)) return {};
    Notice n{static_cast<Kind>(kind_.load()), generation_.load(), expires_.load(), readText(nonce_)};
    return version == sent_.load() ? n : Notice{};
}
void DevicePort::respond(const Reply& response) {
    ++received_;
    from_ = response.generation;
    writeText(returned_, response.nonce);
    writeText(key_, response.key);
    writeText(signature_, response.signature);
    ++received_;
}
DevicePort::Reply DevicePort::reply() const {
    const auto version = received_.load();
    if (!version || (version & 1)) return {};
    Reply r{from_.load(), readText(returned_), readText(key_), readText(signature_)};
    return version == received_.load() ? r : Reply{};
}

bool DevicePairing::sameLogin(Context c) const {
    return c.worker == bound_.worker && c.session == bound_.session && c.logon == bound_.logon;
}

bool DevicePairing::begin(DevicePort& port, Context context, uint64_t now) {
    if (pending() || !context.eligible() || (paired() && !sameLogin(context))) return false;
    return issue(port, context, now, paired() ? Phase::Checking : Phase::Pairing,
                 paired() ? DevicePort::Kind::Check : DevicePort::Kind::Pair);
}

bool DevicePairing::beginRecovery(DevicePort& port, Context context, uint64_t now) {
    if (!paired() || pending() || !sameLogin(context) || context.interactive || !context.recoverable) return false;
    context.generation = 0;
    return issue(port, context, now, Phase::Recovery, DevicePort::Kind::Recovery);
}

bool DevicePairing::issue(DevicePort& port, Context context, uint64_t now, Phase phase, DevicePort::Kind kind) {
    UCHAR bytes[32]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
    bound_ = context;
    challenge_ = hex(bytes, sizeof(bytes));
    verifiedAt_ = 0;
    expires_ = now + 60000;
    phase_ = phase;
    port.send({kind, context.generation, expires_, challenge_});
    return true;
}

void DevicePairing::update(DevicePort& port, Context c, uint64_t now) {
    if (phase_ == Phase::Idle) return;
    if (!sameLogin(c)) {
        // WTS 短暂不可读时撤销当前证明，不把未知的会话当成新的可授权对象。
        cancel(port, c.worker != bound_.worker || (c.session && c.session != bound_.session) ||
                     (c.logon > 0 && c.logon != bound_.logon));
        return;
    }
    const bool recovery = phase_ == Phase::Recovery;
    const bool eligible = recovery ? c.recoverable && !c.interactive : c.eligible() && c.generation == bound_.generation;
    if (!eligible || (pending() && now >= expires_)) {
        if (phase_ != Phase::Paired) cancel(port, false);
        return;
    }
    if (phase_ != Phase::Pairing && phase_ != Phase::Checking && !recovery) return;
    const auto response = port.reply();
    if (response.nonce != challenge_ || response.generation != bound_.generation) return;
    const auto tag = checkSignature(response, phase_);
    if (tag.empty() || (paired() && response.key != trusted_)) { cancel(port, false); return; }
    if (recovery) {
        // 这次核验不启动任何桌面操作。回到应用后仍要重新绑定实际控制连接并再核验。
        port.send({DevicePort::Kind::Recognized, 0, now + 5000, challenge_});
        challenge_.clear();
        phase_ = Phase::Paired;
        return;
    }
    if (paired()) { finish(port, false, now); return; }
    candidate_ = response.key;
    fingerprint_ = tag;
    phase_ = Phase::Compare;
}

bool DevicePairing::approve(DevicePort& port, Context c, uint64_t now, std::string_view displayed) {
    if (phase_ != Phase::Compare || !c.eligible() || !sameLogin(c) || c.generation != bound_.generation ||
        now >= expires_ || displayed.empty() || displayed != fingerprint_) return false;
    trusted_ = candidate_;
    finish(port, true, now);
    return true;
}
void DevicePairing::finish(DevicePort& port, bool enrollment, uint64_t now) {
    phase_ = Phase::Verified;
    verifiedAt_ = now;
    port.send({enrollment ? DevicePort::Kind::Paired : DevicePort::Kind::Verified, bound_.generation, now+5000, challenge_});
    challenge_.clear();
    candidate_.clear();
}
void DevicePairing::cancel(DevicePort& port, bool forget) {
    if (!challenge_.empty()) port.send({DevicePort::Kind::Cancelled, bound_.generation, UINT64_MAX, challenge_});
    else port.send({});
    if (forget) trusted_.clear();
    if (!paired()) fingerprint_.clear();
    candidate_.clear();
    challenge_.clear();
    verifiedAt_ = 0;
    phase_ = paired() ? Phase::Paired : Phase::Idle;
}
bool DevicePairing::verified(Context c) const {
    return phase_ == Phase::Verified && paired() && c.eligible() && sameLogin(c) && c.generation == bound_.generation;
}
}
