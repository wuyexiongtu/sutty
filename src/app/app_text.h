#pragma once

#include <string>

namespace sutty {

// P4-04: all user-visible product copy for the About and Help surfaces lives
// here so the dialogs and the tests assert against one source.
constexpr wchar_t kAboutDialogTitle[] = L"关于 sutty";
constexpr wchar_t kAboutProductLine[] = L"sutty SSH 终端";
constexpr wchar_t kAboutWin7Notice[] =
    L"Windows 7 已于 2020 年 1 月结束支持；本构建仅提供兼容，不再有安全更新。";
constexpr wchar_t kAboutUnsignedNotice[] =
    L"此构建未签名，Windows SmartScreen 或杀毒软件可能告警。";
constexpr wchar_t kAboutNoStateNotice[] =
    L"sutty 不写配置、注册表或 known_hosts；退出后会话与主机密钥信任决定都会清空。";
constexpr wchar_t kAboutCopyButton[] = L"复制信息";
constexpr wchar_t kHelpDialogTitle[] = L"帮助 - sutty";

struct OsVersionInfo {
    unsigned major = 0;
    unsigned minor = 0;
    unsigned build = 0;
    bool service_pack1 = false;
    bool known = false;
};

// Real kernel version: RtlGetVersion bypasses the compatibility shim that makes
// GetVersionEx report 6.2 on a manifested Windows 10.
OsVersionInfo QueryOsVersion();

// "sutty SSH 终端\r\n版本 0.1.2 (x64)\r\n\r\n<notices>"
std::wstring BuildAboutBody();

// Four fixed lines. Callers pass the dialog DPI; the OS block is injectable so
// the test does not depend on the host Windows version.
std::wstring BuildAboutSummaryText(const OsVersionInfo& os, int dpi);

// Four sections: sessions, editing, view, limits. Plain text, no links.
std::wstring BuildHelpBody();

}  // namespace sutty