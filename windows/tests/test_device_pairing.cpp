#include "../apps/recovery/DevicePairing.h"
#include <cstdio>

using namespace tv::apps;
using Phase = DevicePairing::Phase;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); return 1; } } while(0)

// 仅在管道中交换一次性测试公钥和签名。设备端由 Node 的 Web Crypto 驱动正式网页模块。
static DevicePort::Reply reply(const DevicePort::Notice& request) {
    std::printf("%s\n", request.nonce.c_str());
    std::fflush(stdout);
    char key[131]{}, signature[129]{};
    if (std::scanf("%130s %128s", key, signature) != 2) return {};
    return {request.generation, request.nonce, key, signature};
}

int main() {
    DevicePort channel;
    DevicePairing device;
    DevicePairing::Context context{12, 8, 7, 4100, true};
    auto locked = context;
    locked.interactive = false;
    CHECK(!device.begin(channel, locked, 1));
    CHECK(device.begin(channel, context, 10) && !device.begin(channel, context, 15));
    auto first = channel.notice();
    CHECK(first.kind == DevicePort::Kind::Pair && first.generation == 8 && first.nonce.size() == 64);
    const auto enrollment = reply(first);
    channel.respond(enrollment);
    device.update(channel, context, 20);
    CHECK(device.phase() == Phase::Compare && !device.paired() && !device.verified(context));
    const auto tag = device.fingerprint();
    std::printf("%s\n", tag.c_str());
    CHECK(!device.approve(channel, context, 23, "other"));
    CHECK(!device.approve(channel, locked, 25, tag));
    CHECK(device.approve(channel, context, 29, tag));
    CHECK(device.paired() && device.verified(context) && channel.notice().kind == DevicePort::Kind::Paired);
    CHECK(!device.approve(channel, context, 32, tag));
    device.update(channel, locked, 50);
    CHECK(device.paired() && !device.verified(context));
    CHECK(!device.beginRecovery(channel, locked, 60));
    locked.recoverable = true;
    CHECK(device.beginRecovery(channel, locked, 61));
    const auto presence = channel.notice();
    CHECK(presence.kind == DevicePort::Kind::Recovery && presence.generation == 0);
    channel.respond(reply(presence));
    device.update(channel, locked, 70);
    CHECK(channel.notice().kind == DevicePort::Kind::Recognized);
    CHECK(device.paired() && !device.verified(locked) && !device.verified(context));
    ++context.generation;
    CHECK(device.begin(channel, context, 100));
    auto second = channel.notice();
    CHECK(second.kind == DevicePort::Kind::Check && second.nonce != first.nonce);
    // 上一代的有效回复不能替代当前控制者。本轮必须重新签名，不依赖旧设备的退出通知。
    device.update(channel, context, 120);
    CHECK(device.phase() == Phase::Checking);
    auto proof = reply(second);
    channel.respond(proof);
    device.update(channel, context, 140);
    CHECK(device.verified(context) && channel.notice().kind == DevicePort::Kind::Verified);
    CHECK(device.begin(channel, context, 200));
    proof.nonce = channel.notice().nonce;
    channel.respond(proof);
    device.update(channel, context, 210);
    CHECK(!device.verified(context) && device.paired() && !device.pending());
    // 第二台客户端即使有合法自己的密钥也不能替代已批准设备。
    CHECK(device.begin(channel, context, 300));
    const auto stranger = reply(channel.notice());
    CHECK(stranger.key != enrollment.key);
    channel.respond(stranger);
    device.update(channel, context, 330);
    CHECK(device.phase() == Phase::Paired && !device.verified(context));
    CHECK(device.begin(channel, context, 400));
    device.update(channel, context, 60400);
    CHECK(!device.pending() && device.paired());
    CHECK(device.begin(channel, context, 60500));
    ++context.generation;
    device.update(channel, context, 60501);
    CHECK(!device.pending() && !device.verified(context));
    ++context.logon;
    device.update(channel, context, 60510);
    CHECK(!device.paired() && device.fingerprint().empty());
    CHECK(device.begin(channel, context, 60600));
    channel.respond({context.generation, channel.notice().nonce, std::string(130,'0'), std::string(128,'0')});
    device.update(channel, context, 60601);
    CHECK(!device.pending() && !device.paired());
    return 0;
}
