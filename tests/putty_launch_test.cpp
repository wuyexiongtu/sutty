#include "putty_launch.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

void Check(bool condition, const char* name) {
    if (!condition) {
        std::printf("FAIL %s\n", name);
        ++g_failures;
    }
}

sutty::PuttySessionInfo BaseSession() {
    sutty::PuttySessionInfo info;
    info.host = L"example.com";
    info.port = 2222;
    info.user = L"demo";
    return info;
}

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

void TestPpkClassification() {
    Check(!sutty::IsPuttyPpkPath(L""), "ppk_empty");
    Check(!sutty::IsPuttyPpkPath(L"   "), "ppk_blank");
    Check(sutty::IsPuttyPpkPath(L"C:\\keys\\id.ppk"), "ppk_lower");
    Check(sutty::IsPuttyPpkPath(L"C:\\keys\\id.PPK"), "ppk_upper");
    Check(sutty::IsPuttyPpkPath(L"C:\\keys\\id.PpK"), "ppk_mixed");
    Check(sutty::IsPuttyPpkPath(L"  C:\\keys\\id.ppk  "), "ppk_trimmed");
    Check(!sutty::IsPuttyPpkPath(L"C:\\keys\\id.ppk.bak"), "ppk_not_suffix");
    Check(!sutty::IsPuttyPpkPath(L"C:\\keys\\id.pem"), "ppk_pem");
    Check(!sutty::IsPuttyPpkPath(L"C:\\keys\\id_ed25519"), "ppk_no_ext");
    Check(!sutty::IsPuttyPpkPath(L"C:\\keys\\ppk"), "ppk_no_dot");
}

void TestPasswordAuth() {
    sutty::PuttyLaunchPlan plan;

    // No PublicKeyFile: password dialog with focus and no pre-filled secret.
    sutty::PuttySessionInfo session = BaseSession();
    sutty::BuildPuttyLaunchPlan(session, &plan);
    Check(plan.key_file_support == sutty::PuttyKeyFileSupport::kNone,
          "pw_support");
    Check(plan.draft.host == L"example.com" &&
              plan.draft.port == 2222 && plan.draft.user == L"demo",
          "pw_fields");
    Check(plan.draft.auth_method == sutty::ssh::SshAuthMethod::kPassword,
          "pw_auth");
    Check(plan.draft.password.empty() && plan.draft.passphrase.empty(),
          "pw_no_secrets");
    Check(plan.focus_password, "pw_focus_password");
    Check(plan.initial_notice.empty(), "pw_notice");

    // Whitespace-only PublicKeyFile is treated as absent.
    session.public_key_file = L"   \t";
    sutty::BuildPuttyLaunchPlan(session, &plan);
    Check(plan.key_file_support == sutty::PuttyKeyFileSupport::kNone,
          "pw_blank_key_support");
    Check(plan.draft.auth_method == sutty::ssh::SshAuthMethod::kPassword,
          "pw_blank_key_auth");
    Check(plan.focus_password, "pw_blank_key_focus");
}

void TestSupportedPublicKey() {
    sutty::PuttySessionInfo session = BaseSession();
    session.public_key_file = L"C:\\keys\\id_ed25519";

    sutty::PuttyLaunchPlan plan;
    sutty::BuildPuttyLaunchPlan(session, &plan);
    Check(plan.key_file_support == sutty::PuttyKeyFileSupport::kSupported,
          "key_supported_flag");
    Check(plan.draft.auth_method == sutty::ssh::SshAuthMethod::kPublicKey,
          "key_supported_auth");
    Check(plan.draft.private_key_path == L"C:\\keys\\id_ed25519",
          "key_supported_path");
    Check(plan.draft.password.empty() && plan.draft.passphrase.empty(),
          "key_supported_secrets");
    Check(!plan.focus_password, "key_supported_focus");
    Check(plan.initial_notice.empty(), "key_supported_notice");

    session.public_key_file = L"  C:\\keys\\id_rsa.pem  ";
    sutty::BuildPuttyLaunchPlan(session, &plan);
    Check(plan.draft.private_key_path == L"C:\\keys\\id_rsa.pem",
          "key_trimmed_path");
}

void TestPpkFallback() {
    sutty::PuttySessionInfo session = BaseSession();
    session.public_key_file = L"C:\\keys\\id_ed25519.PPK";

    sutty::PuttyLaunchPlan plan;
    sutty::BuildPuttyLaunchPlan(session, &plan);
    Check(plan.key_file_support ==
              sutty::PuttyKeyFileSupport::kPpkUnsupported,
          "ppk_support");
    Check(plan.draft.auth_method == sutty::ssh::SshAuthMethod::kPassword,
          "ppk_auth_fallback");
    Check(plan.draft.host == L"example.com" &&
              plan.draft.port == 2222 && plan.draft.user == L"demo",
          "ppk_prefill_fields");
    Check(plan.draft.private_key_path.empty(), "ppk_no_key_prefill");
    Check(plan.draft.password.empty() && plan.draft.passphrase.empty(),
          "ppk_no_secrets");
    Check(plan.focus_password, "ppk_focus_password");
    Check(Contains(plan.initial_notice, L".ppk"),
          "ppk_notice_mentions_ppk");
    Check(Contains(plan.initial_notice, L"OpenSSH"),
          "ppk_notice_mentions_openssh");

    plan.Clear();
    Check(plan.draft.password.empty() && plan.draft.passphrase.empty(),
          "ppk_clear_secrets");
    Check(plan.draft.host.empty() && plan.draft.user.empty() &&
              plan.draft.private_key_path.empty(),
          "ppk_clear_fields");
    Check(plan.initial_notice.empty() && !plan.focus_password &&
              plan.key_file_support == sutty::PuttyKeyFileSupport::kNone,
          "ppk_clear_flags");
}

}  // namespace

int main() {
    TestPpkClassification();
    TestPasswordAuth();
    TestSupportedPublicKey();
    TestPpkFallback();
    std::printf("putty_launch failures=%d exit=%d\n", g_failures,
                g_failures == 0 ? 0 : 1);
    return g_failures == 0 ? 0 : 1;
}