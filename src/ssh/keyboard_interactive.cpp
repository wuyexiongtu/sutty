#include "keyboard_interactive.h"
#include "sutty/secure_wipe.h"

#include <windows.h>

#include <climits>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace sutty::ssh::detail {
namespace {

bool DecodeUtf8(const char* text, std::size_t length, std::wstring* output) {
    if (output == nullptr) {
        return false;
    }
    output->clear();
    if (length == 0) {
        return true;
    }
    if (text == nullptr || length > static_cast<std::size_t>(INT_MAX)) {
        return false;
    }

    const int input_length = static_cast<int>(length);
    const int wide_length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text, input_length, nullptr, 0);
    if (wide_length <= 0) {
        return false;
    }

    std::wstring converted(static_cast<std::size_t>(wide_length), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text, input_length, converted.data(),
        wide_length);
    if (written != wide_length) {
        return false;
    }
    *output = std::move(converted);
    return true;
}

// Allocates the exact UTF-8 bytes plus a NUL terminator for libssh2. The
// caller owns the block and libssh2 frees it after the callback returns.
bool AllocateUtf8(const std::wstring& text,
                  char** output,
                  unsigned int* output_length) noexcept {
    if (output == nullptr || output_length == nullptr) {
        return false;
    }
    *output = nullptr;
    *output_length = 0;

    if (text.empty()) {
        char* empty = static_cast<char*>(std::malloc(1));
        if (empty == nullptr) {
            return false;
        }
        empty[0] = '\0';
        *output = empty;
        return true;
    }
    if (text.size() > static_cast<std::size_t>(INT_MAX)) {
        return false;
    }

    const int input_length = static_cast<int>(text.size());
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), input_length, nullptr, 0,
        nullptr, nullptr);
    if (length <= 0) {
        return false;
    }

    char* converted = static_cast<char*>(
        std::malloc(static_cast<std::size_t>(length) + 1));
    if (converted == nullptr) {
        return false;
    }
    const int written = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), input_length, converted,
        length, nullptr, nullptr);
    if (written != length) {
        SecureZeroMemory(converted, static_cast<std::size_t>(length) + 1);
        std::free(converted);
        return false;
    }
    converted[length] = '\0';
    *output = converted;
    *output_length = static_cast<unsigned int>(length);
    return true;
}

void ClearWideStrings(std::vector<std::wstring>& values) noexcept {
    for (std::wstring& value : values) {
        secure::WipeWideString(value);
    }
    values.clear();
}

void ReleaseResponseBuffers(LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
                            int count) noexcept {
    if (responses == nullptr) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        if (responses[i].text != nullptr) {
            secure::WipeBytes(responses[i].text,
                               static_cast<std::size_t>(responses[i].length) + 1);
            std::free(responses[i].text);
            responses[i].text = nullptr;
            responses[i].length = 0;
        }
    }
}

void MarkFailure(KeyboardInteractiveContext* context,
                 const wchar_t* reason) noexcept {
    if (context != nullptr && context->failure == nullptr) {
        context->failure = reason;
    }
}

}  // namespace

