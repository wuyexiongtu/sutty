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
    ok = Contains(help, L"复制连接新建标签/分屏", "help_duplicate") && ok;
    ok = Contains(help, L"凭据已清除时打开预填对话框重新输入", "help_duplicate_prefill") && ok;
    ok = Contains(help, L"最大化/还原窗格", "help_maximize") && ok;
    ok = Contains(help, L"拖动分屏分隔条可调整比例", "help_divider_drag") && ok;
    ok = Contains(help, L"最多 8 个标签", "help_tabs") && ok;
    ok = Contains(help, L"32 个存活会话", "help_sessions_limit") && ok;
    ok = Contains(help, L"Ctrl+Shift+D", "help_split_right") && ok;
    ok = Contains(help, L"Ctrl+Shift+E", "help_split_down") && ok;
    ok = Contains(help, L"Ctrl+Shift+W", "help_close_pane") && ok;
    ok = Contains(help, L"2 列 × 2 行", "help_grid_limit") && ok;
    ok = Contains(help, L"每个分屏窗格计一个会话", "help_pane_count") && ok;
    ok = Contains(help, L"\r\ntmux 兼容模式\r\n", "help_tmux_section") && ok;
    ok = Contains(help, L"会话 > tmux 兼容模式", "help_tmux_menu") && ok;
    ok = Contains(help, L"默认关闭、每窗格独立、不持久化",
                  "help_tmux_per_pane") && ok;
    ok = Contains(help, L"重连保留开关并重新探测",
                  "help_tmux_reconnect") && ok;
    ok = Contains(help, L"进入备用屏且开关关闭时只读自动探测一次",
                  "help_tmux_auto_detect") && ok;
    ok = Contains(help, L"不自动开启，也不改变键鼠/历史行为",
                  "help_tmux_auto_detect_no_auto_enable") && ok;
    ok = Contains(help, L"默认 tmux socket、唯一客户端、活动 pane 为受支持 shell",
                  "help_tmux_gate") && ok;
    ok = Contains(help, L"探针只读，失败或过期自动关闭",
                  "help_tmux_probe") && ok;
    ok = Contains(help, L"待命/探测中/已就绪/不可用",
                  "help_tmux_status") && ok;
    ok = Contains(help, L"历史筛选/空行 ↑ 召回", "help_tmux_assist") && ok;
    ok = Contains(help, L"探针当前目录优先", "help_tmux_cwd") && ok;
    ok = Contains(help, L"Ctrl+Shift+M", "help_tmux_shortcut") && ok;
    ok = Contains(help, L"mouse off 的单行/软折行命令行左键定位光标",
                  "help_tmux_mouse_off") && ok;
    ok = Contains(help, L"mouse on 时普通点击仍交给 tmux",
                  "help_tmux_mouse_on") && ok;
    ok = Contains(help, L"Ctrl+左键本地定位光标",
                  "help_tmux_ctrl_click") && ok;
    ok = Contains(help, L"Shift+左键开始备用屏本地选区",
                  "help_tmux_shift_select") && ok;
    ok = Contains(help, L"拖动选择当前备用屏可见文本",
                  "help_tmux_drag_select") && ok;
    ok = Contains(help, L"从当前帧复制",
                  "help_tmux_alt_copy") && ok;
    ok = Contains(help, L"不支持 -L/-S 自定义 socket、嵌套 tmux、copy-mode 搜索/滚动接入",
                  "help_tmux_excluded") && ok;
    ok = Contains(help, L"不修改 tmux 配置", "help_tmux_no_config") && ok;
    ok = Contains(help, L"备用屏滚轮转方向键", "help_alt_wheel_menu") && ok;
    ok = Contains(help, L"默认开启，不持久化", "help_alt_wheel_runtime") && ok;
    ok = Contains(help, L"每累计一个滚轮刻度发送 3 个无修饰 Up/Down 键",
                  "help_alt_wheel_keys") && ok;
    ok = Contains(help, L"Ctrl+滚轮始终调字号", "help_alt_wheel_ctrl") && ok;
    ok = Contains(help, L"tmux 兼容模式且 shell 门控就绪时抑制备用屏滚轮转键",
                  "help_alt_wheel_tmux") && ok;
    ok = Contains(help, L"DECSET 1007", "help_alt_wheel_1007") && ok;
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
    ok = Contains(help, L"→ 或鼠标左键单击候选行填入", "help_history_accept") && ok;
    ok = Contains(help, L"Tab 始终转发远端 Shell 原生补全并使当前行失效",
                  "help_history_tab") && ok;
    ok = Contains(help, L"Enter 始终提交当前行、不接受候选",
                  "help_history_enter") && ok;
    ok = Contains(help, L"自动显示命令建议", "help_suggest_auto") && ok;
    ok = Contains(help, L"Ctrl+Shift+Space", "help_suggest_manual") && ok;
    ok = Contains(help, L"同目标其他窗格（进程内共享，不落盘）",
                  "help_history_shared") && ok;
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