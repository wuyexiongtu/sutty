// P1-06b b-4: optional real Ubuntu SSH acceptance through AppWindow. The
// deterministic b-3 test owns the UI-side contract; this test proves the same
// seam with a real SessionWorker: first frame, WM_CHAR input, WM_SIZE resize,
// and asynchronous WM_CLOSE. Missing SUTTY_TEST_SSH_* is an explicit skip
// (exit code 77, surfaced as Skipped via CTest SKIP_RETURN_CODE).
//
// The test window stays hidden so it can run on the host and Win7 without
// stealing focus. A separate product sutty.exe smoke covers visible rendering.

#include "app_window.h"
#include "clipboard_win32.h"
#include "commands.h"
#include "resource_sampler.h"

#include <windows.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::AppWindow;
using sutty::SelectionSpan;
using sutty::render::TextCell;

std::size_t g_host_key_prompt_calls = 0;

bool AcceptHostKeyPrompt(HWND, const sutty::ssh::HostKeyInfo&) {
    ++g_host_key_prompt_calls;
    return true;
}

enum class ConfigResult {
    kOk,
    kSkip,
    kInvalid,
};

// P1-07c-3: the real-session test owns the clipboard seam so it can verify
// paste without touching the host clipboard by default. The Win7 run also has
// an opt-in real CF_UNICODETEXT path.
class MarkerClipboard final : public sutty::Clipboard {
public:
    explicit MarkerClipboard(std::wstring text) : text_(std::move(text)) {}

    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t max_chars) override {
        if (text == nullptr) {
            return sutty::ClipboardReadResult::kUnavailable;
        }
        text->clear();
        if (text_.size() > max_chars) {
            return sutty::ClipboardReadResult::kTooLarge;
        }
        try {
            *text = text_;
        } catch (...) {
            text->clear();
            return sutty::ClipboardReadResult::kUnavailable;
        }
        if (error != nullptr) {
            error->clear();
        }
        ++read_calls_;
        return sutty::ClipboardReadResult::kOk;
    }

    bool WriteText(HWND, std::wstring_view, std::wstring* error) override {
        if (error != nullptr) {
            error->clear();
        }
        return false;
    }

    unsigned read_calls() const noexcept { return read_calls_; }

private:
    std::wstring text_;
    unsigned read_calls_ = 0;
};

std::wstring Environment(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    const DWORD written =
        GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    value.resize(written);
    return value;
}

bool EnvironmentFlag(const wchar_t* name) {
    const std::wstring value = Environment(name);
    return value == L"1" || value == L"true" || value == L"TRUE";
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int bytes = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
        bytes, nullptr, nullptr);
    return result;
}

// P3-3/SUT-35: preserve the real clipboard across every test return path.
// The guard deliberately stays test-only; host/CI fake paths never capture or
// write the system clipboard.
constexpr std::size_t kClipboardRestoreMaxChars = 4u * 1024u * 1024u;
constexpr int kClipboardRestoreOpenAttempts = 4;
constexpr DWORD kClipboardRestoreRetryDelayMs = 10;

void SetClipboardTestError(std::wstring* error,
                           const wchar_t* message) noexcept {
    if (error == nullptr) {
        return;
    }
    try {
        error->assign(message);
    } catch (...) {
        error->clear();
    }
}

bool ClipboardCanOpen(std::wstring* error) noexcept {
    for (int attempt = 0; attempt < kClipboardRestoreOpenAttempts; ++attempt) {
        if (OpenClipboard(nullptr) != FALSE) {
            CloseClipboard();
            return true;
        }
        if (attempt + 1 < kClipboardRestoreOpenAttempts) {
            Sleep(kClipboardRestoreRetryDelayMs);
        }
    }
    SetClipboardTestError(error, L"clipboard unavailable");
    return false;
}

bool ClearClipboardForTest(std::wstring* error) noexcept {
    for (int attempt = 0; attempt < kClipboardRestoreOpenAttempts; ++attempt) {
        if (OpenClipboard(nullptr) != FALSE) {
            const bool cleared = EmptyClipboard() != FALSE;
            CloseClipboard();
            if (!cleared) {
                SetClipboardTestError(error, L"clipboard clear failed");
            }
            return cleared;
        }
        if (attempt + 1 < kClipboardRestoreOpenAttempts) {
            Sleep(kClipboardRestoreRetryDelayMs);
        }
    }
    SetClipboardTestError(error, L"clipboard clear unavailable");
    return false;
}

class RealClipboardScope final {
public:
    RealClipboardScope() = default;
    ~RealClipboardScope() noexcept {
        if (!active_) {
            return;
        }
        std::wstring error;
        const bool restored = Restore(&error);
        try {
            std::printf(
                "app_window_real_session clipboard_restore=%s "
                "reason=early-return",
                restored ? "ok" : "failed");
            if (!restored) {
                std::printf(" detail=%s", Narrow(error).c_str());
            }
            std::printf("\n");
        } catch (...) {
            std::printf("\n");
        }
    }

    RealClipboardScope(const RealClipboardScope&) = delete;
    RealClipboardScope& operator=(const RealClipboardScope&) = delete;

    bool Capture(std::wstring* error) noexcept {
        try {
            if (active_ || attempted_) {
                SetClipboardTestError(error, L"clipboard guard already used");
                return false;
            }
            if (!ClipboardCanOpen(error)) {
                return false;
            }

            had_text_ = IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
            original_text_.clear();
            if (had_text_) {
                const sutty::ClipboardReadResult result =
                    clipboard_.ReadText(nullptr, &original_text_, error,
                                        kClipboardRestoreMaxChars);
                if (result != sutty::ClipboardReadResult::kOk) {
                    original_text_.clear();
                    had_text_ = false;
                    if (error != nullptr && error->empty()) {
                        SetClipboardTestError(error,
                                              L"clipboard save failed");
                    }
                    return false;
                }
            }
            active_ = true;
            return true;
        } catch (...) {
            original_text_.clear();
            had_text_ = false;
            active_ = false;
            SetClipboardTestError(error, L"clipboard save failed");
            return false;
        }
    }

    bool Restore(std::wstring* error) noexcept {
        if (!active_) {
            return !attempted_ || restored_;
        }
        if (attempted_) {
            return restored_;
        }
        attempted_ = true;

        try {
            bool ok = false;
            if (had_text_) {
                ok = clipboard_.WriteText(nullptr, original_text_, error);
            } else {
                ok = ClearClipboardForTest(error);
            }
            if (ok) {
                ok = VerifyRestored(error);
            }
            restored_ = ok;
            active_ = false;
            return ok;
        } catch (...) {
            SetClipboardTestError(error, L"clipboard restore failed");
            restored_ = false;
            active_ = false;
            return false;
        }
    }

private:
    bool VerifyRestored(std::wstring* error) noexcept {
        try {
            if (had_text_) {
                std::wstring current;
                const sutty::ClipboardReadResult result =
                    clipboard_.ReadText(nullptr, &current, error,
                                        kClipboardRestoreMaxChars);
                if (result != sutty::ClipboardReadResult::kOk ||
                    current != original_text_) {
                    SetClipboardTestError(error,
                                          L"clipboard restore verify failed");
                    return false;
                }
                return true;
            }
            if (IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE) {
                SetClipboardTestError(error,
                                      L"clipboard text clear verify failed");
                return false;
            }
            return true;
        } catch (...) {
            SetClipboardTestError(error, L"clipboard restore verify failed");
            return false;
        }
    }

    sutty::Win32Clipboard clipboard_;
    std::wstring original_text_;
    bool had_text_ = false;
    bool active_ = false;
    bool attempted_ = false;
    bool restored_ = false;
};

constexpr wchar_t kClipboardGuardSeed[] = L"SUTTY_GUARD_SEED";
constexpr wchar_t kClipboardGuardMarker[] = L"SUTTY_GUARD_MARKER";

bool WriteGuardMarkerAndReturn(sutty::Clipboard& clipboard,
                               std::wstring* error) {
    RealClipboardScope guard;
    if (!guard.Capture(error)) {
        return false;
    }
    return clipboard.WriteText(nullptr, kClipboardGuardMarker, error);
}

