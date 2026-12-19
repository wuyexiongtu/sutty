#include "launch_options.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using sutty::LaunchMode;
using sutty::LaunchOptions;
using sutty::LaunchOptionsError;
using sutty::ParseLaunchOptions;

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckSize(const char* label, std::size_t actual, std::size_t expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%zu expected=%zu\n", label, actual, expected);
    return false;
}

bool CheckWide(const char* label, const std::wstring& actual,
               const wchar_t* expected) {
    if (actual == std::wstring(expected)) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual.c_str(),
                expected);
    return false;
}

bool Parse(std::initializer_list<std::wstring_view> args,
           LaunchOptions* options, LaunchOptionsError* error) {
    return ParseLaunchOptions(std::vector<std::wstring_view>(args), options,
                              error);
}

bool CheckRejected(const char* label,
                   std::initializer_list<std::wstring_view> args,
                   const wchar_t* message_part = nullptr,
                   const wchar_t* forbidden_part = nullptr) {
    LaunchOptions options;
    LaunchOptionsError error;
    if (Parse(args, &options, &error)) {
        std::printf("FAIL %s unexpectedly accepted\n", label);
        return false;
    }
    if (message_part != nullptr &&
        error.message.find(message_part) == std::wstring::npos) {
        std::printf("FAIL %s message=%ls missing=%ls\n", label,
                    error.message.c_str(), message_part);
        return false;
    }
    if (forbidden_part != nullptr &&
        error.message.find(forbidden_part) != std::wstring::npos) {
        std::printf("FAIL %s message leaked secret\n", label);
        return false;
    }
    return true;
}

}  // namespace

