#include "putty_launch.h"

#include <utility>

namespace sutty {
namespace {

constexpr std::wstring_view kWhitespace = L" \t\r\n";
constexpr wchar_t kPpkUnsupportedNotice[] =
    L"不支持 PuTTY .ppk 私钥，请改用 OpenSSH/PEM 私钥或密码";

std::wstring_view Trim(std::wstring_view value) noexcept {
    const std::size_t first = value.find_first_not_of(kWhitespace);
    if (first == std::wstring_view::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(kWhitespace);
    return value.substr(first, last - first + 1);
}

wchar_t ToLowerAscii(wchar_t value) noexcept {
    if (value >= L'A' && value <= L'Z') {
        return static_cast<wchar_t>(value - L'A' + L'a');
    }
    return value;
}

bool EqualsIgnoreCase(std::wstring_view left, std::wstring_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

}  // namespace

void PuttyLaunchPlan::Clear() noexcept {
    draft = ConnectionDraft{};
    key_file_support = PuttyKeyFileSupport::kNone;
    focus_password = false;
    initial_notice.clear();
}

bool IsPuttyPpkPath(std::wstring_view path) noexcept {
    const std::wstring_view trimmed = Trim(path);
    constexpr std::wstring_view kExtension = L".ppk";
    if (trimmed.size() < kExtension.size()) {
        return false;
    }
    return EqualsIgnoreCase(
        trimmed.substr(trimmed.size() - kExtension.size()), kExtension);
}

void BuildPuttyLaunchPlan(const PuttySessionInfo& session,
                          PuttyLaunchPlan* plan) {
    if (plan == nullptr) {
        return;
    }
    plan->Clear();
    plan->draft.host = session.host;
    plan->draft.port = session.port;
    plan->draft.user = session.user;

    const std::wstring_view key_path = Trim(session.public_key_file);
    if (key_path.empty()) {
        plan->draft.auth_method = ssh::SshAuthMethod::kPassword;
        plan->focus_password = true;
        return;
    }

    if (IsPuttyPpkPath(key_path)) {
        plan->key_file_support = PuttyKeyFileSupport::kPpkUnsupported;
        // Do not place an unsupported .ppk path into the key field: the user
        // needs either a converted OpenSSH/PEM key or password authentication.
        plan->draft.auth_method = ssh::SshAuthMethod::kPassword;
        plan->focus_password = true;
        plan->initial_notice = kPpkUnsupportedNotice;
        return;
    }

    plan->key_file_support = PuttyKeyFileSupport::kSupported;
    plan->draft.auth_method = ssh::SshAuthMethod::kPublicKey;
    plan->draft.private_key_path.assign(key_path);
    plan->focus_password = false;
}

}  // namespace sutty