int RunClipboardGuardSelfTest() {
    sutty::Win32Clipboard clipboard;
    std::wstring error;

    RealClipboardScope outer;
    if (!outer.Capture(&error)) {
        std::printf(
            "app_window_real_session clipboard_guard=0 inner=0 outer=0 "
            "detail=%s exit=1\n",
            Narrow(error).c_str());
        return 1;
    }
    if (!clipboard.WriteText(nullptr, kClipboardGuardSeed, &error)) {
        std::printf(
            "app_window_real_session clipboard_guard=0 inner=0 outer=0 "
            "detail=%s exit=1\n",
            Narrow(error).c_str());
        return 1;
    }

    const bool inner_write = WriteGuardMarkerAndReturn(clipboard, &error);
    std::wstring after_inner;
    const bool inner_restored =
        inner_write &&
        clipboard.ReadText(nullptr, &after_inner, &error,
                           kClipboardRestoreMaxChars) ==
            sutty::ClipboardReadResult::kOk &&
        after_inner == kClipboardGuardSeed;
    const bool outer_restored = outer.Restore(&error);
    const bool pass = inner_restored && outer_restored;
    std::printf(
        "app_window_real_session clipboard_guard=1 inner=%d outer=%d "
        "detail=%s exit=%d\n",
        inner_restored ? 1 : 0, outer_restored ? 1 : 0,
        Narrow(error).c_str(), pass ? 0 : 1);
    return pass ? 0 : 1;
}

int RunClipboardSeed(const std::wstring& seed) {
    sutty::Win32Clipboard clipboard;
    std::wstring error;
    const bool written = clipboard.WriteText(nullptr, seed, &error);
    std::printf(
        "app_window_real_session clipboard_seed=1 write=%d detail=%s exit=%d\n",
        written ? 1 : 0, Narrow(error).c_str(), written ? 0 : 1);
    return written ? 0 : 1;
}

int RunClipboardClear() {
    std::wstring error;
    const bool cleared = ClearClipboardForTest(&error);
    std::printf(
        "app_window_real_session clipboard_clear=1 cleared=%d detail=%s "
        "exit=%d\n",
        cleared ? 1 : 0, Narrow(error).c_str(), cleared ? 0 : 1);
    return cleared ? 0 : 1;
}

int RunClipboardProbe() {
    sutty::Win32Clipboard clipboard;
    std::wstring text;
    std::wstring error;
    const sutty::ClipboardReadResult result =
        clipboard.ReadText(nullptr, &text, &error,
                           kClipboardRestoreMaxChars);
    if (result == sutty::ClipboardReadResult::kOk) {
        std::printf(
            "app_window_real_session clipboard_probe=ok text=%s exit=0\n",
            Narrow(text).c_str());
        return 0;
    }
    if (result == sutty::ClipboardReadResult::kUnavailable &&
        IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
        std::printf("app_window_real_session clipboard_probe=empty exit=0\n");
        return 0;
    }
    std::printf(
        "app_window_real_session clipboard_probe=failed detail=%s exit=1\n",
        Narrow(error).c_str());
    return 1;
}

bool ParsePort(const std::wstring& text, std::uint16_t* port) {
    if (text.empty() || port == nullptr) {
        return false;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || end == nullptr || *end != L'\0' ||
        value == 0 || value > 65535) {
        return false;
    }
    *port = static_cast<std::uint16_t>(value);
    return true;
}

ConfigResult LoadConfig(sutty::ssh::SshSessionConfig* config, std::string* reason) {
    if (config == nullptr || reason == nullptr) {
        return ConfigResult::kInvalid;
    }

    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    if (host.empty() || user.empty() || key.empty()) {
        *reason = "skip";
        return ConfigResult::kSkip;
    }

    std::uint16_t port = 22;
    const std::wstring port_text = Environment(L"SUTTY_TEST_SSH_PORT");
    if (!port_text.empty() && !ParsePort(port_text, &port)) {
        *reason = "invalid SUTTY_TEST_SSH_PORT";
        return ConfigResult::kInvalid;
    }

    config->endpoint.host = host;
    config->endpoint.port = port;
    config->endpoint.user = user;
    config->terminal.term = L"xterm-256color";
    config->auth.method = sutty::ssh::SshAuthMethod::kPublicKey;
    config->auth.private_key_path = key;
    config->auth.public_key_path =
        Environment(L"SUTTY_TEST_SSH_KEY_PUB");
    config->auth.passphrase =
        Environment(L"SUTTY_TEST_SSH_KEY_PASSPHRASE");
    return ConfigResult::kOk;
}

void PumpOnce() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
        if (message.message == WM_QUIT) {
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

template <typename Predicate>
bool WaitFor(HWND hwnd, Predicate predicate, unsigned timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if (predicate()) {
            return true;
        }
        if (hwnd == nullptr || IsWindow(hwnd) == FALSE ||
            GetTickCount64() >= deadline) {
            return false;
        }
        PumpOnce();
        Sleep(5);
    }
}

bool SnapshotContains(const AppWindow& window, std::wstring_view needle) {
    const auto& snapshot = window.text_snapshot_for_testing();
    std::wstring text;
    for (const auto& row : snapshot.rows) {
        for (const auto& cell : row.cells) {
            text += cell.cluster;
        }
        text.push_back(L'\n');
    }
    return text.find(needle) != std::wstring::npos;
}

bool SnapshotHasVimTildeRows(const AppWindow& window) {
    const auto& rows = window.text_snapshot_for_testing().rows;
    std::size_t tilde_rows = 0;
    for (const auto& row : rows) {
        std::wstring text;
        for (const auto& cell : row.cells) {
            text += cell.cluster;
        }
        while (!text.empty() && (text.back() == L' ' || text.back() == L'\t')) {
            text.pop_back();
        }
        if (text == L"~") {
            ++tilde_rows;
        }
    }
    return tilde_rows >= 3;
}

void SendText(HWND hwnd, std::string_view text) {
    for (const char value : text) {
        SendMessageW(hwnd, WM_CHAR, static_cast<WPARAM>(
                                 static_cast<unsigned char>(value)),
                     1);
    }
}

const TextCell* FindCellContaining(const AppWindow& window,
                                   std::wstring_view needle) {
    const auto& rows = window.text_snapshot_for_testing().rows;
    for (auto row_it = rows.rbegin(); row_it != rows.rend(); ++row_it) {
        std::wstring text;
        std::vector<const TextCell*> cells;
        for (const auto& cell : row_it->cells) {
            text += cell.cluster;
            for (unsigned i = 0; i < cell.width_cells; ++i) {
                cells.push_back(&cell);
            }
        }
        const std::size_t at = text.rfind(needle);
        if (at != std::wstring::npos && at < cells.size()) {
            return cells[at];
        }
    }
    return nullptr;
}

bool ColourNear(const D2D1_COLOR_F& colour, int red, int green, int blue,
                int tolerance) {
    const auto close_enough = [tolerance](float value, int expected) {
        return std::fabs(value * 255.0f - static_cast<float>(expected)) <=
               static_cast<float>(tolerance);
    };
    return close_enough(colour.r, red) && close_enough(colour.g, green) &&
           close_enough(colour.b, blue);
}

bool WaitForCellBackground(AppWindow& window, std::wstring_view marker, int red,
                           int green, int blue, unsigned timeout_ms) {
    const bool matched = WaitFor(
        window.hwnd(),
        [&window, marker, red, green, blue] {
            const TextCell* cell = FindCellContaining(window, marker);
            return cell != nullptr && cell->background_set &&
                   ColourNear(cell->background, red, green, blue, 8);
        },
        timeout_ms);
    if (!matched) {
        const TextCell* cell = FindCellContaining(window, marker);
        if (cell == nullptr) {
            std::printf("tui_cell marker=%ls missing\n",
                        std::wstring(marker).c_str());
        } else {
            std::printf(
                "tui_cell marker=%ls bg_set=%d bg=%.0f/%.0f/%.0f "
                "fg=%.0f/%.0f/%.0f\n",
                std::wstring(marker).c_str(), cell->background_set ? 1 : 0,
                cell->background.r * 255.0f, cell->background.g * 255.0f,
                cell->background.b * 255.0f, cell->color.r * 255.0f,
                cell->color.g * 255.0f, cell->color.b * 255.0f);
        }
    }
    return matched;
}

