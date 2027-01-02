#pragma once
#include "GuardProtocol.h"

namespace tv::apps::guard {
// SCM 运行状态与成功取得本会话的样本分离，运行中不等同于具备远程解锁能力。
enum class Availability { Missing, Stopped, Running, Unknown };
Availability query(DWORD session, Snapshot& sample);
HANDLE requestChange(HWND owner, bool install);
int setupFromResource(bool install);
}
