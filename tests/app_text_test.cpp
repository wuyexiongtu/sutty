#include "app_text.h"

#include "sutty/version.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

bool Contains(const std::wstring& text, const wchar_t* needle,
              const char* label) {
    if (text.find(needle) != std::wstring::npos) {
        return true;
    }
    std::printf("FAIL %s: missing '%ls'\n", label, needle);
    return false;
}

bool Rejects(const std::wstring& text, const wchar_t* needle,
             const char* label) {
    if (text.find(needle) == std::wstring::npos) {
        return true;
    }
    std::printf("FAIL %s: unexpected '%ls'\n", label, needle);
    return false;
}

std::wstring WidenAscii(const char* text) {
    std::wstring wide;
    for (const char* cursor = text; cursor != nullptr && *cursor != '\0';
         ++cursor) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*cursor)));
    }
    return wide;
}

std::size_t CountLines(const std::wstring& text) {
    std::size_t lines = 1;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == L'\n') {
            ++lines;
        }
    }
    return lines;
}

}  // namespace

int main() {
    bool ok = true;

    const std::wstring body = sutty::BuildAboutBody();
    ok = Contains(body, sutty::kAboutProductLine, "body_product") && ok;
    const std::wstring version = WidenAscii(sutty::kVersion);
    ok = Contains(body, version.c_str(), "body_version") && ok;
    ok = Contains(body, L"(x64)", "body_arch") && ok;
    ok = Contains(body, sutty::kAboutWin7Notice, "body_win7") && ok;
    ok = Contains(body, sutty::kAboutUnsignedNotice, "body_unsigned") && ok;
    ok = Contains(body, sutty::kAboutNoStateNotice, "body_nostate") && ok;

    sutty::OsVersionInfo win7;
    win7.major = 6;
    win7.minor = 1;
    win7.build = 7601;
    win7.service_pack1 = true;
    win7.known = true;
    const std::wstring summary = sutty::BuildAboutSummaryText(win7, 120);

    ok = Contains(summary, L"sutty ", "summary_product") && ok;
    ok = Contains(summary, version.c_str(), "summary_version") && ok;
    ok = Contains(summary, L"(x64)", "summary_arch") && ok;
    ok = Contains(summary, L"OS: Windows 7 Service Pack 1 (6.1.7601)",
                  "summary_os") && ok;
    ok = Contains(summary, L"DPI: 120", "summary_dpi") && ok;
    ok = Contains(summary, L"签名: 未签名", "summary_signature") && ok;
    ok = summary.size() <= 256 ? true : false;

    std::size_t line_count = 0;
    std::size_t cursor = 0;
    while (cursor <= summary.size()) {
        const std::size_t next = summary.find(L'\n', cursor);
        if (next == std::wstring::npos) {
            ++line_count;
            break;
        }
        ++line_count;
        cursor = next + 1;
    }
    if (line_count != 4) {
        std::printf("FAIL summary_lines: expected 4, got %zu\n", line_count);
        ok = false;
    }

    // The copy payload must never leak session or machine specifics.
    ok = Rejects(summary, L"@", "summary_no_user") && ok;
    ok = Rejects(summary, L"C:\\", "summary_no_path") && ok;
    ok = Rejects(summary, L"host", "summary_no_host") && ok;
    ok = Rejects(summary, L"session", "summary_no_session") && ok;

    sutty::OsVersionInfo unknown;
    const std::wstring fallback = sutty::BuildAboutSummaryText(unknown, 96);
    ok = Contains(fallback, L"OS: Windows (版本未知)", "summary_unknown_os") && ok;
    ok = Contains(fallback, L"DPI: 96", "summary_unknown_dpi") && ok;

    const std::wstring help = sutty::BuildHelpBody();
    ok = Contains(help, L"会话", "help_sessions") && ok;
    ok = Contains(help, L"新建会话 Ctrl+Shift+N", "help_new") && ok;
    ok = Contains(help, L"最多 8 个标签", "help_tabs") && ok;
    ok = Contains(help, L"32 个存活会话", "help_sessions_limit") && ok;
    ok = Contains(help, L"Ctrl+Shift+D", "help_split_right") && ok;
    ok = Contains(help, L"Ctrl+Shift+E", "help_split_down") && ok;
    ok = Contains(help, L"Ctrl+Shift+W", "help_close_pane") && ok;
    ok = Contains(help, L"2 列 × 2 行", "help_grid_limit") && ok;
    ok = Contains(help, L"每个分屏窗格计一个会话", "help_pane_count") && ok;
    ok = Contains(help, L"连接链（连接对话框）", "help_chain_section") && ok;
    ok = Contains(help, L"目标固定为链尾", "help_chain_tail") && ok;
    ok = Contains(help, L"最多 4 个 SSH 跳板、4 个代理、8 个链路节点",
                  "help_chain_limits") && ok;
    ok = Contains(help, L"代理1→代理2→目标", "help_chain_proxy_chain") && ok;
    ok = Contains(help, L"跳板1→跳板2→目标", "help_chain_jump_chain") && ok;
    ok = Contains(help, L"代理→跳板→代理→目标", "help_chain_mixed") && ok;
    ok = Contains(help, L"challenge-first Basic", "help_proxy_http") && ok;
    ok = Contains(help, L"SOCKS5", "help_proxy_socks5") && ok;
    ok = Contains(help, L"不支持 SOCKS4、Telnet、Local/ProxyCommand",
                  "help_proxy_excluded") && ok;
    ok = Contains(help, L"每个跳板和目标分别确认主机密钥",
                  "help_chain_hostkey") && ok;
    ok = Contains(help, L"jump i/n、proxy j/m", "help_chain_error_location") &&
         ok;
    ok = Contains(help, L"连接链不写入文件或注册表", "help_chain_no_persist") &&
         ok;
    ok = Contains(help, L"Ctrl+Shift+C", "help_copy") && ok;
    ok = Contains(help, L"Alt+左键拖动按矩形块选择", "help_block_select") && ok;
    ok = Contains(help, L"Ctrl+Shift+V", "help_paste") && ok;
    ok = Contains(help, L"历史筛选框", "help_history_popup") && ok;
    ok = Contains(help, L"空行按 ↑", "help_history_empty_recall") && ok;
    ok = Contains(help, L"整条历史", "help_history_direct_recall") && ok;
    ok = Contains(help, L"bash/zsh/fish", "help_history_shells") && ok;
    ok = Contains(help, L"Tab 填入但不回车", "help_history_tab") && ok;
    ok = Contains(help, L"cd 路径", "help_cd_prediction") && ok;
    ok = Contains(help, L"命令建议", "help_cd_header") && ok;
    ok = Contains(help, L"目录候选", "help_cd_candidates") && ok;
    ok = Contains(help, L"pushd 仅列目录", "help_path_pushd") && ok;
    ok = Contains(help, L"同时列出文件和目录", "help_path_readonly") && ok;
    ok = Contains(help, L"其他匹配历史命令", "help_cd_history_group") && ok;
    ok = Contains(help, L"自动加单引号", "help_cd_quote") && ok;
    ok = Contains(help, L"./ 前缀", "help_cd_dash_prefix") && ok;
    ok = Contains(help, L"退回历史筛选", "help_cd_fallback") && ok;
    ok = Contains(help, L"不显示行内灰字", "help_cd_no_inline") && ok;
    ok = Contains(help, L"Ctrl++", "help_font") && ok;
    ok = Contains(help, L"结束支持", "help_win7") && ok;
    ok = Contains(help, L"未签名", "help_unsigned") && ok;
    ok = Contains(help, L"known_hosts", "help_nostate") && ok;

    if (!ok) {
        return 1;
    }
    std::printf("about_text=ok version=%s lines=%zu\n", sutty::kVersion,
                CountLines(summary));
    return 0;
}