bool SystemHighContrastActive() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
           (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

std::size_t CountBackgroundCells(const AppWindow& window) {
    std::size_t count = 0;
    for (const auto& row : window.text_snapshot_for_testing().rows) {
        for (const auto& cell : row.cells) {
            if (cell.background_set) {
                ++count;
            }
        }
    }
    return count;
}

std::size_t CountColouredTextCells(const AppWindow& window) {
    std::size_t count = 0;
    for (const auto& row : window.text_snapshot_for_testing().rows) {
        for (const auto& cell : row.cells) {
            if (!cell.cluster.empty() && cell.cluster != L" " &&
                !ColourNear(cell.color, 226, 231, 238, 6)) {
                ++count;
            }
        }
    }
    return count;
}

// Saves the visible window rectangle, including the title bar, while the real
// TUI application owns the alternate screen. This is evidence, not a product
// rendering path; a black lock-screen capture is reported rather than hidden.
bool SaveWindowScreenshot(HWND hwnd, const std::wstring& path,
                          unsigned* non_black_pixels) {
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    RedrawWindow(hwnd, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    UpdateWindow(hwnd);
    // D2D presents on its own schedule; a visible window can still expose the
    // previous frame for a few hundred milliseconds.
    Sleep(1500);
    RECT rect{};
    if (GetClientRect(hwnd, &rect) == FALSE) {
        return false;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    info.bmiHeader.biSizeImage =
        static_cast<DWORD>(width) * static_cast<DWORD>(height) * 4;

    void* bits = nullptr;
    HBITMAP bitmap =
        CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    POINT origin{0, 0};
    ClientToScreen(hwnd, &origin);
    // GetDC(hwnd) exposes the GDI window surface, which can lag behind the
    // D2D swap chain. Capture the interactive desktop pixels instead.
    HDC screen = GetDC(nullptr);
    HDC memory = screen != nullptr ? CreateCompatibleDC(screen) : nullptr;
    if (bitmap == nullptr || bits == nullptr || screen == nullptr ||
        memory == nullptr) {
        std::printf("tui_shot stage=alloc error=%lu\n", GetLastError());
        if (memory != nullptr) {
            DeleteDC(memory);
        }
        if (screen != nullptr) {
            ReleaseDC(nullptr, screen);
        }
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        return false;
    }
    HGDIOBJ previous = SelectObject(memory, bitmap);
    BOOL copied =
        BitBlt(memory, 0, 0, width, height, screen, origin.x, origin.y, SRCCOPY);
    if (!copied) {
        // VIX may launch the harness on a desktop whose window DC cannot be
        // read. WM_PRINT still gives the app a chance to paint off-screen.
        copied = PrintWindow(hwnd, memory, 0);
        if (!copied) {
            std::printf("tui_shot stage=bitblt error=%lu size=%dx%d\n",
                        GetLastError(), width, height);
        }
    }
    if (previous != nullptr) {
        SelectObject(memory, previous);
    }
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);

    unsigned non_black = 0;
    const auto* pixels = static_cast<const std::uint32_t*>(bits);
    for (int i = 0; i < width * height; ++i) {
        if ((pixels[i] & 0x00ffffffu) != 0) {
            ++non_black;
        }
    }

    bool saved = copied != FALSE;
    if (saved) {
        BITMAPFILEHEADER file_header{};
        file_header.bfType = 0x4d42;
        file_header.bfOffBits =
            sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        BITMAPINFOHEADER header = info.bmiHeader;
        std::FILE* file = nullptr;
        saved = _wfopen_s(&file, path.c_str(), L"wb") == 0 &&
                file != nullptr &&
                std::fwrite(&file_header, sizeof(file_header), 1, file) == 1 &&
                std::fwrite(&header, sizeof(header), 1, file) == 1 &&
                std::fwrite(bits, 1, info.bmiHeader.biSizeImage, file) ==
                    info.bmiHeader.biSizeImage;
        if (file != nullptr) {
            std::fclose(file);
        }
        if (!saved) {
            std::printf("tui_shot stage=write error=%d\n", errno);
        }
    }
    DeleteObject(bitmap);
    if (non_black_pixels != nullptr) {
        *non_black_pixels = non_black;
    }
    return saved;
}

void PrintSnapshot(const AppWindow& window);

unsigned TuiHoldMs() {
    const std::wstring text = Environment(L"SUTTY_TEST_TUI_HOLD_MS");
    if (text.empty()) {
        return 0;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || value > 300000ul) {
        return 0;
    }
    return static_cast<unsigned>(value);
}

void HoldVisibleWindow(AppWindow& window, const wchar_t* stage, unsigned hold_ms) {
    if (hold_ms == 0) {
        return;
    }
    const std::wstring wanted = Environment(L"SUTTY_TEST_TUI_HOLD_STAGE");
    if (!wanted.empty() && wanted != stage) {
        return;
    }
    // VIX captures the guest desktop; the hidden harness window must be
    // visible for that capture. The hold is test-only and never on by default.
    ShowWindow(window.hwnd(), SW_SHOWNORMAL);
    SetForegroundWindow(window.hwnd());
    UpdateWindow(window.hwnd());
    // Keep the UI thread alive during the screenshot hold. Sleeping here would
    // block WM_PAINT and WM_SETTINGCHANGE, making the app look unresponsive and
    // preventing a live high-contrast switch from being observed.
    const DWORD deadline = GetTickCount() + hold_ms;
    while (static_cast<LONG>(GetTickCount() - deadline) < 0) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                return;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(10);
    }
}

bool RunTuiMatrix(AppWindow& window) {
    const std::wstring shot_dir = Environment(L"SUTTY_TEST_TUI_SHOT_DIR");
    const unsigned hold_ms = TuiHoldMs();
    const auto shot_path = [&shot_dir](const wchar_t* name) {
        if (shot_dir.empty()) {
            return std::wstring{};
        }
        return shot_dir + L"\\" + name;
    };

    SendText(window.hwnd(), "clear\r");
    Sleep(300);

    SendText(window.hwnd(),
             "printf '\\033[41mSUTTY_ANSI\\033[0m "
             "\\033[48;5;196mSUTTY_CUBE\\033[0m "
             "\\033[48;2;10;20;30mSUTTY_RGB\\033[0m\\n'\r");
    const bool ansi =
        WaitForCellBackground(window, L"SUTTY_ANSI", 128, 0, 0, 12000);
    const bool cube =
        WaitForCellBackground(window, L"SUTTY_CUBE", 255, 0, 0, 12000);
    const bool rgb =
        WaitForCellBackground(window, L"SUTTY_RGB", 10, 20, 30, 12000);

    // Reverse video follows the effective system palette. Under Win7 high
    // contrast the default background becomes COLOR_WINDOWTEXT (white in the
    // black theme), not sutty's normal dark-theme paper.
    const bool high_contrast = SystemHighContrastActive();
    const int reverse_r = high_contrast ? GetRValue(GetSysColor(COLOR_WINDOWTEXT)) : 226;
    const int reverse_g = high_contrast ? GetGValue(GetSysColor(COLOR_WINDOWTEXT)) : 231;
    const int reverse_b = high_contrast ? GetBValue(GetSysColor(COLOR_WINDOWTEXT)) : 238;

    SendText(window.hwnd(), "printf '\\033[7mSUTTY_REV\\033[0m\\n'\r");
    const bool reverse =
        WaitForCellBackground(window, L"SUTTY_REV", reverse_r, reverse_g,
                             reverse_b, 12000);

    // Leave DECSCNM on so the published frame carries the global flag. Reset
    // SGR first so shell/readline colour state cannot mask the default cell.
    SendText(window.hwnd(),
             "printf '\\033[?5h\\033[0mSUTTY_GLB'; sleep 3\r");
    const bool global_flag = WaitFor(
        window.hwnd(),
        [&window] { return window.screen_reverse_for_testing(); }, 12000);
    const bool global =
        global_flag &&
        WaitForCellBackground(window, L"SUTTY_GLB", reverse_r, reverse_g,
                              reverse_b, 12000);
    if (!global_flag) {
        std::printf("tui_global flag=0\n");
    }
    if (!global) {
        std::printf("tui_global flag=%d source_bg_type=%d source_rev=%d\n",
                    global_flag ? 1 : 0,
                    window.screen_background_type_for_testing(L"SUTTY_GLB"),
                    window.screen_cell_reverse_for_testing(L"SUTTY_GLB"));
        const auto& rows = window.text_snapshot_for_testing().rows;
        for (std::size_t row = 0; row < rows.size(); ++row) {
            std::wstring text;
            for (const auto& cell : rows[row].cells) {
                text += cell.cluster;
            }
            const std::size_t at = text.find(L"SUTTY_GLB");
            if (at != std::wstring::npos) {
                const auto& cell = rows[row].cells[at];
                std::printf(
                    "tui_global_text row=%zu col=%zu set=%d bg=%.0f/%.0f/%.0f\n",
                    row, at, cell.background_set ? 1 : 0,
                    cell.background.r * 255.0f, cell.background.g * 255.0f,
                    cell.background.b * 255.0f);
            }
        }
        PrintSnapshot(window);
    }
    SendText(window.hwnd(), "printf '\\033[?5l\\n'\r");
    Sleep(300);

    bool cursor = true;
    const std::pair<const char*, std::uint8_t> cursor_cases[] = {
        {"printf '\\033[4 q'\r", 2},
        {"printf '\\033[6 q'\r", 3},
        {"printf '\\033[1 q'\r", 1},
    };
    for (const auto& test : cursor_cases) {
        SendText(window.hwnd(), test.first);
        cursor = cursor &&
                 WaitFor(
                     window.hwnd(),
                     [&window, shape = test.second] {
                         return window.cursor_shape_for_testing() == shape;
                     },
                     4000);
    }
    SendText(window.hwnd(), "printf '\\033[1 q\\n'\r");

    SendText(window.hwnd(),
             "printf 'SUTTY_VIM_MARK line one\\nsecond line\\n' "
             "> /tmp/sutty_p3_04c2.txt\r");
    Sleep(400);
    SendText(window.hwnd(),
             "LC_ALL=C vim -u NONE -N -c 'set t_Co=256' -c 'syntax on' "
             "-c 'colorscheme evening' /tmp/sutty_p3_04c2.txt\r");
    const bool vim_visible =
        WaitFor(window.hwnd(),
                [&window] {
                    return SnapshotContains(window, L"SUTTY_VIM_MARK") &&
                           SnapshotHasVimTildeRows(window);
                },
                15000);
    // The shell echoes the command line before vim repaints. Wait for the
    // evening colorscheme's background cells, then give D2D one paint cycle.
    Sleep(1500);
    HoldVisibleWindow(window, L"vim", hold_ms);
    const std::size_t vim_backgrounds = CountBackgroundCells(window);
    const std::size_t vim_colours = CountColouredTextCells(window);
    unsigned vim_shot_pixels = 0;
    const std::wstring vim_shot = shot_path(L"vim-colors.bmp");
    const bool vim_shot_ok =
        !vim_shot.empty() &&
        SaveWindowScreenshot(window.hwnd(), vim_shot, &vim_shot_pixels);
    const bool vim_ok =
        vim_visible && (vim_backgrounds >= 1 || vim_colours >= 3);
    if (vim_visible) {
        // Vim is already in normal mode; send the quit command directly. An
        // extra ESC here can be consumed as the register-prefix quote and leave
        // vim running, which then swallows the htop command.
        SendText(window.hwnd(), ":q!\r");
        Sleep(800);
    }

    SendText(window.hwnd(), "htop\r");
    const bool htop_visible =
        WaitFor(window.hwnd(),
                [&window] { return SnapshotContains(window, L"F3Search"); },
                15000);
    Sleep(900);
    HoldVisibleWindow(window, L"htop", hold_ms);
    const std::size_t htop_backgrounds = CountBackgroundCells(window);
    unsigned htop_shot_pixels = 0;
    const std::wstring htop_shot = shot_path(L"htop-colors.bmp");
    const bool htop_shot_ok =
        !htop_shot.empty() &&
        SaveWindowScreenshot(window.hwnd(), htop_shot, &htop_shot_pixels);
    const bool htop_ok = htop_visible && htop_backgrounds >= 8;
    if (htop_visible) {
        SendText(window.hwnd(), "q");
        Sleep(600);
    }

    const bool ok = ansi && cube && rgb && reverse && global && cursor &&
                    vim_ok && htop_ok && vim_shot_ok && htop_shot_ok;
    std::printf(
        "app_window_real_session tui=1 ansi=%d cube=%d rgb=%d rev=%d "
        "global=%d cursor=%d vim=%d vim_bg=%zu vim_fg=%zu htop=%d "
        "htop_bg=%zu shot_vim=%d shot_vim_pixels=%u shot_htop=%d "
        "shot_htop_pixels=%u exit=%d\n",
        ansi ? 1 : 0, cube ? 1 : 0, rgb ? 1 : 0, reverse ? 1 : 0,
        global ? 1 : 0, cursor ? 1 : 0, vim_ok ? 1 : 0, vim_backgrounds,
        vim_colours, htop_ok ? 1 : 0, htop_backgrounds,
        vim_shot_ok ? 1 : 0, vim_shot_pixels, htop_shot_ok ? 1 : 0,
        htop_shot_pixels, ok ? 0 : 1);
    return ok;
}

void PrintStatus(const AppWindow& window) {
    const std::string status = Narrow(window.status_text_for_testing());
    std::printf("app_window_real_session status=%s\n", status.c_str());
}

void PrintSnapshot(const AppWindow& window) {
    const auto& snapshot = window.text_snapshot_for_testing();
    std::wstring text;
    for (const auto& row : snapshot.rows) {
        for (const auto& cell : row.cells) {
            text += cell.cluster;
        }
        text.push_back(L'\n');
    }
    std::printf("app_window_real_session snapshot_begin\n%s\nsnapshot_end\n",
                Narrow(text).c_str());
}

void StopWindow(HWND hwnd) {
    if (hwnd != nullptr && IsWindow(hwnd) != FALSE) {
        DestroyWindow(hwnd);
    }
}

// P3-03c-3: VIX cannot inject interactive-desktop clicks and the hidden
// harness window would leave a real MessageBoxW unanswered, so a process
// watchdog thread clicks the real "#32770" "sutty" dialog. The production
// prompt stays on the code path instead of the suppressed test seam.
class PasteDialogWatchdog final {
public:
    PasteDialogWatchdog() = default;
    ~PasteDialogWatchdog() noexcept { stop(); }
    PasteDialogWatchdog(const PasteDialogWatchdog&) = delete;
    PasteDialogWatchdog& operator=(const PasteDialogWatchdog&) = delete;

    // Click mode: find the paste confirmation dialog and click |answer|
    // (IDYES or IDNO).
    void arm_click(int answer, unsigned timeout_ms) noexcept {
        start(answer, timeout_ms, false);
    }

    // Observe mode: expect no dialog; if one appears anyway, click No so the
    // harness fails a normal assertion instead of hanging in the modal loop.
    void arm_observe(unsigned timeout_ms) noexcept {
        start(IDNO, timeout_ms, true);
    }

    void stop() noexcept {
        if (thread_ == nullptr) {
            return;
        }
        InterlockedExchange(&stop_flag_, 1);
        WaitForSingleObject(thread_, 5000);
        CloseHandle(thread_);
        thread_ = nullptr;
    }

    bool clicked() const noexcept { return clicked_; }
    bool seen() const noexcept { return seen_; }

private:
    static DWORD WINAPI ThreadProc(LPVOID param) noexcept {
        auto* self = static_cast<PasteDialogWatchdog*>(param);
        const ULONGLONG deadline = GetTickCount64() + self->timeout_ms_;
        for (;;) {
            const HWND box = FindWindowW(L"#32770", L"sutty");
            if (box != nullptr) {
                self->seen_ = true;
                ClickButton(box, self->answer_);
                if (!self->observe_only_) {
                    self->clicked_ = true;
                }
                return 0;
            }
            if (self->stop_flag_ != 0 || GetTickCount64() >= deadline) {
                return 0;
            }
            Sleep(5);
        }
    }

    static void ClickButton(HWND box, int id) noexcept {
        const HWND button = GetDlgItem(box, id);
        if (button != nullptr) {
            PostMessageW(button, BM_CLICK, 0, 0);
        } else {
            PostMessageW(box, WM_COMMAND, static_cast<WPARAM>(id), 0);
        }
    }

    void start(int answer, unsigned timeout_ms, bool observe_only) noexcept {
        stop();
        answer_ = answer;
        timeout_ms_ = timeout_ms;
        observe_only_ = observe_only;
        stop_flag_ = 0;
        clicked_ = false;
        seen_ = false;
        thread_ = CreateThread(nullptr, 0, &PasteDialogWatchdog::ThreadProc,
                               this, 0, nullptr);
    }

    HANDLE thread_ = nullptr;
    int answer_ = IDNO;
    unsigned timeout_ms_ = 0;
    volatile LONG stop_flag_ = 0;
    bool observe_only_ = false;
    bool clicked_ = false;
    bool seen_ = false;
};

void TriggerPaste(HWND hwnd) noexcept {
    SendMessageW(hwnd, WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0),
                 0);
}