int main() {
    bool ok = true;
    LaunchOptions options;
    LaunchOptionsError error;

    // Default options.
    ok &= CheckBool("default.parse", Parse({}, &options, &error), true);
    ok &= CheckBool("default.mode", options.mode == LaunchMode::kDefault,
                    true);
    ok &= CheckBool("default.flags",
                    !options.has_port && !options.has_user &&
                        !options.has_putty_session && !options.putty_ssh,
                    true);
    ok &= CheckBool("default.port", options.port == 22, true);
    ok &= CheckBool("error.cleared", error.message.empty(), true);

    // The optional crash-dump switch has been removed.
    ok &= CheckRejected("crash.removed",
                        {L"--crash-dump", L"C:\\dumps"}, L"不支持的参数");
    ok &= CheckRejected(
        "crash.removed_putty",
        {L"-load", L"s", L"--crash-dump", L"D:\\d"}, L"不支持的参数");
    ok &= CheckRejected("crash.removed_missing", {L"--crash-dump"},
                        L"不支持的参数");

    // Removed method 1 switches are no longer accepted.
    ok &= CheckRejected("mode1.host_rejected",
                        {L"--host", L"example.test"});
    ok &= CheckRejected("mode1.port_rejected",
                        {L"--port", L"22"});
    ok &= CheckRejected("mode1.user_rejected",
                        {L"--user", L"demo"});
    ok &= CheckRejected("mode1.full_rejected",
                        {L"--host", L"example.test", L"--port", L"2222",
                         L"--user", L"demo"});
    ok &= CheckRejected("mode1.mixed_rejected",
                        {L"--host", L"a", L"-load", L"s"});

    // PuTTY-compatible -load and connection overrides (no password transport).
    ok &= CheckBool(
        "putty.load",
        Parse({L"-load", L"WinSCP temporary session"}, &options, &error),
        true);
    ok &= CheckBool("putty.load.mode",
                    options.mode == LaunchMode::kPuttyCompat, true);
    ok &= CheckWide("putty.load.session", options.putty_session,
                    L"WinSCP temporary session");
    ok &= CheckBool("putty.load.flag", options.has_putty_session, true);
    ok &= CheckBool("putty.load.port_flag", options.has_port, false);
    ok &= CheckBool(
        "putty.full",
        Parse({L"-ssh", L"-load", L"WinSCP temporary session", L"-P",
               L"2222", L"-l", L"demo", L"-ssh"},
              &options, &error),
        true);
    ok &= CheckBool("putty.full.mode",
                    options.mode == LaunchMode::kPuttyCompat, true);
    ok &= CheckBool("putty.full.ssh", options.putty_ssh, true);
    ok &= CheckBool("putty.full.port", options.port == 2222, true);
    ok &= CheckBool("putty.full.port_flag", options.has_port, true);
    ok &= CheckWide("putty.full.user", options.user, L"demo");
    ok &= CheckBool("putty.full.user_flag", options.has_user, true);
    ok &= CheckBool(
        "putty.order",
        Parse({L"-P", L"2222", L"-load", L"s", L"-l", L""}, &options,
              &error),
        true);
    ok &= CheckBool("putty.order.mode",
                    options.mode == LaunchMode::kPuttyCompat, true);
    ok &= CheckBool("putty.order.port", options.port == 2222, true);
    ok &= CheckWide("putty.order.user", options.user, L"");
    ok &= CheckBool(
        "putty.max_port",
        Parse({L"-load", L"s", L"-P", L"65535"}, &options, &error), true);
    ok &= CheckBool("putty.max_port.value", options.port == 65535, true);

    // PuTTY-compatible rejections.
    ok &= CheckRejected("putty.ssh_only", {L"-ssh"}, L"缺少 -load");
    ok &= CheckRejected("putty.missing_load_value", {L"-load"});
    ok &= CheckRejected("putty.empty_load", {L"-load", L""});
    ok &= CheckRejected("putty.blank_load", {L"-load", L"   "});
    ok &= CheckRejected("putty.ctrl_load", {L"-load", L"a\nb"});
    ok &= CheckRejected("putty.long_load",
                        {L"-load", std::wstring(256, L's')});
    ok &= CheckRejected("putty.missing_P",
                        {L"-load", L"s", L"-P"});
    ok &= CheckRejected("putty.bad_P",
                        {L"-load", L"s", L"-P", L"65536"});
    ok &= CheckRejected("putty.zero_P",
                        {L"-load", L"s", L"-P", L"0"});
    ok &= CheckRejected("putty.negative_P",
                        {L"-load", L"s", L"-P", L"-1"});
    ok &= CheckRejected("putty.alpha_P",
                        {L"-load", L"s", L"-P", L"abc"});
    ok &= CheckRejected("putty.space_P",
                        {L"-load", L"s", L"-P", L" 22"});
    ok &= CheckRejected("putty.missing_l",
                        {L"-load", L"s", L"-l"});
    ok &= CheckRejected("putty.ctrl_l",
                        {L"-load", L"s", L"-l", L"a\tb"});
    ok &= CheckRejected("putty.long_l",
                        {L"-load", L"s", L"-l", std::wstring(65, L'u')});
    ok &= CheckRejected("putty.dup_load",
                        {L"-load", L"a", L"-load", L"b"});
    ok &= CheckRejected("putty.dup_P",
                        {L"-load", L"s", L"-P", L"22", L"-P", L"23"});
    ok &= CheckRejected("putty.dup_l",
                        {L"-load", L"s", L"-l", L"a", L"-l", L"b"});

    // Password transport forms are ignored with a non-fatal warning flag,
    // without reading, echoing, or storing the supplied password values.
    const wchar_t* secret = L"S3cr3t!";
    auto check_ignored = [&](const char* label,
                             std::initializer_list<std::wstring_view> args,
                             LaunchMode expected_mode) {
        LaunchOptions parsed;
        LaunchOptionsError parse_error;
        const bool parsed_ok = Parse(args, &parsed, &parse_error);
        bool case_ok =
            CheckBool(label, parsed_ok, true) &&
            CheckBool((std::string(label) + ".flag").c_str(),
                      parsed.ignored_password_args, true) &&
            CheckBool((std::string(label) + ".mode").c_str(),
                      parsed.mode == expected_mode, true) &&
            CheckBool((std::string(label) + ".no_secret").c_str(),
                      parse_error.message.find(secret) == std::wstring::npos &&
                          parsed.putty_session.find(secret) ==
                              std::wstring::npos &&
                          parsed.user.find(secret) == std::wstring::npos,
                      true);
        return case_ok;
    };
    ok &= check_ignored("putty.pw_ignored",
                        {L"-load", L"s", L"-pw", secret},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pw_eq_ignored",
                        {L"-load", L"s", L"-pw=S3cr3t!"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.password_ignored",
                        {L"-load", L"s", L"--password", secret},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.password_eq_ignored",
                        {L"-load", L"s", L"--password=S3cr3t!"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pass_ignored",
                        {L"-load", L"s", L"--pass", secret},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pass_eq_ignored",
                        {L"-load", L"s", L"--pass=S3cr3t!"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pwfile_ignored",
                        {L"-load", L"s", L"-pwfile", L"\\\\.\\pipe\\p"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pwfile_eq_ignored",
                        {L"-load", L"s", L"-pwfile=\\\\.\\pipe\\p"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pwfile_missing_value",
                        {L"-load", L"s", L"-pwfile"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pwfile_plain_file",
                        {L"-load", L"s", L"-pwfile", L"C:\\temp\\pw.txt"},
                        LaunchMode::kPuttyCompat);
    ok &= check_ignored("putty.pwfile_without_load",
                        {L"-pwfile", L"\\\\.\\pipe\\p"},
                        LaunchMode::kDefault);
    ok &= check_ignored("putty.dup_pwfile",
                        {L"-load", L"s", L"-pwfile", L"\\\\.\\pipe\\a",
                         L"-pwfile", L"\\\\.\\pipe\\b"},
                        LaunchMode::kPuttyCompat);
    {
        LaunchOptions parsed;
        LaunchOptionsError parse_error;
        ok &= CheckBool(
            "putty.pw_ignored_keeps_overrides",
            Parse({L"-load", L"s", L"-pw", secret, L"-P", L"2222", L"-l",
                   L"demo", L"-ssh"},
                  &parsed, &parse_error) &&
                parsed.ignored_password_args &&
                parsed.mode == LaunchMode::kPuttyCompat &&
                parsed.port == 2222 && parsed.has_port && parsed.user == L"demo" &&
                parsed.has_user && parsed.putty_ssh &&
                parsed.putty_session == L"s" &&
                parse_error.message.empty(),
            true);
    }
    ok &= CheckRejected("putty.unknown",
                        {L"-load", L"s", L"-foo"});
    ok &= CheckRejected("default.unknown", {L"foo"});

    // Clear resets every field; errors are cleared on the next valid parse.
    options.Clear();
    ok &= CheckBool(
        "clear.mode", options.mode == LaunchMode::kDefault &&
                          options.port == 22 && !options.has_port &&
                          options.user.empty() && !options.has_user &&
                          options.putty_session.empty() &&
                          !options.has_putty_session && !options.putty_ssh &&
                          !options.ignored_password_args,
                    true);
    error.message = L"stale";
    ok &= CheckBool(
        "error.reset",
        Parse({L"-load", L"s"}, &options, &error) && error.message.empty(),
        true);
    ok &= CheckBool(
        "null.options",
        !ParseLaunchOptions({}, nullptr, &error), true);
    ok &= CheckSize("null.options.message_nonempty", error.message.size() > 0,
                    1);

    std::printf("launch_options exit=%d\n", ok ? 0 : 1);
    return ok ? 0 : 1;
}