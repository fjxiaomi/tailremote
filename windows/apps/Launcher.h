#pragma once

#define IDD_SHARE 301
#define IDC_WINDOWS 1001
#define IDC_RESCAN 1002
#define IDC_ALIAS 1003
#define IDC_CODE 1004
#define IDC_ADD 1005
#define IDC_SHARES 1006
#define IDC_REMOVE 1007
#define IDC_ADDRESS 1008
#define IDC_PORT 1009
#define IDC_TOGGLE 1010
#define IDC_LINK 1011
#define IDC_COPYLINK 1012
#define IDC_NOTICE 1013
#define IDC_FINGERPRINT 1014
#define IDC_OPEN_ADMIN 1015

#ifndef RC_INVOKED
namespace tv::apps {
// 无参数入口：只在用户主动启动共享后才监听所选网络接口。
int showLauncher();
}
#endif
