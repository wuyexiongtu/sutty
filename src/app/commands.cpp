#include "commands.h"

namespace sutty {

bool IsCommandEnabled(CommandId command) noexcept {
    switch (command) {
    case CommandId::kFileExit:
    case CommandId::kViewIncreaseFont:
    case CommandId::kViewDecreaseFont:
    case CommandId::kViewResetFont:
    case CommandId::kHelpAbout:
    case CommandId::kHelpTopics:
        return true;
    default:
        return false;
    }
}

}  // namespace sutty