void KeyboardInteractiveCallback(
    const char* name,
    int name_length,
    const char* instruction,
    int instruction_length,
    int prompt_count,
    const LIBSSH2_USERAUTH_KBDINT_PROMPT* prompts,
    LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
    void** abstract) {
    KeyboardInteractiveContext* context =
        abstract != nullptr && *abstract != nullptr
            ? static_cast<KeyboardInteractiveContext*>(*abstract)
            : nullptr;
    if (context == nullptr) {
        return;
    }
    if (prompt_count < 0) {
        MarkFailure(context, L"keyboard-interactive prompt count is invalid");
        return;
    }
    // libssh2 reads responses after each callback; clear the whole array before
    // any early return so a later invocation cannot observe stale pointers.
    if (responses != nullptr) {
        for (int i = 0; i < prompt_count; ++i) {
            responses[i].text = nullptr;
            responses[i].length = 0;
        }
    }
    if (context->failure != nullptr) {
        return;
    }
    if (context->callback == nullptr) {
        MarkFailure(context, L"keyboard-interactive callback is missing");
        return;
    }
    if (name_length < 0 || instruction_length < 0) {
        MarkFailure(context,
                    L"keyboard-interactive name or instruction length is invalid");
        return;
    }
    if (prompt_count > 0 && prompts == nullptr) {
        MarkFailure(context, L"keyboard-interactive prompts are missing");
        return;
    }
    if (prompt_count > 0 && responses == nullptr) {
        MarkFailure(context, L"keyboard-interactive responses are missing");
        return;
    }

    std::vector<std::wstring> prompt_texts;
    std::vector<std::wstring> callback_responses;
    int allocated_count = 0;
    try {
        std::wstring name_text;
        if (!DecodeUtf8(name, static_cast<std::size_t>(name_length),
                        &name_text)) {
            MarkFailure(context,
                        L"keyboard-interactive name is not valid UTF-8");
            ClearWideStrings(prompt_texts);
            ClearWideStrings(callback_responses);
            return;
        }

        std::wstring instruction_text;
        if (!DecodeUtf8(instruction,
                        static_cast<std::size_t>(instruction_length),
                        &instruction_text)) {
            MarkFailure(context,
                        L"keyboard-interactive instruction is not valid UTF-8");
            ClearWideStrings(prompt_texts);
            ClearWideStrings(callback_responses);
            return;
        }

        prompt_texts.reserve(static_cast<std::size_t>(prompt_count));
        for (int i = 0; i < prompt_count; ++i) {
            std::wstring prompt_text;
            if (!DecodeUtf8(reinterpret_cast<const char*>(prompts[i].text),
                            prompts[i].length, &prompt_text)) {
                MarkFailure(
                    context,
                    L"keyboard-interactive prompt is not valid UTF-8");
                ClearWideStrings(prompt_texts);
                ClearWideStrings(callback_responses);
                return;
            }
            prompt_texts.push_back(std::move(prompt_text));
        }

        // Reserve exactly one slot per prompt so a compliant callback does not
        // grow the vector and leave moved-from string objects behind.
        callback_responses.reserve(prompt_texts.size());
        const bool accepted = (*context->callback)(
            name_text, instruction_text, prompt_texts, &callback_responses);
        if (!accepted) {
            MarkFailure(context,
                        L"keyboard-interactive callback rejected the challenge");
            ClearWideStrings(prompt_texts);
            ClearWideStrings(callback_responses);
            return;
        }
        if (callback_responses.size() != prompt_texts.size()) {
            MarkFailure(
                context,
                L"keyboard-interactive callback returned a mismatched response count");
            ClearWideStrings(prompt_texts);
            ClearWideStrings(callback_responses);
            return;
        }

        if (callback_responses.empty()) {
            ClearWideStrings(prompt_texts);
            return;
        }
        if (responses == nullptr) {
            MarkFailure(
                context,
                L"keyboard-interactive responses are missing");
            ClearWideStrings(prompt_texts);
            ClearWideStrings(callback_responses);
            return;
        }

        for (std::size_t i = 0; i < callback_responses.size(); ++i) {
            char* text = nullptr;
            unsigned int length = 0;
            if (!AllocateUtf8(callback_responses[i], &text, &length)) {
                ReleaseResponseBuffers(responses, allocated_count);
                MarkFailure(
                    context,
                    L"keyboard-interactive response allocation failed");
                ClearWideStrings(prompt_texts);
                ClearWideStrings(callback_responses);
                return;
            }
            responses[i].text = text;
            responses[i].length = length;
            ++allocated_count;
        }

        ClearWideStrings(prompt_texts);
        ClearWideStrings(callback_responses);
    } catch (...) {
        ReleaseResponseBuffers(responses, allocated_count);
        ClearWideStrings(prompt_texts);
        ClearWideStrings(callback_responses);
        MarkFailure(context, L"keyboard-interactive callback failed");
    }
}

int RunKeyboardInteractiveAuthentication(
    _LIBSSH2_SESSION* session,
    const char* user,
    unsigned int user_length,
    const SshKeyboardInteractiveCallback& callback,
    const wchar_t** failure_reason) noexcept {
    if (failure_reason != nullptr) {
        *failure_reason = nullptr;
    }
    if (session == nullptr) {
        if (failure_reason != nullptr) {
            *failure_reason = L"keyboard-interactive session is missing";
        }
        return LIBSSH2_ERROR_BAD_USE;
    }
    if (user == nullptr || user_length == 0) {
        if (failure_reason != nullptr) {
            *failure_reason = L"keyboard-interactive user is missing";
        }
        return LIBSSH2_ERROR_BAD_USE;
    }
    if (!callback) {
        if (failure_reason != nullptr) {
            *failure_reason = L"keyboard-interactive callback is missing";
        }
        return LIBSSH2_ERROR_BAD_USE;
    }

    void** abstract = libssh2_session_abstract(session);
    if (abstract == nullptr) {
        if (failure_reason != nullptr) {
            *failure_reason = L"keyboard-interactive bridge is unavailable";
        }
        return LIBSSH2_ERROR_BAD_USE;
    }

    KeyboardInteractiveContext context;
    context.callback = &callback;
    void* previous_abstract = *abstract;
    *abstract = &context;
    const int result = libssh2_userauth_keyboard_interactive_ex(
        session, user, user_length, KeyboardInteractiveCallback);
    *abstract = previous_abstract;

    if (failure_reason != nullptr) {
        *failure_reason = context.failure;
    }
    return result;
}

}  // namespace sutty::ssh::detail
