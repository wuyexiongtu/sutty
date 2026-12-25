#include "app_text.h"

#include "sutty/version.h"

#include <windows.h>

#include <cstring>
#include <cwchar>

namespace sutty {
namespace {

std::wstring WidenAscii(const char* text) {
    std::wstring wide;
    if (text == nullptr) {
        return wide;
    }
    wide.reserve(std::strlen(text));
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*cursor)));
    }
    return wide;
}

std::wstring ArchitectureLabel() {
    return sizeof(void*) == 8 ? L"x64" : L"x86";
}

std::wstring OsProductName(unsigned major, unsigned minor) {
    if (major == 6 && minor == 1) {
        return L"Windows 7";
    }
    if (major == 6 && minor == 2) {
        return L"Windows 8";
    }
    if (major == 6 && minor == 3) {
        return L"Windows 8.1";
    }
    if (major == 10) {
        return L"Windows 10/11";
    }
    return L"Windows";
}

}  // namespace

OsVersionInfo QueryOsVersion() {
    OsVersionInfo info;
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);

    OSVERSIONINFOW block{};
    block.dwOSVersionInfoSize = sizeof(block);

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionFn rtl_get_version = nullptr;
    if (ntdll != nullptr) {
        rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
            GetProcAddress(ntdll, "RtlGetVersion"));
    }

    if (rtl_get_version != nullptr &&
        rtl_get_version(&block) == 0) {
        info.known = true;
    }
    // RtlGetVersion exists on every supported Windows (XP and later). If the
    // lookup ever fails the summary degrades to "版本未知" instead of trusting
    // GetVersionEx, which lies under the compatibility manifest.

    info.major = block.dwMajorVersion;
    info.minor = block.dwMinorVersion;
    info.build = block.dwBuildNumber;
    info.service_pack1 =
        std::wcsstr(block.szCSDVersion, L"Service Pack 1") != nullptr;
    return info;
}

std::wstring BuildAboutBody() {
    std::wstring text = kAboutProductLine;
    text += L"\r\n版本 ";
    text += WidenAscii(kVersion);
    text += L" (";
    text += ArchitectureLabel();
    text += L")\r\n\r\n";
    text += kAboutWin7Notice;
    text += L"\r\n\r\n";
    text += kAboutUnsignedNotice;
    text += L"\r\n\r\n";
    text += kAboutNoStateNotice;
    return text;
}

std::wstring BuildAboutSummaryText(const OsVersionInfo& os, int dpi) {
    std::wstring text = L"sutty ";
    text += WidenAscii(kVersion);
    text += L" (";
    text += ArchitectureLabel();
    text += L")\r\nOS: ";
    if (!os.known) {
        text += L"Windows (版本未知)";
    } else {
        text += OsProductName(os.major, os.minor);
        if (os.service_pack1) {
            text += L" Service Pack 1";
        }
        text += L" (";
        text += std::to_wstring(os.major);
        text += L".";
        text += std::to_wstring(os.minor);
        text += L".";
        text += std::to_wstring(os.build);
        text += L")";
    }
    text += L"\r\nDPI: ";
    text += std::to_wstring(dpi);
    text += L"\r\n签名: 未签名";
    return text;
}

