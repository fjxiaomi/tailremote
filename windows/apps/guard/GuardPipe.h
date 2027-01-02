#pragma once
#include "GuardProtocol.h"

namespace tv::apps::guard {
// 服务和非特权测试夹具使用同一条只出不进的通道；客户端身份由内核给出，不读取客户端参数。
using Lookup = Snapshot (*)(DWORD session);
HANDLE openPublisher(const wchar_t* endpoint);
DWORD publishUntilStopped(HANDLE pipe, HANDLE stop, Lookup lookup);
}
