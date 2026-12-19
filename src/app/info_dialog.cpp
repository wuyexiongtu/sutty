#include "info_dialog.h"

#include "clipboard.h"

#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <string>
#include <type_traits>
#include <vector>

namespace sutty {
namespace {

constexpr int kBodyText = 1001;
constexpr int kCopyButton = 1002;

constexpr WORD kButtonClass = 0x0080;
constexpr WORD kStaticClass = 0x0082;

constexpr DWORD kBodyStyle =
    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX;
constexpr DWORD kButtonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP;

template <typename T>
void AppendValue(std::vector<BYTE>* data, T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    const BYTE* bytes = reinterpret_cast<const BYTE*>(&value);
    data->insert(data->end(), bytes, bytes + sizeof(T));
}

void AppendString(std::vector<BYTE>* data, const wchar_t* text) {
    const std::size_t count = text == nullptr ? 1 : std::wcslen(text) + 1;
    const wchar_t* source = text == nullptr ? L"" : text;
    const BYTE* bytes = reinterpret_cast<const BYTE*>(source);
    data->insert(data->end(), bytes, bytes + count * sizeof(wchar_t));
}

void AlignToDword(std::vector<BYTE>* data) {
    while ((data->size() & 3u) != 0) {
        data->push_back(0);
    }
}

struct ControlSpec {
    DWORD style;
    short x;
    short y;
    short width;
    short height;
    WORD id;
    WORD window_class;
    const wchar_t* text;
};

void AppendControl(std::vector<BYTE>* data, const ControlSpec& control) {
    AlignToDword(data);
    AppendValue<DWORD>(data, control.style);
    AppendValue<DWORD>(data, 0);
    AppendValue<short>(data, control.x);
    AppendValue<short>(data, control.y);
    AppendValue<short>(data, control.width);
    AppendValue<short>(data, control.height);
    AppendValue<WORD>(data, control.id);
    AppendValue<WORD>(data, 0xFFFF);
    AppendValue<WORD>(data, control.window_class);
    AppendString(data, control.text);
    AppendValue<WORD>(data, 0);
}

std::vector<BYTE> BuildTemplate(const InfoDialogOptions& options,
                                bool with_copy) {
    std::vector<ControlSpec> controls;
    controls.push_back(ControlSpec{kBodyStyle, 12, 12,
                                   static_cast<short>(options.width_dlu - 24),
                                   static_cast<short>(options.height_dlu - 48),
                                   kBodyText, kStaticClass, options.body});
    if (with_copy) {
        controls.push_back(
            ControlSpec{kButtonStyle, static_cast<short>(options.width_dlu - 128),
                        static_cast<short>(options.height_dlu - 26), 52, 14,
                        kCopyButton, kButtonClass, L"复制信息"});
    }
    controls.push_back(
        ControlSpec{kButtonStyle | BS_DEFPUSHBUTTON,
                    static_cast<short>(options.width_dlu - 68),
                    static_cast<short>(options.height_dlu - 26), 52, 14, IDOK,
                    kButtonClass, L"确定"});

    std::vector<BYTE> data;
    data.reserve(1024);
    AlignToDword(&data);
    constexpr DWORD kStyle = DS_SETFONT | DS_MODALFRAME | WS_POPUP |
                             WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    AppendValue<DWORD>(&data, kStyle);
    AppendValue<DWORD>(&data, 0);
    AppendValue<WORD>(&data, static_cast<WORD>(controls.size()));
    AppendValue<short>(&data, 0);
    AppendValue<short>(&data, 0);
    AppendValue<short>(&data, options.width_dlu);
    AppendValue<short>(&data, options.height_dlu);
    AppendValue<WORD>(&data, 0);
    AppendValue<WORD>(&data, 0);
    AppendString(&data, options.title);
    AppendValue<WORD>(&data, 9);
    AppendValue<WORD>(&data, 400);
    AppendValue<BYTE>(&data, 0);
    AppendValue<BYTE>(&data, DEFAULT_CHARSET);
    AppendString(&data, L"Segoe UI");

    for (const ControlSpec& control : controls) {
        AppendControl(&data, control);
    }
    return data;
}

void CenterOnOwner(HWND hwnd) {
    HWND owner = GetWindow(hwnd, GW_OWNER);
    RECT dialog{};
    RECT anchor{};
    if (owner == nullptr || GetWindowRect(hwnd, &dialog) == FALSE) {
        return;
    }
    if (GetWindowRect(owner, &anchor) == FALSE) {
        return;
    }
    const int width = dialog.right - dialog.left;
    const int height = dialog.bottom - dialog.top;
    int x = anchor.left + ((anchor.right - anchor.left) - width) / 2;
    int y = anchor.top + ((anchor.bottom - anchor.top) - height) / 2;
    HMONITOR monitor = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE) {
        const int work_left = static_cast<int>(info.rcWork.left);
        const int work_top = static_cast<int>(info.rcWork.top);
        const int work_right = static_cast<int>(info.rcWork.right);
        const int work_bottom = static_cast<int>(info.rcWork.bottom);
        x = std::max(work_left, std::min(x, work_right - width));
        y = std::max(work_top, std::min(y, work_bottom - height));
    }
    SetWindowPos(hwnd, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

struct DialogState {
    HWND hwnd = nullptr;
    Clipboard* clipboard = nullptr;
    const wchar_t* copy_text = nullptr;
};

INT_PTR CALLBACK InfoDialogProc(HWND hwnd, UINT message, WPARAM wparam,
                                LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        auto* state = reinterpret_cast<DialogState*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(state));
        if (state != nullptr) {
            state->hwnd = hwnd;
        }
        CenterOnOwner(hwnd);
        SetForegroundWindow(hwnd);
        return TRUE;
    }

    auto* state = reinterpret_cast<DialogState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_COMMAND) {
        const int id = LOWORD(wparam);
        if (id == IDOK || id == IDCANCEL) {
            EndDialog(hwnd, id);
            return TRUE;
        }
        if (id == kCopyButton) {
            if (state != nullptr && state->clipboard != nullptr &&
                state->copy_text != nullptr) {
                // A busy clipboard is not worth a second dialog; the button is
                // simply a no-op and the user can retry.
                state->clipboard->WriteText(hwnd, state->copy_text, nullptr);
            }
            return TRUE;
        }
    }

    if (message == WM_CLOSE) {
        EndDialog(hwnd, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

}  // namespace

int InfoDialogDpi(HWND /*hwnd*/) {
    HDC dc = GetDC(nullptr);
    if (dc == nullptr) {
        return 96;
    }
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return dpi > 0 ? dpi : 96;
}

bool ShowInfoDialog(HWND owner, const InfoDialogOptions& options) {
    if (options.title == nullptr || options.body == nullptr) {
        return false;
    }
    const bool with_copy =
        options.copy_text != nullptr && options.clipboard != nullptr;
    std::vector<BYTE> dialog_template = BuildTemplate(options, with_copy);

    DialogState state;
    state.clipboard = options.clipboard;
    state.copy_text = options.copy_text;

    const INT_PTR result = DialogBoxIndirectParamW(
        GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(dialog_template.data()), owner,
        InfoDialogProc, reinterpret_cast<LPARAM>(&state));
    return result != -1;
}

}  // namespace sutty