std::wstring BuildHelpBody() {
    return L"会话\r\n"
           L"  新建会话 Ctrl+Shift+N；“会话”菜单提供重新连接、断开连接与复制连接新建标签/分屏（不分配快捷键）。\r\n"
           L"  复制连接复用当前进程内仍保留的连接配置与凭据；凭据已清除时打开预填对话框重新输入。\r\n"
           L"  向右分屏 Ctrl+Shift+D；向下分屏 Ctrl+Shift+E；关闭窗格 Ctrl+Shift+W；tmux 兼容模式 Ctrl+Shift+M；“会话 > 最大化/还原窗格”仅菜单入口。\r\n"
           L"  拖动分屏分隔条可调整比例，受最小窗格尺寸限制；最大化时仅显示焦点窗格，隐藏窗格会话继续后台运行。\r\n"
           L"  分屏先弹出连接对话框，连接成功才创建窗格；每个标签最多 4 屏（2 列 × 2 行）。\r\n"
           L"  最多 8 个标签、32 个存活会话（每个分屏窗格计一个会话），满额后对应入口禁用。\r\n"
           L"  窗格内正常 exit/注销自动关闭对应窗格；最后一个可见标签关闭后程序退出，异常断线保留只读窗格。\r\n"
           L"\r\n"
           L"tmux 兼容模式\r\n"
           L"  默认关闭、每窗格独立、不持久化；焦点窗格运行中用“会话 > tmux 兼容模式”开关（Ctrl+Shift+M），重连保留开关并重新探测。\r\n"
           L"  进入备用屏且开关关闭时只读自动探测一次；检测到 tmux 仅在状态栏提示可开启，不自动开启，也不改变键鼠/历史行为。\r\n"
           L"  仅在默认 tmux socket、唯一客户端、活动 pane 为受支持 shell、未处于 copy-mode 且 pane 未退出时生效；探针只读，失败或过期自动关闭；状态栏显示 待命/探测中/已就绪/不可用。\r\n"
           L"  就绪时启用历史筛选/空行 ↑ 召回、cd 与文件路径候选（探针当前目录优先），并可在 mouse off 的单行/软折行命令行左键定位光标。\r\n"
           L"  mouse on 时普通点击仍交给 tmux，Ctrl+左键本地定位光标，Shift+左键开始备用屏本地选区；mouse off 时左键短按定位、拖动选择当前备用屏可见文本，Ctrl+左键只定位不选择。\r\n"
           L"  备用屏选区仅覆盖当前可见行并可从当前帧复制（不进入滚动历史、无边缘自动滚动、不新增 Alt 块选）；新备用屏帧、离开备用屏、调整大小、切换/关闭窗格或打开搜索/候选弹窗时清空。\r\n"
           L"  从 TUI 返回 shell 且命令行未知时状态栏提示按 Enter 或 Ctrl+C 重置；不支持 -L/-S 自定义 socket、嵌套 tmux、copy-mode 搜索/滚动接入；不修改 tmux 配置。\r\n"
           L"\r\n"
           L"连接链（连接对话框）\r\n"
           L"  目标固定为链尾；在“连接链”列表按本机 → 目标顺序添加代理/跳板，可上移、下移或删除节点。\r\n"
           L"  最多 4 个 SSH 跳板、4 个代理、8 个链路节点；达到上限后对应添加按钮禁用并显示原因。\r\n"
           L"  支持代理1→代理2→目标、跳板1→跳板2→目标、代理→跳板→代理→目标等任意线性组合；每个跳板有独立地址、认证与可选入口代理。\r\n"
           L"  代理仅支持 HTTP CONNECT（challenge-first Basic）与 SOCKS5（无认证或用户名/密码）；不支持 SOCKS4、Telnet、Local/ProxyCommand。\r\n"
           L"  每个跳板和目标分别确认主机密钥；任一节点失败即停止后续拨号，错误按 jump i/n、proxy j/m 或 target 标明位置。\r\n"
           L"  取消、校验失败、关闭对话框或退出时清除全部链路与代理凭据；连接链不写入文件或注册表。\r\n"
           L"\r\n"
           L"编辑\r\n"
           L"  复制 Ctrl+Shift+C；粘贴 Ctrl+Shift+V；查找 Ctrl+F 或“编辑”菜单。\r\n"
           L"  鼠标拖选文本；Alt+左键拖动按矩形块选择，复制时每行取相同列区间。\r\n"
           L"  命令行上左键单击可移动编辑光标（仅单行/自动折行，输入不替换选区）；方向、Home/End、Ctrl+A/E/B/F/D 等按键跟踪光标，Tab、Ctrl+U/K/W/R 等语义不确定的按键使当前行保守失效，直到 Enter 提交或 Ctrl+C 重置。\r\n"
           L"  输入命令时自动弹出历史筛选框（候选框，默认开启，可在“编辑 > 自动显示命令建议”关闭，不持久化）；“编辑 > 显示命令建议”（Ctrl+Shift+Space）可按当前行手动打开。\r\n"
           L"  空行按 ↑ 直接填入并上下切换整条历史（最新在前），编辑已召回命令时恢复候选框；候选框内 ↑/↓、鼠标悬停或弹窗内滚轮选择；→ 或鼠标左键单击候选行填入（不自动回车）；Tab 始终转发远端 Shell 原生补全并使当前行失效；Enter 始终提交当前行、不接受候选；Esc 只关闭弹窗并抑制当前查询再次自动弹出；点击弹窗外部关闭并把该点击交给原目标。\r\n"
           L"  候选框标题显示“命令建议 (N 项)”或“历史命令 (N 项)”及“↑↓ 选择  → 填入  Enter 提交  Esc 关闭”。\r\n"
           L"  历史命令来自当前会话输入、同目标其他窗格（进程内共享，不落盘）和远端 bash/zsh/fish 历史文件；远端不可用或 shell 不支持时静默保留本地历史。\r\n"
           L"  输入单条 cd 路径或受支持命令的路径参数时，同一候选框融合远端当前目录的目录候选（标题“命令建议”）：历史中出现过的目录优先，其次为其他目录，最后为其他匹配历史命令；组内目录按名称升序，目录项以完整命令形式显示（不含末尾 /）。\r\n"
           L"  pushd 仅列目录；ls、stat、cat、less、more、head、tail、vi、vim、nano 在单个路径参数下同时列出文件和目录；cp、mv、rm、ln、touch、chmod、chown、chgrp 支持多个路径参数（chmod/chown/chgrp 先输入模式/属主，再补路径），均以完整命令形式显示；候选填入按路径 token 局部替换并保留前后参数，目录追加 /，文件不加 /。\r\n"
           L"  路径候选支持简单引号和反斜杠转义，跳过选项并继续补其后的路径参数；查询 basename 以 . 开头时列出隐藏项；相对路径首段以 - 开头时自动加 ./ 前缀，目录名含空白或 shell 元字符时自动加单引号；含未闭合引号、$、反引号、通配符、管道/重定向/分号等复杂语法时退回历史筛选（仅保留历史筛选）；不显示行内灰字后缀。\r\n"
           L"\r\n"
           L"视图\r\n"
           L"  增大字号 Ctrl++；减小字号 Ctrl+-；重置字号 Ctrl+0。\r\n"
           L"  备用屏滚轮转方向键：视图菜单可勾选，默认开启，不持久化；备用屏 mouse off 且无 Ctrl/Shift/Alt 时，每累计一个滚轮刻度发送 3 个无修饰 Up/Down 键。\r\n"
           L"  Ctrl+滚轮始终调字号；mouse on 优先远端鼠标；tmux 兼容模式且 shell 门控就绪时抑制备用屏滚轮转键；DECSET 1007 可独立启用同一行为。\r\n"
           L"\r\n"
           L"限制\r\n"
           L"  Windows 7 已结束支持；此构建未签名。\r\n"
           L"  sutty 不写配置、注册表或 known_hosts，退出即清空。\r\n"
           L"  主机密钥首次连接需人工确认。\r\n"
           L"  F1 随时打开本帮助。";
}

}  // namespace sutty