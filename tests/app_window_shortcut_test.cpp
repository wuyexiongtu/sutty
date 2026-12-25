// P2-08b: Win7-safe shortcut contract. This test deliberately does not capture
// D2D text pixels, so it can run where PrintWindow cannot read the composition.
#include "app_window.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

HMENU FindCommandMenu(HMENU root, sutty::CommandId command) {
    if (root == nullptr) {
        return nullptr;
    }
    const int count = GetMenuItemCount(root);
    for (int index = 0; index < count; ++index) {
        HMENU submenu = GetSubMenu(root, index);
        if (submenu == nullptr) {
            continue;
        }
        if (GetMenuState(
                submenu, static_cast<UINT>(command), MF_BYCOMMAND) !=
            0xFFFFFFFFu) {
            return submenu;
        }
    }
    return nullptr;
}

std::wstring MenuText(HMENU root, sutty::CommandId command) {
    HMENU menu = FindCommandMenu(root, command);
    if (menu == nullptr) {
        return {};
    }
    wchar_t buffer[256] = {};
    if (GetMenuStringW(
            menu,
            static_cast<UINT>(command),
            buffer,
            256,
            MF_BYCOMMAND) == 0) {
        return {};
    }
    return buffer;
}

std::vector<ACCEL> ReadAccelerators(HACCEL accelerator) {
    if (accelerator == nullptr) {
        return {};
    }
    const int count = CopyAcceleratorTableW(accelerator, nullptr, 0);
    if (count <= 0) {
        return {};
    }
    std::vector<ACCEL> entries(static_cast<std::size_t>(count));
    if (CopyAcceleratorTableW(accelerator, entries.data(), count) != count) {
        return {};
    }
    return entries;
}

bool HasAccelerator(const std::vector<ACCEL>& entries,
                    sutty::CommandId command,
                    BYTE modifiers,
                    WORD key) {
    for (const ACCEL& entry : entries) {
        if (entry.cmd == static_cast<WORD>(command) && entry.key == key &&
            entry.fVirt == static_cast<BYTE>(FVIRTKEY | FNOINVERT | modifiers)) {
            return true;
        }
    }
    return false;
}

void SendFontKey(sutty::AppWindow& window, WPARAM key, bool control) {
    window.SetSessionModifiersForTesting(false, control);
    SendMessageW(window.hwnd(), WM_KEYDOWN, key, 0);
    window.ClearSessionModifiersForTesting();
}

}  // namespace

int main() {
    SetProcessDPIAware();
    sutty::AppWindow window(GetModuleHandleW(nullptr));
    if (!window.Create(SW_HIDE)) {
        std::printf("app_window_shortcut create=0 exit=1\n");
        return 1;
    }
    window.layout_for_testing();

    const HMENU menu = window.menu();
    const bool menu_contract =
        Contains(MenuText(menu, sutty::CommandId::kFileNewSession),
                 L"Ctrl+Shift+N") &&
        Contains(MenuText(menu, sutty::CommandId::kEditCopy),
                 L"Ctrl+Shift+C") &&
        Contains(MenuText(menu, sutty::CommandId::kEditPaste),
                 L"Ctrl+Shift+V") &&
        Contains(MenuText(menu, sutty::CommandId::kViewIncreaseFont),
                 L"Ctrl++") &&
        Contains(MenuText(menu, sutty::CommandId::kViewDecreaseFont),
                 L"Ctrl+-") &&
        Contains(MenuText(menu, sutty::CommandId::kViewResetFont),
                 L"Ctrl+0") &&
        Contains(MenuText(menu, sutty::CommandId::kHelpTopics), L"F1") &&
        Contains(MenuText(menu, sutty::CommandId::kSessionSplitRight),
                 L"Ctrl+Shift+D") &&
        Contains(MenuText(menu, sutty::CommandId::kSessionSplitDown),
                 L"Ctrl+Shift+E") &&
        Contains(MenuText(menu, sutty::CommandId::kSessionClosePane),
                 L"Ctrl+Shift+W") &&
        Contains(MenuText(menu, sutty::CommandId::kSessionTmuxCompat),
                 L"Ctrl+Shift+M") &&
        MenuText(menu, sutty::CommandId::kHelpAbout).find(L'\t') ==
            std::wstring::npos &&
        Contains(MenuText(menu, sutty::CommandId::kEditFind), L"Ctrl+F") &&
        Contains(MenuText(menu, sutty::CommandId::kEditShowSuggestions),
                 L"Ctrl+Shift+Space") &&
        MenuText(menu, sutty::CommandId::kEditToggleAutoSuggest).find(L'\t') ==
            std::wstring::npos;

    const std::vector<ACCEL> accelerators =
        ReadAccelerators(window.accelerator_for_testing());
    const bool accelerator_contract =
        accelerators.size() == 9 &&
        HasAccelerator(accelerators, sutty::CommandId::kFileNewSession,
                       FCONTROL | FSHIFT, 'N') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditCopy,
                       FCONTROL | FSHIFT, 'C') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditPaste,
                       FCONTROL | FSHIFT, 'V') &&
        HasAccelerator(accelerators, sutty::CommandId::kEditShowSuggestions,
                       FCONTROL | FSHIFT, VK_SPACE) &&
        HasAccelerator(accelerators, sutty::CommandId::kHelpTopics, 0, VK_F1) &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionSplitRight,
                       FCONTROL | FSHIFT, 'D') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionSplitDown,
                       FCONTROL | FSHIFT, 'E') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionClosePane,
                       FCONTROL | FSHIFT, 'W') &&
        HasAccelerator(accelerators, sutty::CommandId::kSessionTmuxCompat,
                       FCONTROL | FSHIFT, 'M');

    const float base = window.font_size_points_for_testing();
    SendFontKey(window, VK_OEM_PLUS, true);
    const bool ctrl_plus =
        window.font_size_points_for_testing() ==
        base + sutty::render::kFontSizeStepPoints;
    SendFontKey(window, VK_OEM_MINUS, true);
    const bool ctrl_minus =
        window.font_size_points_for_testing() == base;
    window.set_font_size_for_testing(
        sutty::render::kDefaultFontSizePoints +
        sutty::render::kFontSizeStepPoints * 2.0f);
    SendFontKey(window, '0', true);
    const bool ctrl_zero =
        window.font_size_points_for_testing() ==
        sutty::render::kDefaultFontSizePoints;
    window.set_font_size_for_testing(base);
    SendFontKey(window, VK_OEM_PLUS, false);
    const bool plain_plus_ignored =
        window.font_size_points_for_testing() == base;
    const bool font_contract =
        ctrl_plus && ctrl_minus && ctrl_zero && plain_plus_ignored;

    PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const int close_result = window.RunMessageLoop();
    const bool closed =
        IsWindow(window.hwnd()) == FALSE && close_result == 0;

    const bool pass =
        menu_contract && accelerator_contract && font_contract && closed;
    std::printf(
        "app_window_shortcut menu=%d accelerators=%d font=%d close=%d exit=%d\n",
        menu_contract ? 1 : 0,
        accelerator_contract ? 1 : 0,
        font_contract ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
