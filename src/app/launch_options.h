#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sutty {

// Launch modes. kDefault preserves the normal interactive startup.
// kPuttyCompat corresponds to WinSCP's PuTTY integration: a read-only PuTTY
// registry session (-load) plus connection overrides (-ssh/-P/-l). Passwords
// are never read through command-line arguments or pipes; password transport
// switches are ignored with a non-fatal notice.
enum class LaunchMode : std::uint8_t {
    kDefault = 0,
    kPuttyCompat,
};

struct LaunchOptionsError {
    // Safe, user-facing text only. Never contains a password argument.
    std::wstring message;

    void Clear() noexcept { message.clear(); }
};

struct LaunchOptions {
    LaunchMode mode = LaunchMode::kDefault;

    // Command-line overrides for the PuTTY registry session values. When
    // absent, the registry session provides port and username.
    std::uint16_t port = 22;
    bool has_port = false;
    std::wstring user;
    bool has_user = false;

    // kPuttyCompat fields. putty_session is the -load value.
    std::wstring putty_session;
    bool has_putty_session = false;
    bool putty_ssh = false;

    // True when password transport switches were present and skipped without
    // reading, copying, or echoing their values. Startup continues normally
    // and shows a non-fatal notice in the initial connection dialog.
    bool ignored_password_args = false;

    void Clear() noexcept;
};

// Parses process arguments (excluding argv[0]). Accepted contract:
//   kPuttyCompat:
//     -load <session> [-ssh] [-P <1..65535>] [-l <user>]
// No arguments selects kDefault. Duplicate value switches, unknown switches,
// and malformed values are rejected. Password transfer switches (-pw, -pwfile,
// --password, --pass and their '=' variants) are recognized, skipped without
// reading, copying or echoing secrets, and recorded via ignored_password_args
// so startup can continue and show a notice; users must enter passwords in the
// connection dialog.
bool ParseLaunchOptions(const std::vector<std::wstring_view>& args,
                        LaunchOptions* options,
                        LaunchOptionsError* error) noexcept;

}  // namespace sutty