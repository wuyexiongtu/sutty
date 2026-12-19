#include "terminal_types.h"

namespace sutty::terminal {

void TerminalError::Clear() noexcept
{
    code = TerminalErrorCode::kNone;
    detail.clear();
}

const wchar_t* TerminalErrorCodeName(TerminalErrorCode code) noexcept
{
    switch (code) {
    case TerminalErrorCode::kNone:
        return L"none";
    case TerminalErrorCode::kInvalidArgument:
        return L"invalid-argument";
    case TerminalErrorCode::kNotInitialized:
        return L"not-initialized";
    case TerminalErrorCode::kFeedRejected:
        return L"feed-rejected";
    case TerminalErrorCode::kAllocationFailure:
        return L"allocation-failure";
    }
    return L"unknown";
}

}  // namespace sutty::terminal
