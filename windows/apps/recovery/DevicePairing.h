#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace tv::apps {
// 每个共享项独有的匿名映射。面板只写邀请，工作进程只写回复；跨进程不传指针、私钥或系统凭据。
struct DevicePort {
    enum class Kind : uint64_t { None, Pair, Check, Paired, Verified, Cancelled, Recovery, Recognized };
    struct Notice {
        Kind kind{};
        uint64_t generation{}, expires{};
        std::string nonce;
    };
    struct Reply {
        uint64_t generation{};
        std::string nonce, key, signature;
    };
    void send(const Notice& notice);
    Notice notice() const;
    void respond(const Reply& response);
    Reply reply() const;
private:
    static_assert(std::atomic_uint64_t::is_always_lock_free && std::atomic_char::is_always_lock_free);
    std::atomic_uint64_t sent_{}, received_{}, kind_{}, generation_{}, expires_{}, from_{};
    std::array<std::atomic_char, 64> nonce_{}, returned_{};
    std::array<std::atomic_char, 130> key_{};
    std::array<std::atomic_char, 128> signature_{};
};

// 机主公钥只留在本机面板，跟随本次检查、原登录和原共享工作进程。证明只用于核对同一手机页面，
// 不作为 Windows 登录凭据、系统输入许可或任意其他服务的访问令牌。
class DevicePairing final {
public:
    struct Context {
        uint64_t worker{}, generation{};
        uint32_t session{};
        int64_t logon{};
        bool interactive{};
        bool recoverable{}; // 明确的 Windows 锁屏或 RDP 断开，不含查询失败和注销。
        bool eligible() const { return worker && generation && session && session != UINT32_MAX && logon > 0 && interactive; }
    };
    enum class Phase { Idle, Pairing, Compare, Paired, Checking, Verified, Recovery };
    Phase phase() const { return phase_; }
    bool paired() const { return !trusted_.empty(); }
    const std::string& fingerprint() const { return fingerprint_; }
    bool pending() const { return phase_ == Phase::Pairing || phase_ == Phase::Checking || phase_ == Phase::Compare || phase_ == Phase::Recovery; }
    // 新邀请只能由本机在活动桌面发起。再次验证使用全新随机数，断开和设备接管均使旧确认失效。
    bool begin(DevicePort& port, Context context, uint64_t now);
    // 仅已在本机批准的同一登录实例可在无应用画面时复核。此时不设控制代次，也不允许登记新设备。
    bool beginRecovery(DevicePort& port, Context context, uint64_t now);
    void update(DevicePort& port, Context context, uint64_t now);
    bool approve(DevicePort& port, Context context, uint64_t now, std::string_view displayed);
    void cancel(DevicePort& port, bool forget);
    bool verified(Context context) const;
    uint64_t verifiedAt() const { return verifiedAt_; }
private:
    bool issue(DevicePort& port, Context context, uint64_t now, Phase phase, DevicePort::Kind kind);
    void finish(DevicePort& port, bool enrollment, uint64_t now);
    bool sameLogin(Context context) const;
    Phase phase_{Phase::Idle};
    Context bound_{};
    uint64_t expires_{}, verifiedAt_{};
    std::string challenge_, candidate_, trusted_, fingerprint_;
};
}