bool StatusMentions(const AppWindow& window, const wchar_t* text) {
    const std::wstring status = window.status_text_for_testing();
    return status.find(text) != std::wstring::npos;
}

bool SendAndWaitForMarker(AppWindow& window, const char* command,
                          const wchar_t* marker, unsigned timeout_ms) {
    SendText(window.hwnd(), command);
    return WaitFor(
        window.hwnd(),
        [&window, marker] { return SnapshotContains(window, marker); },
        timeout_ms);
}

// P3-03c-3: real MessageBoxW Yes/No click matrix for the paste prompt. Runs
// the production confirmation path (no test seam) with a real clipboard and a
// real SSH session; the watchdog clicks the actual dialog buttons.
int RunPasteDialogMatrix(sutty::ssh::SshSessionConfig config) {
    std::wstring clipboard_error;
    RealClipboardScope clipboard_scope;
    sutty::Win32Clipboard writer;
    if (!clipboard_scope.Capture(&clipboard_error)) {
        std::printf("app_window_real_session paste_dialog=1 capture=0 "
                    "detail=%s exit=1\n",
                    Narrow(clipboard_error).c_str());
        return 1;
    }

    auto window_clipboard = std::make_unique<sutty::Win32Clipboard>();
    AppWindow window(GetModuleHandleW(nullptr),
                     sutty::win32::DpiMetrics{96, 96}, false,
                     std::move(window_clipboard));
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_real_session paste_dialog=1 create=0 exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_host_key_prompt_calls = 0;

    sutty::session::SessionError start_error;
    if (!window.StartSession(std::move(config), &start_error)) {
        std::printf("app_window_real_session paste_dialog=1 start=0 code=%d "
                    "detail=%s exit=1\n",
                    static_cast<int>(start_error.code),
                    Narrow(start_error.detail).c_str());
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }

    const bool window_ready = WaitFor(
        window.hwnd(),
        [&window] { return window.has_received_screen_snapshot_for_testing(); },
        20000);
    SendText(window.hwnd(), "printf 'SUTTY_PD_%s\\n' READY\r");
    const bool shell_ready = window_ready && WaitFor(
        window.hwnd(),
        [&window] { return SnapshotContains(window, L"SUTTY_PD_READY"); },
        15000);
    if (!shell_ready) {
        PrintStatus(window);
        PrintSnapshot(window);
        std::printf("app_window_real_session paste_dialog=1 ready=0 exit=1\n");
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }

    // Case A: bash 5.1 enables bracketed paste by default, so a two-line
    // paste shows the real dialog, Yes wraps it in ESC[200~/201~, and the
    // bytes land in the readline buffer as literal lines; the harness then
    // submits the buffer with Enter like a user reviewing the paste.
    bool a_yes = false;
    {
        const std::wstring payload =
            L"printf 'SUTTY_PD_%s\\n' A_OK\r\n"
            L"printf 'SUTTY_PD_%s\\n' A2_OK\r\n";
        if (!writer.WriteText(nullptr, payload, &clipboard_error)) {
            std::printf("app_window_real_session paste_dialog=1 a_write=0 "
                        "detail=%s exit=1\n",
                        Narrow(clipboard_error).c_str());
            StopWindow(window.hwnd());
            PumpOnce();
            return 1;
        }
        PasteDialogWatchdog watchdog;
        watchdog.arm_click(IDYES, 15000);
        TriggerPaste(window.hwnd());
        const bool clicked = watchdog.clicked();
        watchdog.stop();
        const bool echoed =
            clicked && WaitFor(window.hwnd(),
                               [&window] {
                                   return SnapshotContains(window, L"A2_OK");
                               },
                               5000);
        SendText(window.hwnd(), "\r");
        a_yes = echoed &&
                WaitFor(window.hwnd(),
                        [&window] {
                            return SnapshotContains(window, L"SUTTY_PD_A_OK");
                        },
                        10000) &&
                WaitFor(window.hwnd(),
                        [&window] {
                            return SnapshotContains(window, L"SUTTY_PD_A2_OK");
                        },
                        10000);
        if (!a_yes) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
    }

    // Case B: clicking No sends zero bytes and reports "paste cancelled".
    bool b_no = false;
    {
        const std::wstring payload =
            L"printf 'SUTTY_PD_%s\\n' B_NEVER\r\n"
            L"printf 'SUTTY_PD_%s\\n' B2_NEVER\r\n";
        if (!writer.WriteText(nullptr, payload, &clipboard_error)) {
            std::printf("app_window_real_session paste_dialog=1 b_write=0 "
                        "detail=%s exit=1\n",
                        Narrow(clipboard_error).c_str());
            StopWindow(window.hwnd());
            PumpOnce();
            return 1;
        }
        PasteDialogWatchdog watchdog;
        watchdog.arm_click(IDNO, 15000);
        TriggerPaste(window.hwnd());
        const bool clicked = watchdog.clicked();
        watchdog.stop();
        const bool never_sent =
            !WaitFor(window.hwnd(),
                     [&window] {
                         return SnapshotContains(window, L"SUTTY_PD_B_NEVER");
                     },
                     2500) &&
            !WaitFor(window.hwnd(),
                     [&window] {
                         return SnapshotContains(window, L"SUTTY_PD_B2_NEVER");
                     },
                     2500);
        const bool alive = SendAndWaitForMarker(
            window, "printf 'SUTTY_PD_%s\\n' B_ALIVE\r", L"SUTTY_PD_B_ALIVE",
            10000);
        b_no = clicked && never_sent && alive &&
               window.paste_cancelled_for_testing() &&
               StatusMentions(window, L"paste cancelled");
        if (!b_no) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
    }

    // Case C: bash 5.1 keeps bracketed paste on, where a lone control
    // character is literal payload and must not prompt (D4). Turn readline
    // bracketed paste off first so the ESC line hits the non-bracketed rule:
    // the real dialog must appear and No cancels with zero bytes.
    bool c_no = false;
    {
        const bool bind_off = SendAndWaitForMarker(
            window, "bind 'set enable-bracketed-paste off'\r",
            L"enable-bracketed-paste", 10000);
        const bool c_ready =
            bind_off && SendAndWaitForMarker(
                            window, "printf 'SUTTY_PD_%s\\n' C_READY\r",
                            L"SUTTY_PD_C_READY", 10000);
        const std::wstring payload = L"printf 'SUTTY_PD_%s\\n' C_NEVER\x1b";
        if (!writer.WriteText(nullptr, payload, &clipboard_error)) {
            std::printf("app_window_real_session paste_dialog=1 c_write=0 "
                        "detail=%s exit=1\n",
                        Narrow(clipboard_error).c_str());
            StopWindow(window.hwnd());
            PumpOnce();
            return 1;
        }
        PasteDialogWatchdog watchdog;
        watchdog.arm_click(IDNO, 15000);
        TriggerPaste(window.hwnd());
        const bool clicked = c_ready && watchdog.clicked();
        watchdog.stop();
        const bool never_sent = !WaitFor(
            window.hwnd(),
            [&window] { return SnapshotContains(window, L"SUTTY_PD_C_NEVER"); },
            2500);
        const bool alive = SendAndWaitForMarker(
            window, "printf 'SUTTY_PD_%s\\n' C_ALIVE\r", L"SUTTY_PD_C_ALIVE",
            10000);
        c_no = c_ready && clicked && never_sent && alive &&
               window.paste_cancelled_for_testing();
        if (!c_no) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
    }

    // Case D/E: inside vim (bracketed paste enabled by the remote) a
    // multi-line paste still prompts and Yes sends it into the buffer; a
    // single-line control-character paste must not prompt at all.
    bool d_vim = false;
    bool e_bracket = false;
    {
        SendText(window.hwnd(),
                 "rm -f /tmp/sutty_pd_vim.txt /tmp/.sutty_pd_vim.txt.swp\r");
        const bool rm_done = SendAndWaitForMarker(
            window, "printf 'SUTTY_PD_%s\\n' RM_DONE\r", L"SUTTY_PD_RM_DONE",
            10000);
        SendText(window.hwnd(), "LC_ALL=C vim /tmp/sutty_pd_vim.txt\r");
        // Ubuntu's vim 8.2 shows "[New]" (not "[New File]") under LC_ALL=C.
        const bool vim_started = rm_done && WaitFor(
            window.hwnd(),
            [&window] { return SnapshotContains(window, L"[New"); },
            10000);
        SendText(window.hwnd(), "i");
        const bool vim_insert = vim_started && WaitFor(
            window.hwnd(),
            [&window] { return SnapshotContains(window, L"-- INSERT --"); },
            5000);

        bool d_clicked = false;
        bool d_buffer = false;
        bool e_visible = false;
        bool e_no_dialog = false;
        bool d_saved = false;
        bool d_grep = false;
        bool e_grep = false;
        if (vim_insert) {
            const std::wstring d_payload =
                L"SUTTY_PD_D_LINE1\r\n"
                L"SUTTY_PD_D_LINE2\r\n";
            if (writer.WriteText(nullptr, d_payload, &clipboard_error)) {
                PasteDialogWatchdog watchdog;
                watchdog.arm_click(IDYES, 15000);
                TriggerPaste(window.hwnd());
                d_clicked = watchdog.clicked();
                watchdog.stop();
                d_buffer = d_clicked &&
                           WaitFor(window.hwnd(),
                                   [&window] {
                                       return SnapshotContains(
                                           window, L"SUTTY_PD_D_LINE1");
                                   },
                                   5000) &&
                           WaitFor(window.hwnd(),
                                   [&window] {
                                       return SnapshotContains(
                                           window, L"SUTTY_PD_D_LINE2");
                                   },
                                   5000);
            }

            if (d_buffer) {
                const std::wstring e_payload = L"SUTTY_PD_E_LINE\x1bX";
                if (writer.WriteText(nullptr, e_payload, &clipboard_error)) {
                    PasteDialogWatchdog observer;
                    observer.arm_observe(8000);
                    TriggerPaste(window.hwnd());
                    e_visible = WaitFor(
                        window.hwnd(),
                        [&window] {
                            return SnapshotContains(window, L"SUTTY_PD_E_LINE");
                        },
                        5000);
                    observer.stop();
                    e_no_dialog = !observer.seen();
                }
            }

            // Esc has no VK_ESCAPE mapping in MapSessionKey; the real path
            // for control characters is WM_CHAR (see app_window.cpp
            // HandleSessionChar). Send 0x1b as WM_CHAR to leave vim's
            // insert mode.
            SendText(window.hwnd(), "\x1b");
            SendText(window.hwnd(), ":wq\r");
            const bool vim_exited = WaitFor(
                window.hwnd(),
                [&window] {
                    return SnapshotContains(window, L"LC_ALL=C vim");
                },
                10000);
            SendText(window.hwnd(), "printf 'SUTTY_PD_%s\\n' VIM_CLOSED\r");
            d_saved = vim_exited && WaitFor(
                window.hwnd(),
                [&window] {
                    return SnapshotContains(window, L"SUTTY_PD_VIM_CLOSED");
                },
                10000);
            if (d_saved) {
                SendText(window.hwnd(),
                         "test \"$(grep -c SUTTY_PD_D_LINE "
                         "/tmp/sutty_pd_vim.txt)\" = \"2\" && printf "
                         "'SUTTY_PD_%s\\n' D_GREP_OK\r");
                d_grep = WaitFor(
                    window.hwnd(),
                    [&window] {
                        return SnapshotContains(window, L"SUTTY_PD_D_GREP_OK");
                    },
                    10000);
            }
            if (d_grep && e_visible) {
                SendText(window.hwnd(),
                         "grep -q SUTTY_PD_E_LINE /tmp/sutty_pd_vim.txt && "
                         "printf 'SUTTY_PD_%s\\n' E_GREP_OK\r");
                e_grep = WaitFor(
                    window.hwnd(),
                    [&window] {
                        return SnapshotContains(window, L"SUTTY_PD_E_GREP_OK");
                    },
                    10000);
            }
        }
        d_vim = vim_insert && d_clicked && d_buffer && d_saved && d_grep;
        e_bracket = d_vim && e_visible && e_no_dialog && e_grep;
        if (!d_vim || !e_bracket) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
    }

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const bool close_ok = WaitFor(
        window.hwnd(), [&window] { return IsWindow(window.hwnd()) == FALSE; },
        10000);
    if (!close_ok) {
        StopWindow(window.hwnd());
        PumpOnce();
    }
    const bool restore_ok = clipboard_scope.Restore(&clipboard_error);
    const bool host_key_ok = g_host_key_prompt_calls == 1;

    const bool pass = shell_ready && a_yes && b_no && c_no && d_vim &&
                      e_bracket && close_ok && restore_ok && host_key_ok;
    std::printf(
        "app_window_real_session paste_dialog=1 ready=%d a_yes=%d b_no=%d "
        "c_esc_no=%d d_vim=%d e_bracket=%d close=%d restore=%s host_key=%d "
        "exit=%d\n",
        shell_ready ? 1 : 0, a_yes ? 1 : 0, b_no ? 1 : 0, c_no ? 1 : 0,
        d_vim ? 1 : 0, e_bracket ? 1 : 0, close_ok ? 1 : 0,
        restore_ok ? "ok" : "failed", host_key_ok ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}

int RunSoakHold(sutty::ssh::SshSessionConfig config) {
    int seconds = 60;
    const std::wstring seconds_text =
        Environment(L"SUTTY_TEST_SOAK_HOLD_SECONDS");
    if (!seconds_text.empty()) {
        try {
            seconds = std::stoi(seconds_text);
        } catch (...) {
            seconds = 0;
        }
    }
    if (seconds <= 0 || seconds > 7200) {
        std::printf("soak_hold config=invalid seconds=%d exit=1\n", seconds);
        return 1;
    }

    AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
        std::make_unique<MarkerClipboard>(L""));
    if (!window.Create(SW_SHOWNORMAL)) {
        std::printf("soak_hold create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);

    sutty::session::SessionError start_error;
    if (!window.StartSession(std::move(config), &start_error)) {
        std::printf("soak_hold start=failed code=%d detail=%s exit=1\n",
                    static_cast<int>(start_error.code),
                    Narrow(start_error.detail).c_str());
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }

    const bool window_ready = WaitFor(
        window.hwnd(),
        [&window] {
            return window.has_received_screen_snapshot_for_testing();
        },
        20000);
    if (!window_ready) {
        std::printf("soak_hold ready=0 exit=1\n");
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }

    std::printf("soak_hold ready pid=%lu seconds=%d\n",
                static_cast<unsigned long>(GetCurrentProcessId()), seconds);
    std::fflush(stdout);
    const ULONGLONG started = GetTickCount64();
    const ULONGLONG duration_ms =
        static_cast<ULONGLONG>(seconds) * 1000ULL;
    while (GetTickCount64() - started < duration_ms) {
        PumpOnce();
        Sleep(10);
    }

    std::printf("soak_hold done elapsed_ms=%llu exit=0\n",
                static_cast<unsigned long long>(GetTickCount64() - started));
    std::fflush(stdout);
    StopWindow(window.hwnd());
    PumpOnce();
    return 0;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    const sutty::test::ProcessResourceSample resource_start =
        sutty::test::SampleProcessResources();

    if (EnvironmentFlag(L"SUTTY_TEST_CLIPBOARD_GUARD_SELFTEST")) {
        return RunClipboardGuardSelfTest();
    }
    const std::wstring clipboard_seed =
        Environment(L"SUTTY_TEST_CLIPBOARD_SEED");
    if (!clipboard_seed.empty()) {
        return RunClipboardSeed(clipboard_seed);
    }
    if (EnvironmentFlag(L"SUTTY_TEST_CLIPBOARD_CLEAR")) {
        return RunClipboardClear();
    }
    if (EnvironmentFlag(L"SUTTY_TEST_CLIPBOARD_PROBE")) {
        return RunClipboardProbe();
    }

    sutty::ssh::SshSessionConfig config;
    std::string config_reason;
    const ConfigResult config_result = LoadConfig(&config, &config_reason);
    if (config_result == ConfigResult::kSkip) {
        // AUD-19: exit 77 matches SKIP_RETURN_CODE so CTest reports Skipped
        // instead of a fake PASS; never print exit=0 on the skip path.
        std::printf(
            "app_window_real_session skip=1 real=0 reason=missing_ssh_env\n");
        return 77;
    }
    if (config_result == ConfigResult::kInvalid) {
        std::printf("app_window_real_session real=0 config=%s exit=1\n",
                    config_reason.c_str());
        return 1;
    }

    // P3-07e-1: hold the real AppWindow + SSH session so soak.ps1 can drive
    // the same production terminal window without the connection dialog.
    if (EnvironmentFlag(L"SUTTY_TEST_SOAK_HOLD")) {
        return RunSoakHold(std::move(config));
    }

    // P3-03c-3: real MessageBoxW Yes/No click matrix for the paste prompt.
    // The watchdog clicks the actual dialog so the hidden harness window can
    // exercise the production confirmation path on the host and Win7.
    if (EnvironmentFlag(L"SUTTY_TEST_PASTE_DIALOG")) {
        return RunPasteDialogMatrix(std::move(config));
    }

    // P1-07c-3: fake is the default so host/CI never disturbs the user's
    // clipboard. Win7 acceptance opts into the real CF_UNICODETEXT adapter.
    const bool use_real_clipboard =
        EnvironmentFlag(L"SUTTY_TEST_REAL_CLIPBOARD");
    const bool run_real_search =
        EnvironmentFlag(L"SUTTY_TEST_REAL_SEARCH");
    const bool run_real_htop =
        EnvironmentFlag(L"SUTTY_TEST_REAL_HTOP");
    const bool run_real_tui =
        EnvironmentFlag(L"SUTTY_TEST_REAL_TUI");
    // P3-03c-2: a pasted trailing newline executes the command immediately,
    // and the paste-safety rule treats it as multi-line (it must be
    // confirmed). The acceptance harness therefore pastes the command text
    // without a trailing Enter and submits it explicitly, matching what a
    // user does after reviewing the paste.
    const std::wstring paste_command =
        L"printf 'SUTTY_C3_%s\\n' PASTE_OK";
    std::unique_ptr<sutty::Clipboard> clipboard;
    std::unique_ptr<sutty::Win32Clipboard> real_clipboard;
    RealClipboardScope real_clipboard_scope;
    MarkerClipboard* fake_clipboard = nullptr;
    bool clipboard_roundtrip = false;
    std::wstring clipboard_error;
    if (use_real_clipboard) {
        real_clipboard = std::make_unique<sutty::Win32Clipboard>();
        if (!real_clipboard_scope.Capture(&clipboard_error)) {
            std::printf(
                "app_window_real_session real=1 clipboard=real roundtrip=0 "
                "restore=save_failed detail=%s exit=1\n",
                Narrow(clipboard_error).c_str());
            return 1;
        }
        const bool write_ok =
            real_clipboard->WriteText(nullptr, paste_command, &clipboard_error);
        std::wstring read_back;
        const bool read_ok =
            write_ok &&
            real_clipboard->ReadText(nullptr, &read_back, &clipboard_error,
                                     64u * 1024u) ==
                sutty::ClipboardReadResult::kOk;
        clipboard_roundtrip =
            write_ok && read_ok && read_back == paste_command;
        if (!clipboard_roundtrip) {
            std::printf(
                "app_window_real_session real=1 clipboard=real roundtrip=0 "
                "detail=%s exit=1\n",
                Narrow(clipboard_error).c_str());
            return 1;
        }

        // P2-1/SUT-33: prove the real adapter rejects an oversized
        // CF_UNICODETEXT read and restores the marker for AppWindow.
        const std::wstring oversized(64u * 1024u + 1u, L'a');
        std::wstring oversized_read;
        const bool large_rejected =
            real_clipboard->WriteText(nullptr, oversized, &clipboard_error) &&
            real_clipboard->ReadText(nullptr, &oversized_read, &clipboard_error,
                                     64u * 1024u) ==
                sutty::ClipboardReadResult::kTooLarge &&
            oversized_read.empty();
        const bool marker_restored =
            large_rejected &&
            real_clipboard->WriteText(nullptr, paste_command, &clipboard_error);
        if (!marker_restored) {
            std::printf(
                "app_window_real_session real=1 clipboard=real roundtrip=1 "
                "large=0 detail=%s exit=1\n",
                Narrow(clipboard_error).c_str());
            return 1;
        }
        clipboard = std::move(real_clipboard);
    } else {
        auto fake = std::make_unique<MarkerClipboard>(paste_command);
        fake_clipboard = fake.get();
        clipboard = std::move(fake);
        clipboard_roundtrip = true;
    }

    const bool enable_d2d = Environment(L"SUTTY_TEST_D2D") == L"1";
    AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, enable_d2d,
        std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_real_session create=failed exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_host_key_prompt_calls = 0;

    sutty::session::SessionError start_error;
    if (!window.StartSession(std::move(config), &start_error)) {
        std::printf("app_window_real_session start=failed code=%d detail=%s "
                    "exit=1\n",
                    static_cast<int>(start_error.code),
                    Narrow(start_error.detail).c_str());
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }

    const bool window_ready = WaitFor(
        window.hwnd(),
        [&window] {
            return window.has_received_screen_snapshot_for_testing();
        },
        20000);
    if (!window_ready) {
        PrintStatus(window);
        std::printf("app_window_real_session real=1 window=0 input=0 "
                    "resize=0 close=0 exit=1\n");
        StopWindow(window.hwnd());
        PumpOnce();
        return 1;
    }
    const sutty::test::ProcessResourceSample resource_ready =
        sutty::test::SampleProcessResources();

    const std::string input_command = "printf 'SUTTY_B4_%s\\n' OUT_OK\r";
    SendText(window.hwnd(), input_command);
    const bool input_ok = WaitFor(
        window.hwnd(),
        [&window] { return SnapshotContains(window, L"SUTTY_B4_OUT_OK"); },
        15000);
    if (!input_ok) {
        PrintStatus(window);
    }

    const unsigned old_columns = window.grid_columns();
    const std::uint64_t old_generation =
        window.session_frame_generation_for_testing();
    RECT outer{};
    GetWindowRect(window.hwnd(), &outer);
    SetWindowPos(
        window.hwnd(), nullptr, 0, 0,
        outer.right - outer.left + 240, outer.bottom - outer.top,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    SendMessageW(window.hwnd(), WM_SIZE, SIZE_RESTORED, 0);

    const bool grid_changed = WaitFor(
        window.hwnd(),
        [&window, old_columns] { return window.grid_columns() > old_columns; },
        3000);
    const bool resize_frame = grid_changed && WaitFor(
        window.hwnd(),
        [&window, old_generation] {
            return window.session_grid_columns_for_testing() ==
                       window.grid_columns() &&
                   window.session_grid_rows_for_testing() ==
                       window.grid_rows() &&
                   window.session_frame_generation_for_testing() >
                       old_generation &&
                   window.has_screen_snapshot_for_testing();
        },
        10000);

    bool resize_ok = false;
    if (resize_frame) {
        SendText(window.hwnd(), "printf 'SUTTY_B4_%s\\n' RESIZE_OK\r");
        resize_ok = WaitFor(
            window.hwnd(),
            [&window] {
                return SnapshotContains(window, L"SUTTY_B4_RESIZE_OK");
            },
            15000);
    }
    if (!resize_ok) {
        PrintStatus(window);
    }

    SendMessageW(
        window.hwnd(), WM_COMMAND,
        MAKEWPARAM(static_cast<WORD>(sutty::CommandId::kEditPaste), 0), 0);
    SendText(window.hwnd(), "\r");
    bool paste_ok = WaitFor(
        window.hwnd(),
        [&window] { return SnapshotContains(window, L"SUTTY_C3_PASTE_OK"); },
        5000);
    if (!paste_ok) {
        PrintStatus(window);
        PrintSnapshot(window);
    }
    const bool clipboard_read =
        fake_clipboard == nullptr || fake_clipboard->read_calls() == 1;

    // P3-05a-3: real selection evidence. Visual spans only; clear immediately
    // after the hold so the search/TUI stages keep their own state.
    window.set_selection_spans_for_testing({SelectionSpan{5, 0, 30}});
    InvalidateRect(window.hwnd(), nullptr, FALSE);
    UpdateWindow(window.hwnd());
    std::printf("selection_hold_ms=%u\n", TuiHoldMs());
    HoldVisibleWindow(window, L"selection", TuiHoldMs());
    window.set_selection_spans_for_testing({});
    UpdateWindow(window.hwnd());

    // P3-01e-1: optional real-SSH search smoke after the baseline UI checks.
    // The 5,000-line payload forces history retention/reveal; the query targets
    // a line that is not visible at the live bottom.
    bool search_ok = true;
    const char* search_evidence = "skip";
    if (run_real_search) {
        SendText(window.hwnd(),
                 "seq -f 'SUTTY_SEARCH_%04g' 1 5000\r");
        const bool bulk_ready = WaitFor(
            window.hwnd(),
            [&window] {
                return SnapshotContains(window, L"SUTTY_SEARCH_5000");
            },
            30000);
        window.SetSessionModifiersForTesting(true, true);
        SendMessageW(window.hwnd(), WM_KEYDOWN, 'F', 0);
        window.ClearSessionModifiersForTesting();
        const bool opened = window.search_visible_for_testing();
        SendText(window.hwnd(), "SUTTY_SEARCH_4500");
        const bool matched = WaitFor(
            window.hwnd(),
            [&window] {
                return !window.search_pending_for_testing() &&
                       window.search_match_count_for_testing() >= 1 &&
                       window.search_span_count_for_testing() >= 1 &&
                       SnapshotContains(window, L"SUTTY_SEARCH_4500");
            },
            20000);
        search_ok = bulk_ready && opened && matched &&
                    window.search_query_for_testing() ==
                        L"SUTTY_SEARCH_4500";
        search_evidence = search_ok ? "ok" : "fail";
        if (!search_ok) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
        if (matched) {
            // Real high-contrast search-bar evidence: keep the UI thread alive
            // while VIX captures the visible search state.
            HoldVisibleWindow(window, L"search", TuiHoldMs());
        }
        if (opened) {
            SendMessageW(window.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
        }
    }

    // P3-04c-2: ANSI/256/RGB backgrounds, SGR7, DECSCNM, DECSCUSR, vim and
    // htop on a real SSH session, with visible-window screenshots.
    bool tui_ok = true;
    const char* tui_evidence = "skip";
    if (run_real_tui) {
        tui_ok = RunTuiMatrix(window);
        tui_evidence = tui_ok ? "ok" : "fail";
        if (!tui_ok) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
    }

    // P3-01e-1: htop owns F3. Enter alternate screen, press F3, then type a
    // query; htop must render the search text and product search must stay shut.
    bool htop_ok = true;
    const char* htop_evidence = "skip";
    if (run_real_htop) {
        SendText(window.hwnd(), "htop\r");
        const bool htop_visible = WaitFor(
            window.hwnd(),
            [&window] { return SnapshotContains(window, L"F3Search"); },
            15000);
        SendMessageW(window.hwnd(), WM_KEYDOWN, VK_F3, 0);
        SendText(window.hwnd(), "zzzz");
        const bool search_rendered = WaitFor(
            window.hwnd(),
            [&window] { return SnapshotContains(window, L"zzzz"); },
            8000);
        htop_ok = htop_visible && search_rendered &&
                  !window.search_visible_for_testing();
        htop_evidence = htop_ok ? "ok" : "fail";
        if (!htop_ok) {
            PrintStatus(window);
            PrintSnapshot(window);
        }
        if (htop_visible) {
            SendMessageW(window.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
            SendText(window.hwnd(), "q");
        }
    }

    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const bool close_deferred =
        IsWindow(window.hwnd()) != FALSE &&
        window.session_stop_pending_for_testing();
    const bool close_ok = WaitFor(
        window.hwnd(), [&window] { return IsWindow(window.hwnd()) == FALSE; },
        10000);
    if (!close_ok) {
        PrintStatus(window);
        StopWindow(window.hwnd());
    }
    const sutty::test::ProcessResourceSample resource_closed =
        sutty::test::SampleProcessResources();

    bool clipboard_restore_ok = true;
    const char* clipboard_restore = "skipped";
    if (use_real_clipboard) {
        clipboard_restore_ok = real_clipboard_scope.Restore(&clipboard_error);
        clipboard_restore = clipboard_restore_ok ? "ok" : "failed";
        if (!clipboard_restore_ok) {
            std::printf(
                "app_window_real_session clipboard_restore=failed "
                "detail=%s\n",
                Narrow(clipboard_error).c_str());
        }
    }

    const bool host_key_ok = g_host_key_prompt_calls == 1;
    const bool resource_sample_ok =
        resource_start.memory_valid && resource_start.handles_valid &&
        resource_ready.memory_valid && resource_ready.handles_valid &&
        resource_closed.memory_valid && resource_closed.handles_valid;
    const std::uint64_t private_delta = sutty::test::ResourceDelta(
        resource_ready.private_bytes, resource_start.private_bytes);
    const std::uint64_t working_delta = sutty::test::ResourceDelta(
        resource_ready.working_set_bytes, resource_start.working_set_bytes);
    std::printf(
        "app_window_real_session resources sample=%d "
        "baseline_private=%llu ready_private=%llu delta_private=%llu "
        "baseline_working=%llu ready_working=%llu delta_working=%llu "
        "handles_start=%u handles_ready=%u handles_closed=%u "
        "ready_private_mib=%.2f delta_private_mib=%.2f\n",
        resource_sample_ok ? 1 : 0,
        static_cast<unsigned long long>(resource_start.private_bytes),
        static_cast<unsigned long long>(resource_ready.private_bytes),
        static_cast<unsigned long long>(private_delta),
        static_cast<unsigned long long>(resource_start.working_set_bytes),
        static_cast<unsigned long long>(resource_ready.working_set_bytes),
        static_cast<unsigned long long>(working_delta),
        resource_start.handle_count, resource_ready.handle_count,
        resource_closed.handle_count,
        static_cast<double>(resource_ready.private_bytes) / (1024.0 * 1024.0),
        static_cast<double>(private_delta) / (1024.0 * 1024.0));

    const bool pass = window_ready && input_ok && grid_changed &&
                      resize_frame && resize_ok && paste_ok &&
                      clipboard_read && clipboard_roundtrip && close_ok &&
                      clipboard_restore_ok && host_key_ok &&
                      resource_sample_ok && search_ok && htop_ok && tui_ok;
    std::printf(
        "app_window_real_session real=1 window=%d input=%d resize=%d "
        "paste=%d clipboard=%s roundtrip=%d search=%s htop=%s tui=%s "
        "host_key=%d close=%d deferred=%d restore=%s d2d=%d exit=%d\n",
        window_ready ? 1 : 0, input_ok ? 1 : 0,
        (grid_changed && resize_frame && resize_ok) ? 1 : 0,
        paste_ok ? 1 : 0, use_real_clipboard ? "real" : "fake",
        clipboard_roundtrip ? 1 : 0, search_evidence, htop_evidence,
        tui_evidence,
        host_key_ok ? 1 : 0, close_ok ? 1 : 0, close_deferred ? 1 : 0,
        clipboard_restore, enable_d2d ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}

