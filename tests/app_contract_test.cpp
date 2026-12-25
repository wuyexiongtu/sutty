#include "commands.h"
#include "dpi.h"
#include "search_highlight.h"
#include "shell_layout.h"

#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <vector>

// session_bootstrap.cpp is retained as the historical bootstrap implementation
// and is not linked into sutty_app, so compile it here to cover its
// environment parsing.
#include "../src/app/session_bootstrap.cpp"

namespace {

bool CheckInt(const char* label, int actual, int expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckBool(const char* label, bool actual, bool expected) {
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0, expected ? 1 : 0);
    return false;
}

bool CheckLayout(
    int client_width,
    int client_height,
    const sutty::win32::DpiMetrics& dpi,
    int expected_tab_height,
    int expected_status_height,
    int expected_canvas_top,
    int expected_canvas_bottom,
    bool search_visible = false) {
    const sutty::ShellLayout layout =
        sutty::ComputeShellLayout(client_width, client_height, dpi, search_visible);
    bool ok = true;
    if (search_visible) {
        ok &= CheckInt("search.left", layout.search_bar.left, 0);
        ok &= CheckInt("search.top", layout.search_bar.top, expected_tab_height);
        ok &= CheckInt("search.right", layout.search_bar.right, client_width);
        ok &= CheckInt("search.bottom", layout.search_bar.bottom,
                       expected_canvas_top);
    }
    ok &= CheckBool("layout.valid", layout.valid, true);
    ok &= CheckInt("tab.left", layout.tab_strip.left, 0);
    ok &= CheckInt("tab.top", layout.tab_strip.top, 0);
    ok &= CheckInt("tab.right", layout.tab_strip.right, client_width);
    ok &= CheckInt("tab.bottom", layout.tab_strip.bottom, expected_tab_height);
    ok &= CheckInt("canvas.left", layout.canvas.left, 0);
    ok &= CheckInt("canvas.top", layout.canvas.top, expected_canvas_top);
    ok &= CheckInt("canvas.right", layout.canvas.right, client_width);
    ok &= CheckInt("canvas.bottom", layout.canvas.bottom, expected_canvas_bottom);
    ok &= CheckInt("status.left", layout.status_bar.left, 0);
    ok &= CheckInt("status.top", layout.status_bar.top, expected_canvas_bottom);
    ok &= CheckInt("status.right", layout.status_bar.right, client_width);
    ok &= CheckInt("status.bottom", layout.status_bar.bottom, client_height);
    ok &= CheckInt(
        "status.height",
        layout.status_bar.bottom - layout.status_bar.top,
        expected_status_height);
    return ok;
}

bool CheckMenus() {
    bool ok = true;
    ok &= CheckInt("menus", static_cast<int>(sutty::kMenuCount), 5);

    const int expected_counts[] = {2, 5, 4, 10, 2};
    const wchar_t* expected_labels[] = {L"文件", L"编辑", L"视图", L"会话", L"帮助"};
    std::vector<sutty::CommandId> seen;
    int total = 0;
    int enabled_total = 0;

    for (std::size_t menu_index = 0; menu_index < sutty::kMenuCount; ++menu_index) {
        const sutty::MenuSpec& menu = sutty::kMenus[menu_index];
        ok &= CheckInt(
            "menu_items",
            static_cast<int>(menu.command_count),
            expected_counts[menu_index]);
        if (menu.label == nullptr || menu.label[0] == L'\0') {
            std::printf("FAIL menu_label_%zu empty\n", menu_index);
            ok = false;
        } else if (std::wcscmp(menu.label, expected_labels[menu_index]) != 0) {
            std::printf("FAIL menu_label_%zu mismatch\n", menu_index);
            ok = false;
        }

        for (std::size_t command_index = 0;
             command_index < menu.command_count;
             ++command_index) {
            const sutty::CommandSpec& command = menu.commands[command_index];
            ++total;
            if (command.label == nullptr || command.label[0] == L'\0') {
                std::printf("FAIL command_label_%zu empty\n", command_index);
                ok = false;
            }
            if (static_cast<unsigned int>(command.id) > 0xffffu) {
                std::printf("FAIL command_id_%zu exceeds WORD\n", command_index);
                ok = false;
            }
            for (const sutty::CommandId previous : seen) {
                if (previous == command.id) {
                    std::printf(
                        "FAIL duplicate_command_id=%u\n",
                        static_cast<unsigned int>(command.id));
                    ok = false;
                }
            }
            seen.push_back(command.id);

            const bool runtime_enabled = sutty::IsCommandEnabled(command.id);
            if (runtime_enabled) {
                ++enabled_total;
                if (command.id != sutty::CommandId::kFileExit &&
                    command.id != sutty::CommandId::kViewIncreaseFont &&
                    command.id != sutty::CommandId::kViewDecreaseFont &&
                    command.id != sutty::CommandId::kViewResetFont &&
                    command.id != sutty::CommandId::kEditToggleAutoSuggest &&
                    command.id != sutty::CommandId::kEditShowSuggestions &&
                    command.id != sutty::CommandId::kHelpAbout &&
                    command.id != sutty::CommandId::kHelpTopics &&
                    command.id != sutty::CommandId::kViewAlternateScrollWheel) {
                    std::printf(
                        "FAIL unexpected_enabled id=%u\n",
                        static_cast<unsigned int>(command.id));
                    ok = false;
                }
            }
        }
    }

    ok &= CheckInt("commands_total", total, 23);
    ok &= CheckInt("enabled_total", enabled_total, 9);
    return ok;
}

bool CheckSearchHighlight() {
    using sutty::SearchHighlightSpan;
    using sutty::terminal::TextMatch;
    const std::vector<TextMatch> matches = {
        TextMatch{10, 2, 6},
        TextMatch{20, 0, 70},
        TextMatch{99, 0, 4},
        TextMatch{30, 40, 42},
    };
    const std::vector<std::uint64_t> visible = {10, 15, 20};
    const std::vector<SearchHighlightSpan> spans =
        sutty::BuildSearchHighlightSpans(matches, visible, 1, 3, 50);
    bool ok = true;
    ok &= CheckInt("search_spans.count", static_cast<int>(spans.size()), 2);
    if (spans.size() == 2) {
        ok &= CheckInt("search_spans.first.row", static_cast<int>(spans[0].row), 0);
        ok &= CheckInt("search_spans.first.col",
                       static_cast<int>(spans[0].first_column), 2);
        ok &= CheckInt("search_spans.first.count",
                       static_cast<int>(spans[0].column_count), 4);
        ok &= CheckBool("search_spans.first.current", spans[0].current, false);
        ok &= CheckInt("search_spans.second.row", static_cast<int>(spans[1].row), 2);
        ok &= CheckInt("search_spans.second.col",
                       static_cast<int>(spans[1].first_column), 0);
        ok &= CheckInt("search_spans.second.clamped",
                       static_cast<int>(spans[1].column_count), 50);
        ok &= CheckBool("search_spans.second.current", spans[1].current, true);
    }
    const std::vector<SearchHighlightSpan> no_current =
        sutty::BuildSearchHighlightSpans(matches, visible, 9, 3, 50);
    bool any_current = false;
    for (const SearchHighlightSpan& span : no_current) {
        any_current = any_current || span.current;
    }
    ok &= CheckBool("search_spans.no_current", any_current, false);
    const std::vector<SearchHighlightSpan> no_columns =
        sutty::BuildSearchHighlightSpans(matches, visible, 0, 3, 0);
    ok &= CheckInt("search_spans.no_columns",
                   static_cast<int>(no_columns.size()), 0);
    // d-3 scroll following: line 10 moves with the viewport instead of keeping
    // a stale screen row. The current marker follows the same match.
    const std::vector<std::uint64_t> scrolled = {15, 20, 10};
    const std::vector<SearchHighlightSpan> after_scroll =
        sutty::BuildSearchHighlightSpans(
            std::vector<TextMatch>{TextMatch{10, 2, 6}}, scrolled, 0, 3, 50);
    ok &= CheckInt("search_spans.scroll.count",
                   static_cast<int>(after_scroll.size()), 1);
    if (after_scroll.size() == 1) {
        ok &= CheckInt("search_spans.scroll.row",
                       static_cast<int>(after_scroll[0].row), 2);
        ok &= CheckBool("search_spans.scroll.current",
                        after_scroll[0].current, true);
    }
    return ok;
}

bool CheckDpiAndLayout() {
    const sutty::win32::DpiMetrics dpi96{96, 96};
    const sutty::win32::DpiMetrics dpi120{120, 120};
    const sutty::win32::DpiMetrics dpi168{168, 168};
    bool ok = true;

    ok &= CheckInt("96.scale.1", dpi96.ScaleDip(1), 1);
    ok &= CheckInt("120.scale.1", dpi120.ScaleDip(1), 1);
    ok &= CheckInt("120.scale.3", dpi120.ScaleDip(3), 4);
    ok &= CheckInt("168.scale.1", dpi168.ScaleDip(1), 2);
    ok &= CheckInt("168.scale.3", dpi168.ScaleDip(3), 5);
    ok &= CheckInt("96.scale.0", dpi96.ScaleDip(0), 0);
    ok &= CheckInt("96.scale.negative", dpi96.ScaleDip(-1), 0);
    ok &= CheckInt("invalid.scale", sutty::win32::DpiMetrics{0, 0}.ScaleDip(36), 0);

    const sutty::ShellMetrics metrics96 = sutty::ComputeShellMetrics(dpi96);
    ok &= CheckInt("96.tab", metrics96.tab_strip_height, 28);
    ok &= CheckInt("96.status", metrics96.status_bar_height, 24);
    ok &= CheckInt("96.min.width", metrics96.minimum_client_width, 640);
    ok &= CheckInt("96.min.height", metrics96.minimum_client_height, 400);

    const sutty::ShellMetrics metrics120 = sutty::ComputeShellMetrics(dpi120);
    ok &= CheckInt("120.tab", metrics120.tab_strip_height, 35);
    ok &= CheckInt("120.status", metrics120.status_bar_height, 30);
    ok &= CheckInt("120.min.width", metrics120.minimum_client_width, 800);
    ok &= CheckInt("120.min.height", metrics120.minimum_client_height, 500);

    const sutty::ShellMetrics metrics168 = sutty::ComputeShellMetrics(dpi168);
    ok &= CheckInt("168.tab", metrics168.tab_strip_height, 49);
    ok &= CheckInt("168.status", metrics168.status_bar_height, 42);
    ok &= CheckInt("168.min.width", metrics168.minimum_client_width, 1120);
    ok &= CheckInt("168.min.height", metrics168.minimum_client_height, 700);

    ok &= CheckLayout(1000, 700, dpi96, 28, 24, 28, 676);
    ok &= CheckLayout(1000, 700, dpi120, 35, 30, 35, 670);
    ok &= CheckLayout(1000, 700, dpi96, 28, 24, 58, 676, true);

    const sutty::ShellLayout invalid = sutty::ComputeShellLayout(0, 700, dpi96);
    ok &= CheckBool("invalid.valid", invalid.valid, false);

    const sutty::ShellLayout tiny = sutty::ComputeShellLayout(10, 10, dpi96);
    ok &= CheckBool("tiny.valid", tiny.valid, true);
    ok &= CheckInt("tiny.tab.bottom", tiny.tab_strip.bottom, 10);
    ok &= CheckInt("tiny.canvas.bottom", tiny.canvas.bottom, 10);
    return ok;
}

bool CheckSessionBootstrapEmptyEnvironment() {
    const wchar_t* names[] = {
        L"SUTTY_SSH_HOST", L"SUTTY_SSH_USER", L"SUTTY_SSH_KEY",
        L"SUTTY_SSH_KEY_PUB", L"SUTTY_SSH_TERM", L"SUTTY_SSH_PORT",
    };
    const auto clear_environment = [&names]() {
        for (const wchar_t* name : names) {
            SetEnvironmentVariableW(name, nullptr);
        }
    };

    bool ok = true;
    clear_environment();
    SetEnvironmentVariableW(L"SUTTY_SSH_HOST", L"host.example.test");
    SetEnvironmentVariableW(L"SUTTY_SSH_USER", L"user");
    SetEnvironmentVariableW(L"SUTTY_SSH_KEY", L"C:\\keys\\id_rsa");
    SetEnvironmentVariableW(L"SUTTY_SSH_TERM", L"");
    const sutty::SessionBootstrap configured =
        sutty::LoadSessionBootstrapFromEnvironment();
    ok &= CheckBool("bootstrap.empty_term.configured", configured.configured,
                    true);
    ok &= CheckBool("bootstrap.empty_term.error", configured.error.empty(),
                    true);
    ok &= CheckBool("bootstrap.empty_term.default",
                    configured.config.terminal.term == L"xterm-256color", true);

    clear_environment();
    SetEnvironmentVariableW(L"SUTTY_SSH_TERM", L"");
    const sutty::SessionBootstrap empty_only =
        sutty::LoadSessionBootstrapFromEnvironment();
    ok &= CheckBool("bootstrap.empty_only.configured", empty_only.configured,
                    false);
    ok &= CheckBool("bootstrap.empty_only.error", empty_only.error.empty(),
                    true);

    clear_environment();
    return ok;
}

}  // namespace

int main() {
    const bool menus_ok = CheckMenus();
    const bool dpi_ok = CheckDpiAndLayout();
    const bool search_highlight_ok = CheckSearchHighlight();
    const bool bootstrap_ok = CheckSessionBootstrapEmptyEnvironment();
    const bool ok =
        menus_ok && dpi_ok && search_highlight_ok && bootstrap_ok;
    std::printf(
        "app_contract menus_ok=%d dpi_ok=%d search_highlight=%d bootstrap=%d\n",
        menus_ok ? 1 : 0, dpi_ok ? 1 : 0, search_highlight_ok ? 1 : 0,
        bootstrap_ok ? 1 : 0);
    return ok ? 0 : 1;
}
