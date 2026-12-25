#include "commands.h"

namespace sutty {

const CommandSpec* FindCommandSpec(CommandId command) noexcept {
    for (std::size_t menu_index = 0; menu_index < kMenuCount; ++menu_index) {
        const MenuSpec& menu = kMenus[menu_index];
        for (std::size_t command_index = 0;
             command_index < menu.command_count;
             ++command_index) {
            if (menu.commands[command_index].id == command) {
                return &menu.commands[command_index];
            }
        }
    }
    return nullptr;
}

bool IsCommandEnabled(CommandId command) noexcept {
    switch (command) {
    case CommandId::kFileExit:
    case CommandId::kViewIncreaseFont:
    case CommandId::kViewDecreaseFont:
    case CommandId::kViewResetFont:
    case CommandId::kViewAlternateScrollWheel:
    case CommandId::kHelpAbout:
    case CommandId::kHelpTopics:
    case CommandId::kEditToggleAutoSuggest:
    case CommandId::kEditShowSuggestions:
        return true;
    default:
        return false;
    }
}

}  // namespace sutty
