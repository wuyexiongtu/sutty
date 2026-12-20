#pragma once

#include <cstddef>

#include <windows.h>

namespace sutty {

enum class CommandId : unsigned int {
    kFileNewSession = 1001,
    kFileExit = 1002,
    kEditCopy = 1003,
    kEditPaste = 1004,
    kEditFind = 1005,
    kViewIncreaseFont = 1006,
    kViewDecreaseFont = 1007,
    kViewResetFont = 1008,
    kSessionReconnect = 1009,
    kSessionDisconnect = 1010,
    kHelpAbout = 1011,
    kHelpTopics = 1012,
    kSessionSplitRight = 1013,
    kSessionSplitDown = 1014,
    kSessionClosePane = 1015,
    kSessionTmuxCompat = 1016,
};

struct ShortcutSpec {
    const wchar_t* label = nullptr;
    BYTE modifiers = 0;  // FCONTROL / FSHIFT / FALT only.
    WORD virtual_key = 0;
    WORD alternate_virtual_key = 0;  // Numpad alias for font commands.
    bool accelerator = false;
};

struct CommandSpec {
    CommandId id;
    const wchar_t* label;
    ShortcutSpec shortcut;
    bool separator_before = false;
};

struct MenuSpec {
    const wchar_t* label;
    const CommandSpec* commands;
    std::size_t command_count;
};

inline constexpr CommandSpec kFileCommands[] = {
    {CommandId::kFileNewSession, L"新建会话",
     {L"Ctrl+Shift+N", FCONTROL | FSHIFT, 'N', 0, true}},
    {CommandId::kFileExit, L"退出", {L"Alt+F4", FALT, VK_F4, 0, false}},
};

inline constexpr CommandSpec kEditCommands[] = {
    {CommandId::kEditCopy, L"复制",
     {L"Ctrl+Shift+C", FCONTROL | FSHIFT, 'C', 0, true}},
    {CommandId::kEditPaste, L"粘贴",
     {L"Ctrl+Shift+V", FCONTROL | FSHIFT, 'V', 0, true}},
    {CommandId::kEditFind, L"查找",
     {L"Ctrl+F", FCONTROL, 'F', 0, false}},
};

inline constexpr CommandSpec kViewCommands[] = {
    {CommandId::kViewIncreaseFont, L"增大字号",
     {L"Ctrl++", FCONTROL, VK_OEM_PLUS, VK_ADD, false}},
    {CommandId::kViewDecreaseFont, L"减小字号",
     {L"Ctrl+-", FCONTROL, VK_OEM_MINUS, VK_SUBTRACT, false}},
    {CommandId::kViewResetFont, L"重置字号", {L"Ctrl+0", FCONTROL, '0', 0, false}},
};

inline constexpr CommandSpec kSessionCommands[] = {
    {CommandId::kSessionReconnect, L"重新连接"},
    {CommandId::kSessionDisconnect, L"断开连接"},
    {CommandId::kSessionTmuxCompat, L"tmux 兼容模式"},
    {CommandId::kSessionSplitRight, L"向右分屏",
     {L"Ctrl+Shift+D", FCONTROL | FSHIFT, 'D', 0, true}, true},
    {CommandId::kSessionSplitDown, L"向下分屏",
     {L"Ctrl+Shift+E", FCONTROL | FSHIFT, 'E', 0, true}},
    {CommandId::kSessionClosePane, L"关闭窗格",
     {L"Ctrl+Shift+W", FCONTROL | FSHIFT, 'W', 0, true}},
};

inline constexpr CommandSpec kHelpCommands[] = {
    {CommandId::kHelpTopics, L"帮助主题",
     {L"F1", 0, VK_F1, 0, true}},
    {CommandId::kHelpAbout, L"关于"},
};

inline constexpr MenuSpec kMenus[] = {
    {L"文件", kFileCommands, sizeof(kFileCommands) / sizeof(kFileCommands[0])},
    {L"编辑", kEditCommands, sizeof(kEditCommands) / sizeof(kEditCommands[0])},
    {L"视图", kViewCommands, sizeof(kViewCommands) / sizeof(kViewCommands[0])},
    {L"会话", kSessionCommands, sizeof(kSessionCommands) / sizeof(kSessionCommands[0])},
    {L"帮助", kHelpCommands, sizeof(kHelpCommands) / sizeof(kHelpCommands[0])},
};

inline constexpr std::size_t kMenuCount = sizeof(kMenus) / sizeof(kMenus[0]);

const CommandSpec* FindCommandSpec(CommandId command) noexcept;
bool IsCommandEnabled(CommandId command) noexcept;

}  // namespace sutty
