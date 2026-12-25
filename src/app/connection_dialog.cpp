#include "connection_dialog.h"
#include "connection_dialog_layout.h"
#include "sutty/secure_wipe.h"

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>

#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <iterator>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace sutty {
namespace {

// Dialog control ids are private to the Win32 shell. The connection draft
// field enum remains the public validation contract.
constexpr int kHostLabel = 1001;
constexpr int kHostEdit = 1002;
constexpr int kPortLabel = 1003;
constexpr int kPortEdit = 1004;
constexpr int kUserLabel = 1005;
constexpr int kUserEdit = 1006;
constexpr int kAuthLabel = 1007;
constexpr int kAuthCombo = 1008;
constexpr int kPasswordLabel = 1009;
constexpr int kPasswordEdit = 1010;
constexpr int kKeyLabel = 1011;
constexpr int kKeyEdit = 1012;
constexpr int kPassphraseLabel = 1013;
constexpr int kPassphraseEdit = 1014;
constexpr int kErrorText = 1015;
constexpr int kSubtitleText = 1017;
constexpr int kBrowseButton = 1018;
constexpr int kHeaderCover = 1019;
constexpr int kFooterCover = 1020;
constexpr int kProxyTypeLabel = 1021;
constexpr int kProxyTypeCombo = 1022;
constexpr int kProxyHostLabel = 1023;
constexpr int kProxyHostEdit = 1024;
constexpr int kProxyPortLabel = 1025;
constexpr int kProxyPortEdit = 1026;
constexpr int kProxyAuthLabel = 1027;
constexpr int kProxyAuthCombo = 1028;
constexpr int kProxyUsernameLabel = 1029;
constexpr int kProxyUsernameEdit = 1030;
constexpr int kProxyPasswordLabel = 1031;
constexpr int kProxyPasswordEdit = 1032;
constexpr int kJumpHostLabel = 1034;
constexpr int kJumpHostEdit = 1035;
constexpr int kJumpPortLabel = 1036;
constexpr int kJumpPortEdit = 1037;
constexpr int kJumpUserLabel = 1038;
constexpr int kJumpUserEdit = 1039;
constexpr int kJumpAuthLabel = 1040;
constexpr int kJumpAuthCombo = 1041;
constexpr int kJumpPasswordLabel = 1042;
constexpr int kJumpPasswordEdit = 1043;
constexpr int kJumpKeyLabel = 1044;
constexpr int kJumpKeyEdit = 1045;
constexpr int kJumpBrowseButton = 1046;
constexpr int kJumpPassphraseLabel = 1047;
constexpr int kJumpPassphraseEdit = 1048;
constexpr int kChainList = 1049;
constexpr int kAddProxyButton = 1050;
constexpr int kAddJumpButton = 1051;
constexpr int kDeleteNodeButton = 1052;
constexpr int kMoveUpButton = 1053;
constexpr int kMoveDownButton = 1054;
constexpr int kChainHint = 1055;
constexpr int kChainTitle = 1056;
constexpr int kOkButton = IDOK;
constexpr int kCancelButton = IDCANCEL;

constexpr WORD kButtonClass = 0x0080;
constexpr WORD kEditClass = 0x0081;
constexpr WORD kStaticClass = 0x0082;
constexpr WORD kListBoxClass = 0x0083;
constexpr WORD kComboBoxClass = 0x0085;

// Use the system palette so the dialog follows the Windows default look
// (including classic, high-contrast and themed desktops). The blue accent is
// reserved for focus and the primary action.
COLORREF DialogBackgroundColor() noexcept {
    return GetSysColor(COLOR_3DFACE);
}
COLORREF DialogFieldColor() noexcept {
    return GetSysColor(COLOR_WINDOW);
}
COLORREF DialogFieldBorderColor() noexcept {
    return GetSysColor(COLOR_3DSHADOW);
}
COLORREF DialogTextColor() noexcept {
    return GetSysColor(COLOR_BTNTEXT);
}
COLORREF DialogMutedTextColor() noexcept {
    return GetSysColor(COLOR_BTNTEXT);
}
COLORREF DialogSubtleTextColor() noexcept {
    return GetSysColor(COLOR_GRAYTEXT);
}
COLORREF DialogErrorTextColor() noexcept {
    return RGB(192, 0, 0);
}
COLORREF DialogDividerColor() noexcept {
    return GetSysColor(COLOR_3DSHADOW);
}
COLORREF DialogScrollTrackColor() noexcept {
    return GetSysColor(COLOR_3DFACE);
}
COLORREF DialogScrollThumbColor() noexcept {
    return GetSysColor(COLOR_3DSHADOW);
}
COLORREF DialogScrollThumbHotColor() noexcept {
    return GetSysColor(COLOR_BTNSHADOW);
}
COLORREF DialogButtonFaceColor() noexcept {
    return GetSysColor(COLOR_3DFACE);
}
COLORREF DialogButtonPressedColor() noexcept {
    return GetSysColor(COLOR_3DLIGHT);
}
constexpr COLORREF kDialogAccent = RGB(74, 144, 226);
constexpr COLORREF kDialogAccentPressed = RGB(51, 116, 190);

// The owner-draw combo keeps its native popup list; the list is resized to
// two rows when it opens so both authentication choices stay visible.
constexpr UINT kComboResizeMessage = WM_APP + 7;

constexpr DWORD kEditStyle =
    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
constexpr DWORD kPasswordStyle = kEditStyle | ES_PASSWORD;
constexpr DWORD kLabelStyle =
    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX;
constexpr DWORD kErrorStyle =
    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX;
constexpr DWORD kComboStyle =
    WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST |
    CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
constexpr DWORD kButtonStyle =
    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW;
constexpr DWORD kListBoxStyle =
    WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY |
    LBS_NOINTEGRALHEIGHT;

struct ControlSpec {
    DWORD style;
    DWORD extended_style;
    short x;
    short y;
    short width;
    short height;
    WORD id;
    WORD window_class;
    const wchar_t* text;
};

constexpr short kLabelHeight = 11;
constexpr short kFieldHeight = 22;
constexpr short kButtonHeight = 24;
constexpr short kErrorHeight = 14;
constexpr short kFieldWidth = 372;
constexpr short kLabelGap = 3;
constexpr short kRowGap = 10;
constexpr short kBlockGap = 12;
constexpr short kButtonGap = 10;
constexpr short kChainListHeight = 64;
constexpr short kSmallButtonHeight = 20;
constexpr short kChainButtonGap = 8;
constexpr short kFooterDividerGap = 8;
constexpr short kBottomMargin = 16;
constexpr short kFooterHeight =
    static_cast<short>(kFooterDividerGap + kButtonHeight + kBottomMargin);
constexpr short kScrollBarWidthDlu = 8;
constexpr short kScrollBarMarginDlu = 6;
constexpr short kScrollLineDlu = 24;
constexpr short kLeftMargin = 24;
constexpr short kRightMargin = 24;
constexpr short kColumnGap = 14;
constexpr short kPortWidth = 86;
constexpr short kBrowseWidth = 62;
constexpr short kBrowseGap = 10;
constexpr short kKeyEditWidth =
    static_cast<short>(kFieldWidth - kBrowseWidth - kBrowseGap);
constexpr short kHostWidth =
    static_cast<short>(kFieldWidth - kPortWidth - kColumnGap);
constexpr short kHalfWidth = static_cast<short>((kFieldWidth - kColumnGap) / 2);

// The window title bar already names the dialog, so the form starts directly
// with a compact dynamic hint instead of repeating a large in-dialog title.
const ControlSpec kControls[] = {
    {kLabelStyle, 0, 24, 18, kFieldWidth, 13, kSubtitleText, kStaticClass,
     L"输入服务器、连接链与认证信息"},
    {kLabelStyle, 0, 24, 40, kHostWidth, kLabelHeight, kHostLabel,
     kStaticClass, L"主机"},
    {kEditStyle, 0, 24, 54, kHostWidth, kFieldHeight, kHostEdit, kEditClass,
     L""},
    {kLabelStyle, 0, 310, 40, kPortWidth, kLabelHeight, kPortLabel,
     kStaticClass, L"端口"},
    {kEditStyle, 0, 310, 54, kPortWidth, kFieldHeight, kPortEdit, kEditClass,
     L"22"},
    {kLabelStyle, 0, 24, 86, kHalfWidth, kLabelHeight, kUserLabel,
     kStaticClass, L"用户名"},
    {kEditStyle, 0, 24, 100, kHalfWidth, kFieldHeight, kUserEdit, kEditClass,
     L""},
    {kLabelStyle, 0, 223, 86, kHalfWidth, kLabelHeight, kAuthLabel,
     kStaticClass, L"认证方式"},
    {kComboStyle, 0, 223, 100, kHalfWidth, kFieldHeight, kAuthCombo,
     kComboBoxClass, L""},
    {kLabelStyle, 0, 24, 132, kFieldWidth, kLabelHeight, kPasswordLabel,
     kStaticClass, L"密码"},
    {kPasswordStyle, 0, 24, 146, kFieldWidth, kFieldHeight, kPasswordEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 24, 132, kFieldWidth, kLabelHeight, kKeyLabel,
     kStaticClass, L"私钥路径"},
    {kEditStyle, 0, 24, 146, kKeyEditWidth, kFieldHeight, kKeyEdit, kEditClass,
     L""},
    {kButtonStyle, 0, 334, 146, kBrowseWidth, kFieldHeight, kBrowseButton,
     kButtonClass, L"浏览…"},
    {kLabelStyle, 0, 24, 176, kFieldWidth, kLabelHeight, kPassphraseLabel,
     kStaticClass, L"口令"},
    {kPasswordStyle, 0, 24, 190, kFieldWidth, kFieldHeight, kPassphraseEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 24, 220, kFieldWidth, kLabelHeight, kChainTitle,
     kStaticClass, L"连接链（按本机 → 目标顺序，目标固定为链尾）"},
    {kListBoxStyle, 0, 24, 235, kFieldWidth, kChainListHeight, kChainList,
     kListBoxClass, L""},
    {kButtonStyle, 0, 24, 303, 76, kSmallButtonHeight, kAddProxyButton,
     kButtonClass, L"添加代理"},
    {kButtonStyle, 0, 108, 303, 76, kSmallButtonHeight, kAddJumpButton,
     kButtonClass, L"添加跳板"},
    {kButtonStyle, 0, 192, 303, 60, kSmallButtonHeight, kDeleteNodeButton,
     kButtonClass, L"删除"},
    {kButtonStyle, 0, 260, 303, 60, kSmallButtonHeight, kMoveUpButton,
     kButtonClass, L"上移"},
    {kButtonStyle, 0, 328, 303, 60, kSmallButtonHeight, kMoveDownButton,
     kButtonClass, L"下移"},
    {kLabelStyle, 0, 24, 327, kFieldWidth, kLabelHeight, kChainHint,
     kStaticClass, L""},
    {kLabelStyle, 0, 24, 348, kFieldWidth, kLabelHeight, kProxyTypeLabel,
     kStaticClass, L"代理类型"},
    {kComboStyle, 0, 24, 362, kFieldWidth, kFieldHeight, kProxyTypeCombo,
     kComboBoxClass, L""},
    {kLabelStyle, 0, 24, 392, kHostWidth, kLabelHeight, kProxyHostLabel,
     kStaticClass, L"代理主机"},
    {kEditStyle, 0, 24, 406, kHostWidth, kFieldHeight, kProxyHostEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 310, 392, kPortWidth, kLabelHeight, kProxyPortLabel,
     kStaticClass, L"端口"},
    {kEditStyle, 0, 310, 406, kPortWidth, kFieldHeight, kProxyPortEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 24, 436, kFieldWidth, kLabelHeight, kProxyAuthLabel,
     kStaticClass, L"代理认证"},
    {kComboStyle, 0, 24, 450, kFieldWidth, kFieldHeight, kProxyAuthCombo,
     kComboBoxClass, L""},
    {kLabelStyle, 0, 24, 480, kHalfWidth, kLabelHeight, kProxyUsernameLabel,
     kStaticClass, L"代理用户名"},
    {kEditStyle, 0, 24, 494, kHalfWidth, kFieldHeight, kProxyUsernameEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 223, 480, kHalfWidth, kLabelHeight, kProxyPasswordLabel,
     kStaticClass, L"代理密码"},
    {kPasswordStyle, 0, 223, 494, kHalfWidth, kFieldHeight,
     kProxyPasswordEdit, kEditClass, L""},
    {kLabelStyle, 0, 24, 348, kHostWidth, kLabelHeight, kJumpHostLabel,
     kStaticClass, L"跳板主机"},
    {kEditStyle, 0, 24, 362, kHostWidth, kFieldHeight, kJumpHostEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 310, 348, kPortWidth, kLabelHeight, kJumpPortLabel,
     kStaticClass, L"端口"},
    {kEditStyle, 0, 310, 362, kPortWidth, kFieldHeight, kJumpPortEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 24, 392, kHalfWidth, kLabelHeight, kJumpUserLabel,
     kStaticClass, L"跳板用户名"},
    {kEditStyle, 0, 24, 406, kHalfWidth, kFieldHeight, kJumpUserEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 223, 392, kHalfWidth, kLabelHeight, kJumpAuthLabel,
     kStaticClass, L"跳板认证方式"},
    {kComboStyle, 0, 223, 406, kHalfWidth, kFieldHeight, kJumpAuthCombo,
     kComboBoxClass, L""},
    {kLabelStyle, 0, 24, 436, kFieldWidth, kLabelHeight, kJumpPasswordLabel,
     kStaticClass, L"跳板密码"},
    {kPasswordStyle, 0, 24, 450, kFieldWidth, kFieldHeight, kJumpPasswordEdit,
     kEditClass, L""},
    {kLabelStyle, 0, 24, 436, kFieldWidth, kLabelHeight, kJumpKeyLabel,
     kStaticClass, L"跳板私钥路径"},
    {kEditStyle, 0, 24, 450, kKeyEditWidth, kFieldHeight, kJumpKeyEdit,
     kEditClass, L""},
    {kButtonStyle, 0, 334, 450, kBrowseWidth, kFieldHeight, kJumpBrowseButton,
     kButtonClass, L"浏览…"},
    {kLabelStyle, 0, 24, 480, kFieldWidth, kLabelHeight,
     kJumpPassphraseLabel, kStaticClass, L"跳板口令"},
    {kPasswordStyle, 0, 24, 494, kFieldWidth, kFieldHeight,
     kJumpPassphraseEdit, kEditClass, L""},
    {kErrorStyle, 0, 24, 520, kFieldWidth, kErrorHeight, kErrorText,
     kStaticClass, L""},
    {kButtonStyle, 0, 312, 540, 84, kButtonHeight, kOkButton, kButtonClass,
     L"连接"},
    {kButtonStyle, 0, 220, 540, 84, kButtonHeight, kCancelButton, kButtonClass,
     L"取消"},
};

template <typename T>
void AppendValue(std::vector<BYTE>* data, T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    const BYTE* bytes = reinterpret_cast<const BYTE*>(&value);
    data->insert(data->end(), bytes, bytes + sizeof(T));
}

void AppendString(std::vector<BYTE>* data, const wchar_t* text) {
    const size_t count = std::wcslen(text) + 1;
    const BYTE* bytes = reinterpret_cast<const BYTE*>(text);
    data->insert(data->end(), bytes, bytes + count * sizeof(wchar_t));
}

void AlignToDword(std::vector<BYTE>* data) {
    while ((data->size() & 3u) != 0) {
        data->push_back(0);
    }
}

void AppendDialogHeader(std::vector<BYTE>* data, WORD control_count) {
    constexpr DWORD kDialogStyle = DS_MODALFRAME | DS_CENTER |
                                   WS_POPUP | WS_CAPTION | WS_SYSMENU |
                                   WS_CLIPCHILDREN;
    AlignToDword(data);
    AppendValue<DWORD>(data, kDialogStyle);
    AppendValue<DWORD>(data, 0);
    AppendValue<WORD>(data, control_count);
    AppendValue<short>(data, 0);
    AppendValue<short>(data, 0);
    AppendValue<short>(data, 420);
    AppendValue<short>(data, 277);
    AppendValue<WORD>(data, 0);  // no menu
    AppendValue<WORD>(data, 0);  // no dialog class
    AppendString(data, L"新建连接 - sutty");
    // Intentionally omit DS_SETFONT: the layout constants below were designed
    // around the classic 8x16 dialog base units. Controls are switched to the
    // explicit 10pt Segoe UI ClearType font after creation via ApplyDialogFont.
}

void AppendControl(std::vector<BYTE>* data, const ControlSpec& control) {
    AlignToDword(data);
    AppendValue<DWORD>(data, control.style);
    AppendValue<DWORD>(data, control.extended_style);
    AppendValue<short>(data, control.x);
    AppendValue<short>(data, control.y);
    AppendValue<short>(data, control.width);
    AppendValue<short>(data, control.height);
    AppendValue<WORD>(data, control.id);
    AppendValue<WORD>(data, 0xFFFF);
    AppendValue<WORD>(data, control.window_class);
    AppendString(data, control.text);
    AppendValue<WORD>(data, 0);  // no creation data
}

std::vector<BYTE> BuildDialogTemplate() {
    std::vector<BYTE> data;
    data.reserve(2048);
    AppendDialogHeader(&data, static_cast<WORD>(std::size(kControls)));
    for (const ControlSpec& control : kControls) {
        AppendControl(&data, control);
    }
    return data;
}

struct DialogState;

// Edit controls draw their text from the top of the client area, so a field
// taller than one text line reads as top-heavy. Each field gets a thin
// subclass that insets the client area and repaints the inset strips.
struct EditSubclass {
    WNDPROC old_proc = nullptr;
    DialogState* state = nullptr;
};

struct ButtonSubclass {
    WNDPROC old_proc = nullptr;
    DialogState* state = nullptr;
};

struct ComboSubclass {
    WNDPROC old_proc = nullptr;
    DialogState* state = nullptr;
};

constexpr int kEditCount = 16;
constexpr int kButtonCount = 10;
constexpr int kComboCount = 4;

constexpr int kComboIds[kComboCount] = {
    kAuthCombo,
    kProxyTypeCombo,
    kProxyAuthCombo,
    kJumpAuthCombo,
};

bool IsComboControl(int control_id) {
    for (int combo_id : kComboIds) {
        if (combo_id == control_id) {
            return true;
        }
    }
    return false;
}

struct ScrollState {
    int max = 0;
    int page = 0;
    int offset = 0;
    int track_top = 0;
    int track_bottom = 0;
    int bar_left = 0;
    int bar_width = 0;
    int thumb_top = 0;
    int thumb_bottom = 0;
    bool visible = false;
    bool dragging = false;
    bool hover = false;
    bool mouse_tracking = false;
    int drag_start_y = 0;
    int drag_start_offset = 0;
};

struct DialogState {
    HWND hwnd = nullptr;
    ConnectionDraft draft;
    bool accepted = false;
    bool initialization_failed = false;
    bool initialized = false;
    bool auto_size = true;
    bool focus_password = false;
    std::wstring initial_notice;
    std::wstring error;
    HFONT dialog_font = nullptr;
    HWND header_cover = nullptr;
    HWND footer_cover = nullptr;
    HBRUSH background_brush = nullptr;
    HBRUSH field_brush = nullptr;
    HBRUSH divider_brush = nullptr;
    HBRUSH scroll_track_brush = nullptr;
    HBRUSH scroll_thumb_brush = nullptr;
    HBRUSH scroll_thumb_hot_brush = nullptr;
    int focused_control = 0;
    int combo_item_height = 0;
    bool target_auth_public = false;
    bool jump_auth_public = false;
    int selected_node = -1;
    bool node_port_parse_failed = false;
    int node_port_error_index = -1;
    ConnectionDraftError node_port_error;
    EditSubclass edits[kEditCount] = {};
    ButtonSubclass buttons[kButtonCount] = {};
    ComboSubclass combos[kComboCount] = {};
    ScrollState scroll;
};

void ScrollDialogBy(DialogState* state, int delta);
void ScrollControlIntoView(DialogState* state, HWND control);
int DluPixels(HWND hwnd, short dlu);

DialogState* StateFrom(HWND hwnd) {    return reinterpret_cast<DialogState*>(
        GetWindowLongPtrW(hwnd, DWLP_USER));
}

int DialogDpi(HWND hwnd) noexcept {
    HDC dc = GetDC(hwnd);
    if (dc == nullptr) {
        return 96;
    }
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(hwnd, dc);
    return dpi > 0 ? dpi : 96;
}

void FillClientRect(HDC dc, const RECT& rect, HBRUSH brush) {
    if (brush != nullptr) {
        FillRect(dc, &rect, brush);
    }
}

// Owner-drawn controls read their font from the dialog window, which still
// carries the template font. Prefer the explicitly created ClearType font so
// buttons and the combo match the labels and fields.
HFONT DialogFont(DialogState* state) {
    if (state != nullptr && state->dialog_font != nullptr) {
        return state->dialog_font;
    }
    if (state == nullptr || state->hwnd == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<HFONT>(SendMessageW(state->hwnd, WM_GETFONT, 0, 0));
}

// Fields use a quiet one-pixel frame. Focus changes only the frame color,
// which keeps the form calm while remaining obvious for keyboard users.
void DrawFieldFrame(DialogState* state, HDC dc, int control_id, int dpi) {
    if (state == nullptr || state->hwnd == nullptr || dc == nullptr) {
        return;
    }
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control == nullptr || !IsWindowVisible(control)) {
        return;
    }
    RECT field = {};
    if (!GetWindowRect(control, &field)) {
        return;
    }
    MapWindowPoints(HWND_DESKTOP, state->hwnd,
                    reinterpret_cast<POINT*>(&field), 2);
    const int pad = std::max(1, MulDiv(1, dpi, 96));
    InflateRect(&field, pad, pad);
    const bool focused = state->focused_control == control_id;
    HPEN pen = CreatePen(PS_SOLID, std::max(1, MulDiv(1, dpi, 96)),
                         focused ? kDialogAccent : DialogFieldBorderColor());
    if (pen == nullptr) {
        return;
    }
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    const int radius = std::max(3, MulDiv(5, dpi, 96));
    RoundRect(dc, field.left, field.top, field.right, field.bottom, radius,
              radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

// Keep owner-draw dispatch and painting on one list. A control that is in the
// tab order but missing here remains visible yet paints as an empty rectangle.
bool IsOwnerDrawButton(int control_id) {
    return control_id == kOkButton || control_id == kCancelButton ||
           control_id == kBrowseButton || control_id == kJumpBrowseButton ||
           control_id == kAddProxyButton || control_id == kAddJumpButton ||
           control_id == kDeleteNodeButton || control_id == kMoveUpButton ||
           control_id == kMoveDownButton;
}

// Buttons share the same corner radius as the fields. The secondary action
// is outlined rather than invisible, so both choices have equal visual weight
// without competing with the primary action.
void DrawOwnerButton(DialogState* state, const DRAWITEMSTRUCT& item, int dpi) {
    if (state == nullptr || item.hwndItem == nullptr) {
        return;
    }
    const bool primary = item.CtlID == kOkButton;
    const bool secondary = IsOwnerDrawButton(item.CtlID) && !primary;
    if (!primary && !secondary) {
        return;
    }
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool focused = (item.itemState & ODS_FOCUS) != 0;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;

    // The system erases owner-draw buttons before WM_DRAWITEM. Clear the
    // whole item with the dialog surface first so the transparent pixels
    // outside RoundRect do not reveal the default white window background.
    FillRect(item.hDC, &item.rcItem,
             state->background_brush != nullptr
                 ? state->background_brush
                 : GetSysColorBrush(COLOR_3DFACE));

    COLORREF fill = DialogButtonFaceColor();
    COLORREF border = DialogFieldBorderColor();
    COLORREF text = DialogTextColor();
    if (primary) {
        fill = disabled ? DialogButtonFaceColor()
                        : (pressed ? kDialogAccentPressed : kDialogAccent);
        border = fill;
        text = disabled ? DialogMutedTextColor() : RGB(255, 255, 255);
    } else {
        fill = pressed ? DialogButtonPressedColor() : DialogButtonFaceColor();
        border = focused ? kDialogAccent : DialogFieldBorderColor();
        text = disabled ? GetSysColor(COLOR_GRAYTEXT)
                        : (focused ? kDialogAccent : DialogTextColor());
    }

    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, std::max(1, MulDiv(1, dpi, 96)), border);
    HGDIOBJ old_brush = SelectObject(
        item.hDC, brush != nullptr ? brush : GetStockObject(NULL_BRUSH));
    HGDIOBJ old_pen =
        SelectObject(item.hDC, pen != nullptr ? pen : GetStockObject(NULL_PEN));
    const int radius = std::max(3, MulDiv(5, dpi, 96));
    RoundRect(item.hDC, item.rcItem.left, item.rcItem.top, item.rcItem.right,
              item.rcItem.bottom, radius, radius);
    SelectObject(item.hDC, old_pen);
    SelectObject(item.hDC, old_brush);
    if (pen != nullptr) {
        DeleteObject(pen);
    }
    if (brush != nullptr) {
        DeleteObject(brush);
    }

    wchar_t text_buffer[64] = {};
    GetWindowTextW(item.hwndItem, text_buffer,
                   static_cast<int>(std::size(text_buffer)));
    HFONT font = DialogFont(state);
    HGDIOBJ old_font = nullptr;
    if (font != nullptr) {
        old_font = SelectObject(item.hDC, font);
    }
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, text);
    RECT text_rect = item.rcItem;
    DrawTextW(item.hDC, text_buffer, -1, &text_rect,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (old_font != nullptr) {
        SelectObject(item.hDC, old_font);
    }
}

void DrawComboItem(DialogState* state, const DRAWITEMSTRUCT& item, int dpi) {
    if (state == nullptr || item.hwndItem == nullptr) {
        return;
    }
    const bool selection_field = item.itemID == static_cast<UINT>(-1);
    int index = static_cast<int>(item.itemID);
    if (selection_field) {
        index = static_cast<int>(
            SendMessageW(item.hwndItem, CB_GETCURSEL, 0, 0));
    }
    wchar_t text_buffer[128] = {};
    if (index >= 0) {
        SendMessageW(item.hwndItem, CB_GETLBTEXT, static_cast<WPARAM>(index),
                     reinterpret_cast<LPARAM>(text_buffer));
    }
    const bool selected =
        !selection_field && (item.itemState & ODS_SELECTED) != 0;
    const COLORREF fill = selected ? kDialogAccent : DialogFieldColor();
    const COLORREF text = selected ? RGB(255, 255, 255) : DialogTextColor();
    HBRUSH brush = CreateSolidBrush(fill);
    FillRect(item.hDC, &item.rcItem,
             brush != nullptr ? brush : GetSysColorBrush(COLOR_WINDOW));
    if (brush != nullptr) {
        DeleteObject(brush);
    }

    HFONT font = DialogFont(state);
    HGDIOBJ old_font = nullptr;
    if (font != nullptr) {
        old_font = SelectObject(item.hDC, font);
    }
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, text);
    RECT text_rect = item.rcItem;
    text_rect.left += std::max(2, MulDiv(8, dpi, 96));
    text_rect.right -= std::max(2, MulDiv(8, dpi, 96));
    DrawTextW(item.hDC, text_buffer, -1, &text_rect,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
                  DT_END_ELLIPSIS);
    if (old_font != nullptr) {
        SelectObject(item.hDC, old_font);
    }
}

void PaintComboSurface(DialogState* state, HWND combo, HDC dc) {
    if (state == nullptr || combo == nullptr || dc == nullptr) {
        return;
    }
    RECT client = {};
    GetClientRect(combo, &client);
    HBRUSH field =
        state->field_brush != nullptr ? state->field_brush
                                      : GetSysColorBrush(COLOR_WINDOW);
    FillClientRect(dc, client, field);

    const int dpi = DialogDpi(combo);
    const int arrow_width =
        std::max(18, MulDiv(GetSystemMetrics(SM_CXVSCROLL), dpi, 96));
    const int arrow_left = std::max(client.left, client.right - arrow_width);
    const int arrow_center_x = arrow_left + arrow_width / 2;
    const int arrow_center_y = (client.top + client.bottom) / 2;
    const int arrow_size = std::max(3, MulDiv(4, dpi, 96));
    POINT chevron[3] = {
        {arrow_center_x - arrow_size, arrow_center_y - arrow_size / 2},
        {arrow_center_x, arrow_center_y + arrow_size},
        {arrow_center_x + arrow_size, arrow_center_y - arrow_size / 2},
    };
    HPEN chevron_pen = CreatePen(PS_SOLID, 1, DialogMutedTextColor());
    HGDIOBJ old_pen = SelectObject(dc, chevron_pen);
    Polyline(dc, chevron, static_cast<int>(std::size(chevron)));
    SelectObject(dc, old_pen);
    if (chevron_pen != nullptr) {
        DeleteObject(chevron_pen);
    }

    const int selection = static_cast<int>(
        SendMessageW(combo, CB_GETCURSEL, 0, 0));
    wchar_t text_buffer[128] = {};
    if (selection >= 0) {
        SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(selection),
                     reinterpret_cast<LPARAM>(text_buffer));
    }
    HFONT font = DialogFont(state);
    HGDIOBJ old_font = nullptr;
    if (font != nullptr) {
        old_font = SelectObject(dc, font);
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, DialogTextColor());
    RECT text_rect = client;
    text_rect.left += std::max(2, MulDiv(8, dpi, 96));
    text_rect.right = arrow_left - std::max(2, MulDiv(4, dpi, 96));
    DrawTextW(dc, text_buffer, -1, &text_rect,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
                  DT_END_ELLIPSIS);
    if (old_font != nullptr) {
        SelectObject(dc, old_font);
    }
}

void ResizeComboDropList(DialogState* state, int control_id) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    HWND combo = GetDlgItem(state->hwnd, control_id);
    if (combo == nullptr) {
        return;
    }
    COMBOBOXINFO info = {};
    info.cbSize = sizeof(info);
    if (!GetComboBoxInfo(combo, &info) || info.hwndList == nullptr) {
        return;
    }
    const int dpi = DialogDpi(state->hwnd);
    int item_height = static_cast<int>(
        SendMessageW(combo, CB_GETITEMHEIGHT, 0, 0));
    if (item_height <= 0) {
        item_height = std::max(18, MulDiv(22, dpi, 96));
    }
    const int item_count =
        std::max(1, static_cast<int>(SendMessageW(combo, CB_GETCOUNT, 0, 0)));
    RECT list_rect = {};
    GetWindowRect(info.hwndList, &list_rect);
    const int width =
        std::max(1, static_cast<int>(list_rect.right - list_rect.left));
    const int height =
        item_height * item_count + std::max(2, MulDiv(2, dpi, 96));
    SetWindowPos(info.hwndList, nullptr, 0, 0, width, height,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK ComboSubclassProc(HWND hwnd, UINT message, WPARAM w_param,
                                   LPARAM l_param) {
    ComboSubclass* subclass = reinterpret_cast<ComboSubclass*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (subclass == nullptr || subclass->old_proc == nullptr) {
        return DefWindowProcW(hwnd, message, w_param, l_param);
    }
    DialogState* state = subclass->state;
    switch (message) {
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            HDC dc = BeginPaint(hwnd, &paint);
            PaintComboSurface(state, hwnd, dc);
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_PRINTCLIENT:
            PaintComboSurface(state, hwnd, reinterpret_cast<HDC>(w_param));
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_NCDESTROY: {
            WNDPROC old_proc = subclass->old_proc;
            subclass->old_proc = nullptr;
            subclass->state = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(old_proc));
            return CallWindowProcW(old_proc, hwnd, message, w_param, l_param);
        }
        case WM_KEYDOWN:
            if (state != nullptr && state->scroll.visible &&
                (w_param == VK_PRIOR || w_param == VK_NEXT)) {
                ScrollDialogBy(state, w_param == VK_PRIOR
                                          ? -state->scroll.page
                                          : state->scroll.page);
                return 0;
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message,
                                   w_param, l_param);
        case WM_MOUSEWHEEL:
            if (state != nullptr && state->scroll.visible) {
                SendMessageW(state->hwnd, WM_MOUSEWHEEL, w_param, l_param);
                return 0;
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message,
                                   w_param, l_param);
        default:
            return CallWindowProcW(subclass->old_proc, hwnd, message,
                                   w_param, l_param);
    }
}

void InstallComboSubclass(DialogState* state, int control_id, int slot) {
    if (state == nullptr || state->hwnd == nullptr || slot < 0 ||
        slot >= kComboCount) {
        return;
    }
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control == nullptr) {
        return;
    }
    ComboSubclass* subclass = &state->combos[slot];
    subclass->state = state;
    subclass->old_proc = reinterpret_cast<WNDPROC>(
        GetWindowLongPtrW(control, GWLP_WNDPROC));
    SetWindowLongPtrW(control, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(subclass));
    SetWindowLongPtrW(control, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(&ComboSubclassProc));
}

void PaintEditSurface(DialogState* state, HWND hwnd, HDC dc,
                      bool window_dc = false) {
    if (state == nullptr || hwnd == nullptr || dc == nullptr) {
        return;
    }
    RECT rect = {};
    if (window_dc) {
        RECT window = {};
        if (!GetWindowRect(hwnd, &window)) {
            return;
        }
        rect.right = window.right - window.left;
        rect.bottom = window.bottom - window.top;
    } else if (!GetClientRect(hwnd, &rect)) {
        return;
    }
    HBRUSH brush = state->field_brush != nullptr
                       ? state->field_brush
                       : GetSysColorBrush(COLOR_WINDOW);
    FillRect(dc, &rect, brush);
}

// Returns how far the client area must move down for the single text line to
// sit in the middle of the control, keeping one pixel of breathing room.
int EditVerticalInset(HWND hwnd) {
    RECT window = {};
    if (!GetWindowRect(hwnd, &window)) {
        return 0;
    }
    const int height = window.bottom - window.top;
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0));
    HDC dc = GetDC(hwnd);
    if (dc == nullptr) {
        return 0;
    }
    HGDIOBJ old_font = nullptr;
    if (font != nullptr) {
        old_font = SelectObject(dc, font);
    }
    TEXTMETRICW metrics = {};
    GetTextMetricsW(dc, &metrics);
    if (old_font != nullptr) {
        SelectObject(dc, old_font);
    }
    ReleaseDC(hwnd, dc);
    const int slack = height - metrics.tmHeight;
    return slack > 2 ? (slack - 2) / 2 : 0;
}

// The native edit control frees its previous text buffer without wiping it on
// WM_SETTEXT or destroy. Overwrite with an equal-length placeholder first so
// the freed heap copy no longer contains the secret.
void WipeEditText(HWND control) {
    if (control == nullptr) {
        return;
    }
    const int length = GetWindowTextLengthW(control);
    if (length > 0) {
        try {
            const std::wstring placeholder(static_cast<std::size_t>(length),
                                           L'*');
            SetWindowTextW(control, placeholder.c_str());
        } catch (...) {
        }
    }
    SetWindowTextW(control, L"");
}

void ClearSecretEdit(HWND dialog, int control_id) {
    if (dialog == nullptr) {
        return;
    }
    WipeEditText(GetDlgItem(dialog, control_id));
}

LRESULT CALLBACK EditSubclassProc(HWND hwnd, UINT message, WPARAM w_param,
                                  LPARAM l_param) {
    EditSubclass* subclass = reinterpret_cast<EditSubclass*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (subclass == nullptr || subclass->old_proc == nullptr) {
        return DefWindowProcW(hwnd, message, w_param, l_param);
    }
    switch (message) {
        case WM_NCCALCSIZE: {
            const int inset = EditVerticalInset(hwnd);
            if (w_param == FALSE) {
                RECT* rect = reinterpret_cast<RECT*>(l_param);
                const LRESULT result = CallWindowProcW(
                    subclass->old_proc, hwnd, message, w_param, l_param);
                if (inset > 0 && rect != nullptr) {
                    rect->top += inset;
                    rect->bottom -= inset;
                }
                return result;
            }
            NCCALCSIZE_PARAMS* params =
                reinterpret_cast<NCCALCSIZE_PARAMS*>(l_param);
            const LRESULT result = CallWindowProcW(subclass->old_proc, hwnd,
                                                   message, w_param, l_param);
            if (inset > 0 && params != nullptr) {
                params->rgrc[0].top += inset;
                params->rgrc[0].bottom -= inset;
            }
            return result;
        }
        case WM_ERASEBKGND:
            PaintEditSurface(subclass->state, hwnd,
                             reinterpret_cast<HDC>(w_param));
            return 1;
        case WM_NCPAINT: {
            HDC dc = GetWindowDC(hwnd);
            PaintEditSurface(subclass->state, hwnd, dc, true);
            if (dc != nullptr) {
                ReleaseDC(hwnd, dc);
            }
            return 0;
        }
        case WM_SETFONT: {
            const LRESULT result = CallWindowProcW(subclass->old_proc, hwnd,
                                                   message, w_param, l_param);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                             SWP_NOACTIVATE | SWP_FRAMECHANGED);
            return result;
        }
        case WM_KEYDOWN:
            if (subclass->state != nullptr &&
                subclass->state->scroll.visible &&
                (w_param == VK_PRIOR || w_param == VK_NEXT)) {
                ScrollDialogBy(subclass->state,
                               w_param == VK_PRIOR
                                   ? -subclass->state->scroll.page
                                   : subclass->state->scroll.page);
                return 0;
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message, w_param,
                                   l_param);
        case WM_MOUSEWHEEL:
            if (subclass->state != nullptr &&
                subclass->state->scroll.visible) {
                SendMessageW(subclass->state->hwnd, WM_MOUSEWHEEL, w_param,
                             l_param);
                return 0;
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message, w_param,
                                   l_param);
        case WM_DESTROY:
            if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & ES_PASSWORD) != 0) {
                WipeEditText(hwnd);
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message, w_param,
                                   l_param);
        case WM_NCDESTROY: {
            WNDPROC old_proc = subclass->old_proc;
            subclass->old_proc = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(old_proc));
            return CallWindowProcW(old_proc, hwnd, message, w_param, l_param);
        }
        default:
            return CallWindowProcW(subclass->old_proc, hwnd, message, w_param,
                                   l_param);
    }
}

void InstallEditSubclass(DialogState* state, int control_id, int slot) {
    if (state == nullptr || state->hwnd == nullptr || slot < 0 ||
        slot >= kEditCount) {
        return;
    }
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control == nullptr) {
        return;
    }
    EditSubclass* subclass = &state->edits[slot];
    subclass->state = state;
    subclass->old_proc = reinterpret_cast<WNDPROC>(
        GetWindowLongPtrW(control, GWLP_WNDPROC));
    SetWindowLongPtrW(control, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(subclass));
    SetWindowLongPtrW(control, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(&EditSubclassProc));
    SetWindowPos(control, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
}

LRESULT CALLBACK ButtonSubclassProc(HWND hwnd, UINT message, WPARAM w_param,
                                    LPARAM l_param) {
    ButtonSubclass* subclass = reinterpret_cast<ButtonSubclass*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (subclass == nullptr || subclass->old_proc == nullptr) {
        return DefWindowProcW(hwnd, message, w_param, l_param);
    }
    DialogState* state = subclass->state;
    switch (message) {
        case WM_SETFOCUS:
            if (state != nullptr) {
                ScrollControlIntoView(state, hwnd);
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message,
                                   w_param, l_param);
        case WM_KEYDOWN: {
            if (state == nullptr || !state->scroll.visible) {
                break;
            }
            const int line = std::max(12, DluPixels(state->hwnd,
                                                    kScrollLineDlu));
            int delta = 0;
            switch (w_param) {
                case VK_PRIOR:
                    delta = -state->scroll.page;
                    break;
                case VK_NEXT:
                    delta = state->scroll.page;
                    break;
                case VK_UP:
                    delta = -line;
                    break;
                case VK_DOWN:
                    delta = line;
                    break;
                case VK_HOME:
                    delta = -state->scroll.max;
                    break;
                case VK_END:
                    delta = state->scroll.max;
                    break;
                default:
                    break;
            }
            if (delta != 0) {
                ScrollDialogBy(state, delta);
                return 0;
            }
            break;
        }
        case WM_MOUSEWHEEL:
            if (state != nullptr && state->scroll.visible) {
                SendMessageW(state->hwnd, WM_MOUSEWHEEL, w_param, l_param);
                return 0;
            }
            return CallWindowProcW(subclass->old_proc, hwnd, message,
                                   w_param, l_param);
        case WM_NCDESTROY: {
            WNDPROC old_proc = subclass->old_proc;
            subclass->old_proc = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(old_proc));
            return CallWindowProcW(old_proc, hwnd, message, w_param, l_param);
        }
        default:
            break;
    }
    return CallWindowProcW(subclass->old_proc, hwnd, message, w_param,
                           l_param);
}

void InstallButtonSubclass(DialogState* state, int control_id, int slot) {
    if (state == nullptr || state->hwnd == nullptr || slot < 0 ||
        slot >= kButtonCount) {
        return;
    }
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control == nullptr) {
        return;
    }
    ButtonSubclass* subclass = &state->buttons[slot];
    subclass->state = state;
    subclass->old_proc = reinterpret_cast<WNDPROC>(
        GetWindowLongPtrW(control, GWLP_WNDPROC));
    SetWindowLongPtrW(control, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(subclass));
    SetWindowLongPtrW(control, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(&ButtonSubclassProc));
}

BOOL CALLBACK ApplyFontToChild(HWND child, LPARAM font) {
    SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(font), TRUE);
    return TRUE;
}

void ApplyDialogFont(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr ||
        state->dialog_font == nullptr) {
        return;
    }
    EnumChildWindows(state->hwnd, ApplyFontToChild,
                     reinterpret_cast<LPARAM>(state->dialog_font));
}

struct FormLayout {
    short chain_title_y = 0;
    short chain_list_y = 0;
    short chain_buttons_y = 0;
    short chain_hint_y = 0;
    short jump_check_y = 0;
    short jump_host_label_y = 0;
    short jump_host_field_y = 0;
    short jump_port_label_y = 0;
    short jump_port_field_y = 0;
    short jump_user_label_y = 0;
    short jump_user_field_y = 0;
    short jump_auth_label_y = 0;
    short jump_auth_field_y = 0;
    short jump_password_label_y = 0;
    short jump_password_field_y = 0;
    short jump_key_label_y = 0;
    short jump_key_field_y = 0;
    short jump_passphrase_label_y = 0;
    short jump_passphrase_field_y = 0;
    short proxy_type_label_y = 0;
    short proxy_type_field_y = 0;
    short proxy_host_label_y = 0;
    short proxy_host_field_y = 0;
    short proxy_port_label_y = 0;
    short proxy_port_field_y = 0;
    short proxy_auth_label_y = 0;
    short proxy_auth_field_y = 0;
    short proxy_username_label_y = 0;
    short proxy_username_field_y = 0;
    short proxy_password_label_y = 0;
    short proxy_password_field_y = 0;
    short password_label_y = 0;
    short password_field_y = 0;
    short key_label_y = 0;
    short key_field_y = 0;
    short passphrase_label_y = 0;
    short passphrase_field_y = 0;
    short error_y = 0;
    short button_y = 0;
    short dialog_height = 0;
};

constexpr short kRowPitch =
    static_cast<short>(kLabelHeight + kLabelGap + kFieldHeight + kRowGap);
constexpr short kFormTop = 40;

// RC-04-4: target fields, then the ordered chain editor (list + add/move/delete
// actions + selected-node form), then the dialog error row. Only the selected
// node editor kind is visible, so targeting a direct connection does not reserve
// space for proxy or jump detail rows.
FormLayout ComputeFormLayout(bool public_key, int selected_kind,
                             bool proxy_auth, bool jump_public_key) {
    constexpr int kNoNode = -1;
    constexpr int kProxyNode = 0;
    constexpr int kJumpNode = 1;
    FormLayout layout;
    short row = static_cast<short>(kFormTop + 2 * kRowPitch);

    layout.password_label_y = row;
    layout.password_field_y =
        static_cast<short>(row + kLabelHeight + kLabelGap);
    layout.key_label_y = layout.password_label_y;
    layout.key_field_y = layout.password_field_y;
    short bottom =
        static_cast<short>(layout.password_field_y + kFieldHeight);
    if (public_key) {
        layout.passphrase_label_y = static_cast<short>(bottom + kRowGap);
        layout.passphrase_field_y = static_cast<short>(
            layout.passphrase_label_y + kLabelHeight + kLabelGap);
        bottom = static_cast<short>(layout.passphrase_field_y + kFieldHeight);
    } else {
        layout.passphrase_label_y = layout.password_label_y;
        layout.passphrase_field_y = layout.password_field_y;
    }

    layout.chain_title_y = static_cast<short>(bottom + kBlockGap);
    layout.chain_list_y =
        static_cast<short>(layout.chain_title_y + kLabelHeight + 4);
    layout.chain_buttons_y =
        static_cast<short>(layout.chain_list_y + kChainListHeight + 6);
    layout.chain_hint_y =
        static_cast<short>(layout.chain_buttons_y + kSmallButtonHeight + 5);
    row = static_cast<short>(layout.chain_hint_y + kLabelHeight + kBlockGap);

    if (selected_kind == kProxyNode) {
        layout.proxy_type_label_y = row;
        layout.proxy_type_field_y =
            static_cast<short>(row + kLabelHeight + kLabelGap);
        row = static_cast<short>(row + kRowPitch);

        layout.proxy_host_label_y = row;
        layout.proxy_port_label_y = row;
        layout.proxy_host_field_y =
            static_cast<short>(row + kLabelHeight + kLabelGap);
        layout.proxy_port_field_y = layout.proxy_host_field_y;
        row = static_cast<short>(row + kRowPitch);

        layout.proxy_auth_label_y = row;
        layout.proxy_auth_field_y =
            static_cast<short>(row + kLabelHeight + kLabelGap);
        row = static_cast<short>(row + kRowPitch);

        if (proxy_auth) {
            layout.proxy_username_label_y = row;
            layout.proxy_password_label_y = row;
            layout.proxy_username_field_y =
                static_cast<short>(row + kLabelHeight + kLabelGap);
            layout.proxy_password_field_y = layout.proxy_username_field_y;
            row = static_cast<short>(row + kRowPitch);
        }
    } else if (selected_kind == kJumpNode) {
        layout.jump_host_label_y = row;
        layout.jump_port_label_y = row;
        layout.jump_host_field_y =
            static_cast<short>(row + kLabelHeight + kLabelGap);
        layout.jump_port_field_y = layout.jump_host_field_y;
        row = static_cast<short>(row + kRowPitch);

        layout.jump_user_label_y = row;
        layout.jump_auth_label_y = row;
        layout.jump_user_field_y =
            static_cast<short>(row + kLabelHeight + kLabelGap);
        layout.jump_auth_field_y = layout.jump_user_field_y;
        row = static_cast<short>(row + kRowPitch);

        if (jump_public_key) {
            layout.jump_key_label_y = row;
            layout.jump_key_field_y =
                static_cast<short>(row + kLabelHeight + kLabelGap);
            row = static_cast<short>(row + kRowPitch);
            layout.jump_passphrase_label_y = row;
            layout.jump_passphrase_field_y =
                static_cast<short>(row + kLabelHeight + kLabelGap);
            row = static_cast<short>(row + kRowPitch);
        } else {
            layout.jump_password_label_y = row;
            layout.jump_password_field_y =
                static_cast<short>(row + kLabelHeight + kLabelGap);
            row = static_cast<short>(row + kRowPitch);
        }
    } else {
        (void)kNoNode;
    }

    layout.error_y = static_cast<short>(row + 4);
    layout.button_y =
        static_cast<short>(layout.error_y + kErrorHeight + kButtonGap);
    layout.dialog_height =
        static_cast<short>(layout.button_y + kButtonHeight + kBottomMargin);
    return layout;
}

ConnectionChainNode* SelectedNode(DialogState* state) {
    if (state == nullptr || state->selected_node < 0 ||
        static_cast<std::size_t>(state->selected_node) >=
            state->draft.chain.size()) {
        return nullptr;
    }
    return &state->draft.chain[static_cast<std::size_t>(state->selected_node)];
}

ConnectionChainNodeKind SelectedKind(DialogState* state) {
    const ConnectionChainNode* node = SelectedNode(state);
    return node != nullptr ? node->kind : ConnectionChainNodeKind::kProxy;
}

int SelectedKindIndex(DialogState* state) {
    const ConnectionChainNode* node = SelectedNode(state);
    if (node == nullptr) {
        return -1;
    }
    return node->kind == ConnectionChainNodeKind::kJump ? 1 : 0;
}

bool ProxyAuthEnabled(DialogState* state) {
    const ConnectionChainNode* node = SelectedNode(state);
    if (node == nullptr || node->kind != ConnectionChainNodeKind::kProxy ||
        state->hwnd == nullptr) {
        return false;
    }
    return SendDlgItemMessageW(state->hwnd, kProxyAuthCombo, CB_GETCURSEL,
                               0, 0) == 1;
}

bool JumpPublicKey(DialogState* state) {
    const ConnectionChainNode* node = SelectedNode(state);
    if (node == nullptr || node->kind != ConnectionChainNodeKind::kJump ||
        state->hwnd == nullptr) {
        return false;
    }
    return SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_GETCURSEL,
                               0, 0) == 1;
}

FormLayout LayoutForState(DialogState* state) {
    const LRESULT auth_selection =
        state != nullptr && state->hwnd != nullptr
            ? SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_GETCURSEL, 0, 0)
            : 0;
    return ComputeFormLayout(auth_selection == 1, SelectedKindIndex(state),
                             ProxyAuthEnabled(state), JumpPublicKey(state));
}

const int kFormControlIds[] = {
    kHostLabel,            kHostEdit,
    kPortLabel,            kPortEdit,
    kUserLabel,            kUserEdit,
    kAuthLabel,            kAuthCombo,
    kPasswordLabel,        kPasswordEdit,
    kKeyLabel,             kKeyEdit,
    kBrowseButton,         kPassphraseLabel,
    kPassphraseEdit,       kChainTitle,
    kChainList,            kAddProxyButton,
    kAddJumpButton,        kDeleteNodeButton,
    kMoveUpButton,         kMoveDownButton,
    kChainHint,            kProxyTypeLabel,
    kProxyTypeCombo,       kProxyHostLabel,
    kProxyHostEdit,        kProxyPortLabel,
    kProxyPortEdit,        kProxyAuthLabel,
    kProxyAuthCombo,       kProxyUsernameLabel,
    kProxyUsernameEdit,    kProxyPasswordLabel,
    kProxyPasswordEdit,    kJumpHostLabel,
    kJumpHostEdit,         kJumpPortLabel,
    kJumpPortEdit,         kJumpUserLabel,
    kJumpUserEdit,         kJumpAuthLabel,
    kJumpAuthCombo,        kJumpPasswordLabel,
    kJumpPasswordEdit,     kJumpKeyLabel,
    kJumpKeyEdit,          kJumpBrowseButton,
    kJumpPassphraseLabel,  kJumpPassphraseEdit,
    kErrorText,
};

int DluPixels(HWND hwnd, short dlu) {
    RECT rect = {0, 0, 1, dlu};
    MapDialogRect(hwnd, &rect);
    return rect.bottom - rect.top;
}

void MoveFormControl(DialogState* state, int control_id, short x, short y,
                     short width, short height) {
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control == nullptr) {
        return;
    }
    RECT rect = {x, y, static_cast<short>(x + width),
                 static_cast<short>(y + height)};
    MapDialogRect(state->hwnd, &rect);
    const int offset = state->scroll.offset;
    SetWindowPos(control, nullptr, rect.left, rect.top - offset,
                 rect.right - rect.left, rect.bottom - rect.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void MoveFooterControls(DialogState* state) {
    RECT client = {};
    if (!GetClientRect(state->hwnd, &client)) {
        return;
    }
    RECT layout_x = {312, 0, 396, 1};
    RECT cancel_x = {220, 0, 304, 1};
    MapDialogRect(state->hwnd, &layout_x);
    MapDialogRect(state->hwnd, &cancel_x);
    const int button_y =
        client.bottom - DluPixels(state->hwnd,
                                  static_cast<short>(kBottomMargin +
                                                     kButtonHeight));
    const int button_height = DluPixels(state->hwnd, kButtonHeight);

    HWND ok = GetDlgItem(state->hwnd, kOkButton);
    HWND cancel = GetDlgItem(state->hwnd, kCancelButton);
    auto move_fixed_button = [&](HWND control, int x, int width) {
        if (control == nullptr) {
            return;
        }
        RECT current = {};
        if (GetWindowRect(control, &current)) {
            MapWindowPoints(HWND_DESKTOP, state->hwnd,
                            reinterpret_cast<POINT*>(&current), 2);
            if (current.left == x && current.top == button_y &&
                current.right == x + width &&
                current.bottom == button_y + button_height) {
                return;
            }
        }
        SetWindowPos(control, nullptr, x, button_y, width, button_height,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    };
    move_fixed_button(ok, layout_x.left, layout_x.right - layout_x.left);
    move_fixed_button(cancel, cancel_x.left, cancel_x.right - cancel_x.left);
}

void ApplyFormControlRegion(DialogState* state, HWND control) {
    if (state == nullptr || control == nullptr) {
        return;
    }
    if (!state->scroll.visible || state->scroll.max <= 0) {
        SetWindowRgn(control, nullptr, TRUE);
        return;
    }

    RECT window = {};
    if (!GetWindowRect(control, &window)) {
        return;
    }
    MapWindowPoints(HWND_DESKTOP, state->hwnd,
                    reinterpret_cast<POINT*>(&window), 2);
    RECT client = {};
    if (!GetClientRect(control, &client)) {
        return;
    }
    const int top =
        std::max(0, state->scroll.track_top - static_cast<int>(window.top));
    const int bottom = std::min(
        static_cast<int>(client.bottom),
        state->scroll.track_bottom - static_cast<int>(window.top));
    if (top >= bottom) {
        HRGN empty = CreateRectRgn(0, 0, 0, 0);
        if (empty != nullptr) {
            // SetWindowRgn takes ownership on success; delete only on failure.
            if (SetWindowRgn(control, empty, TRUE) == 0) {
                DeleteObject(empty);
            }
        }
        return;
    }
    if (top == 0 && bottom == client.bottom) {
        SetWindowRgn(control, nullptr, TRUE);
        return;
    }

    HRGN region = CreateRectRgn(0, top, client.right, bottom);
    if (region != nullptr) {
        // SetWindowRgn takes ownership on success; delete only on failure.
        if (SetWindowRgn(control, region, TRUE) == 0) {
            DeleteObject(region);
        }
    }
}

void ApplyFormControlRegions(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    for (int control_id : kFormControlIds) {
        ApplyFormControlRegion(state, GetDlgItem(state->hwnd, control_id));
    }
}

void MoveClipCover(DialogState* state, HWND cover, int x, int y, int width,
                   int height) {
    if (state == nullptr || cover == nullptr) {
        return;
    }
    SetWindowPos(cover, nullptr, x, y, width, height,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void EnsureClipSiblings(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    auto add_style = [&](int control_id) {
        HWND control = GetDlgItem(state->hwnd, control_id);
        if (control == nullptr) {
            return;
        }
        const LONG_PTR style = GetWindowLongPtrW(control, GWL_STYLE);
        SetWindowLongPtrW(control, GWL_STYLE, style | WS_CLIPSIBLINGS);
    };
    for (int control_id : kFormControlIds) {
        add_style(control_id);
    }
    add_style(kSubtitleText);
    add_style(kOkButton);
    add_style(kCancelButton);
    add_style(kHeaderCover);
    add_style(kFooterCover);
}

// Child window regions are not consistently honoured by every Win7 edit
// control drawing path. Opaque covers sit above the scrolling fields and
// below the fixed title/subtitle/footer buttons, so overflow is clipped by
// child-window composition instead of relying on a region the control may
// silently ignore.
void CreateClipCovers(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    auto create_cover = [&](int control_id) -> HWND {
        return CreateWindowExW(
            0, L"STATIC", L"",
            WS_CHILD | WS_VISIBLE | SS_OWNERDRAW,
            0, 0, 0, 0, state->hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(control_id)),
            instance, nullptr);
    };

    state->header_cover = create_cover(kHeaderCover);
    state->footer_cover = create_cover(kFooterCover);

    auto bring_to_top = [](HWND window) {
        if (window != nullptr) {
            SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    };
    bring_to_top(state->header_cover);
    bring_to_top(state->footer_cover);
    bring_to_top(GetDlgItem(state->hwnd, kSubtitleText));
    bring_to_top(GetDlgItem(state->hwnd, kOkButton));
    bring_to_top(GetDlgItem(state->hwnd, kCancelButton));
}

void UpdateScrollLayout(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const FormLayout layout = LayoutForState(state);
    RECT client = {};
    if (!GetClientRect(state->hwnd, &client)) {
        return;
    }

    const int header = DluPixels(state->hwnd, kFormTop);
    const int footer_height = DluPixels(state->hwnd, kFooterHeight);
    const int footer_top =
        std::max(0, static_cast<int>(client.bottom) - footer_height);
    const int content_bottom =
        DluPixels(state->hwnd,
                  static_cast<short>(layout.error_y + kErrorHeight));
    const int content_height = std::max(0, content_bottom - header);
    const int page = std::max(0, footer_top - header);
    const int max_offset = std::max(0, content_height - page);

    state->scroll.max = max_offset;
    state->scroll.page = page;
    state->scroll.track_top = header;
    state->scroll.track_bottom = footer_top;
    state->scroll.bar_width =
        std::max(1, DluPixels(state->hwnd, kScrollBarWidthDlu));
    const int margin =
        std::max(1, DluPixels(state->hwnd, kScrollBarMarginDlu));
    state->scroll.bar_left = client.right - margin - state->scroll.bar_width;
    state->scroll.visible = max_offset > 0 && page > 0;
    if (!state->scroll.visible) {
        state->scroll.hover = false;
        state->scroll.mouse_tracking = false;
    }

    if (state->scroll.offset < 0) {
        state->scroll.offset = 0;
    }
    if (state->scroll.offset > max_offset) {
        state->scroll.offset = max_offset;
    }

    const int track_height = std::max(0, footer_top - header);
    if (state->scroll.visible) {
        const int min_thumb = std::max(24, MulDiv(24, DialogDpi(state->hwnd), 96));
        int thumb_height =
            MulDiv(track_height, page, page + max_offset);
        thumb_height = std::max(min_thumb, thumb_height);
        thumb_height = std::min(track_height, thumb_height);
        state->scroll.thumb_top =
            header + (track_height - thumb_height) *
                         state->scroll.offset / max_offset;
        state->scroll.thumb_bottom = state->scroll.thumb_top + thumb_height;
    } else {
        state->scroll.thumb_top = header;
        state->scroll.thumb_bottom = header;
    }

    MoveFormControl(state, kHostLabel, kLeftMargin, kFormTop, kFieldWidth,
                    kLabelHeight);
    MoveFormControl(state, kHostEdit, kLeftMargin,
                    static_cast<short>(kFormTop + kLabelHeight + kLabelGap),
                    kHostWidth, kFieldHeight);
    MoveFormControl(state, kPortLabel, 310, kFormTop, kPortWidth, kLabelHeight);
    MoveFormControl(state, kPortEdit, 310,
                    static_cast<short>(kFormTop + kLabelHeight + kLabelGap),
                    kPortWidth, kFieldHeight);
    MoveFormControl(state, kUserLabel, kLeftMargin,
                    static_cast<short>(kFormTop + kRowPitch), kHalfWidth,
                    kLabelHeight);
    MoveFormControl(state, kUserEdit, kLeftMargin,
                    static_cast<short>(kFormTop + kRowPitch + kLabelHeight +
                                        kLabelGap),
                    kHalfWidth, kFieldHeight);
    MoveFormControl(state, kAuthLabel, 223,
                    static_cast<short>(kFormTop + kRowPitch), kHalfWidth,
                    kLabelHeight);
    MoveFormControl(state, kAuthCombo, 223,
                    static_cast<short>(kFormTop + kRowPitch + kLabelHeight +
                                        kLabelGap),
                    kHalfWidth, kFieldHeight);
    MoveFormControl(state, kChainTitle, kLeftMargin, layout.chain_title_y,
                    kFieldWidth, kLabelHeight);
    MoveFormControl(state, kChainList, kLeftMargin, layout.chain_list_y,
                    kFieldWidth, kChainListHeight);
    MoveFormControl(state, kAddProxyButton, kLeftMargin,
                    layout.chain_buttons_y, 76, kSmallButtonHeight);
    MoveFormControl(state, kAddJumpButton,
                    static_cast<short>(kLeftMargin + 84),
                    layout.chain_buttons_y, 76, kSmallButtonHeight);
    MoveFormControl(state, kDeleteNodeButton,
                    static_cast<short>(kLeftMargin + 168),
                    layout.chain_buttons_y, 60, kSmallButtonHeight);
    MoveFormControl(state, kMoveUpButton,
                    static_cast<short>(kLeftMargin + 236),
                    layout.chain_buttons_y, 60, kSmallButtonHeight);
    MoveFormControl(state, kMoveDownButton,
                    static_cast<short>(kLeftMargin + 304),
                    layout.chain_buttons_y, 60, kSmallButtonHeight);
    MoveFormControl(state, kChainHint, kLeftMargin, layout.chain_hint_y,
                    kFieldWidth, kLabelHeight);
    MoveFormControl(state, kJumpHostLabel, kLeftMargin,
                    layout.jump_host_label_y, kHostWidth, kLabelHeight);
    MoveFormControl(state, kJumpHostEdit, kLeftMargin,
                    layout.jump_host_field_y, kHostWidth, kFieldHeight);
    MoveFormControl(state, kJumpPortLabel, 310, layout.jump_port_label_y,
                    kPortWidth, kLabelHeight);
    MoveFormControl(state, kJumpPortEdit, 310, layout.jump_port_field_y,
                    kPortWidth, kFieldHeight);
    MoveFormControl(state, kJumpUserLabel, kLeftMargin,
                    layout.jump_user_label_y, kHalfWidth, kLabelHeight);
    MoveFormControl(state, kJumpUserEdit, kLeftMargin,
                    layout.jump_user_field_y, kHalfWidth, kFieldHeight);
    MoveFormControl(state, kJumpAuthLabel, 223, layout.jump_auth_label_y,
                    kHalfWidth, kLabelHeight);
    MoveFormControl(state, kJumpAuthCombo, 223, layout.jump_auth_field_y,
                    kHalfWidth, kFieldHeight);
    MoveFormControl(state, kJumpPasswordLabel, kLeftMargin,
                    layout.jump_password_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kJumpPasswordEdit, kLeftMargin,
                    layout.jump_password_field_y, kFieldWidth, kFieldHeight);
    MoveFormControl(state, kJumpKeyLabel, kLeftMargin,
                    layout.jump_key_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kJumpKeyEdit, kLeftMargin, layout.jump_key_field_y,
                    kKeyEditWidth, kFieldHeight);
    MoveFormControl(state, kJumpBrowseButton,
                    static_cast<short>(kLeftMargin + kKeyEditWidth +
                                       kBrowseGap),
                    layout.jump_key_field_y, kBrowseWidth, kFieldHeight);
    MoveFormControl(state, kJumpPassphraseLabel, kLeftMargin,
                    layout.jump_passphrase_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kJumpPassphraseEdit, kLeftMargin,
                    layout.jump_passphrase_field_y, kFieldWidth, kFieldHeight);
    MoveFormControl(state, kProxyTypeLabel, kLeftMargin,
                    layout.proxy_type_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kProxyTypeCombo, kLeftMargin,
                    layout.proxy_type_field_y, kFieldWidth, kFieldHeight);
    MoveFormControl(state, kProxyHostLabel, kLeftMargin,
                    layout.proxy_host_label_y, kHostWidth, kLabelHeight);
    MoveFormControl(state, kProxyHostEdit, kLeftMargin,
                    layout.proxy_host_field_y, kHostWidth, kFieldHeight);
    MoveFormControl(state, kProxyPortLabel, 310, layout.proxy_port_label_y,
                    kPortWidth, kLabelHeight);
    MoveFormControl(state, kProxyPortEdit, 310, layout.proxy_port_field_y,
                    kPortWidth, kFieldHeight);
    MoveFormControl(state, kProxyAuthLabel, kLeftMargin,
                    layout.proxy_auth_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kProxyAuthCombo, kLeftMargin,
                    layout.proxy_auth_field_y, kFieldWidth, kFieldHeight);
    MoveFormControl(state, kProxyUsernameLabel, kLeftMargin,
                    layout.proxy_username_label_y, kHalfWidth, kLabelHeight);
    MoveFormControl(state, kProxyUsernameEdit, kLeftMargin,
                    layout.proxy_username_field_y, kHalfWidth, kFieldHeight);
    MoveFormControl(state, kProxyPasswordLabel, 223,
                    layout.proxy_password_label_y, kHalfWidth, kLabelHeight);
    MoveFormControl(state, kProxyPasswordEdit, 223,
                    layout.proxy_password_field_y, kHalfWidth, kFieldHeight);
    MoveFormControl(state, kPasswordLabel, kLeftMargin, layout.password_label_y,
                    kFieldWidth, kLabelHeight);
    MoveFormControl(state, kPasswordEdit, kLeftMargin, layout.password_field_y,
                    kFieldWidth, kFieldHeight);
    MoveFormControl(state, kKeyLabel, kLeftMargin, layout.key_label_y,
                    kFieldWidth, kLabelHeight);
    MoveFormControl(state, kKeyEdit, kLeftMargin, layout.key_field_y,
                    kKeyEditWidth, kFieldHeight);
    MoveFormControl(state, kBrowseButton,
                    static_cast<short>(kLeftMargin + kKeyEditWidth +
                                       kBrowseGap),
                    layout.key_field_y, kBrowseWidth, kFieldHeight);
    MoveFormControl(state, kPassphraseLabel, kLeftMargin,
                    layout.passphrase_label_y, kFieldWidth, kLabelHeight);
    MoveFormControl(state, kPassphraseEdit, kLeftMargin,
                    layout.passphrase_field_y, kFieldWidth, kFieldHeight);
    MoveFormControl(state, kErrorText, kLeftMargin, layout.error_y,
                    kFieldWidth, kErrorHeight);
    MoveClipCover(state, state->header_cover, 0, 0, client.right, header);
    MoveClipCover(state, state->footer_cover, 0, footer_top, client.right,
                  std::max(0, static_cast<int>(client.bottom) - footer_top));
    MoveFooterControls(state);
    ApplyFormControlRegions(state);
    RedrawWindow(state->hwnd, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void ScrollDialogBy(DialogState* state, int delta) {
    if (state == nullptr || state->scroll.max <= 0) {
        return;
    }
    int offset = state->scroll.offset + delta;
    if (offset < 0) {
        offset = 0;
    }
    if (offset > state->scroll.max) {
        offset = state->scroll.max;
    }
    if (offset == state->scroll.offset) {
        return;
    }
    state->scroll.offset = offset;
    UpdateScrollLayout(state);
}

void ScrollControlIntoView(DialogState* state, HWND control) {
    if (state == nullptr || control == nullptr || !state->scroll.visible) {
        return;
    }
    RECT rect = {};
    if (!GetWindowRect(control, &rect)) {
        return;
    }
    MapWindowPoints(HWND_DESKTOP, state->hwnd,
                    reinterpret_cast<POINT*>(&rect), 2);
    const int margin = std::max(4, DluPixels(state->hwnd, 4));
    int delta = 0;
    if (rect.top < state->scroll.track_top + margin) {
        delta = rect.top - (state->scroll.track_top + margin);
    } else if (rect.bottom > state->scroll.track_bottom - margin) {
        delta = rect.bottom - (state->scroll.track_bottom - margin);
    }
    if (delta != 0) {
        ScrollDialogBy(state, delta);
    }
}

void DrawScrollBar(DialogState* state, HDC dc) {
    if (state == nullptr || dc == nullptr || !state->scroll.visible ||
        state->scroll.bar_width <= 0) {
        return;
    }
    RECT track = {state->scroll.bar_left, state->scroll.track_top,
                  state->scroll.bar_left + state->scroll.bar_width,
                  state->scroll.track_bottom};
    FillClientRect(dc, track, state->scroll_track_brush);

    RECT thumb = {state->scroll.bar_left, state->scroll.thumb_top,
                  state->scroll.bar_left + state->scroll.bar_width,
                  state->scroll.thumb_bottom};
    HBRUSH brush = state->scroll.dragging || state->scroll.hover
                       ? state->scroll_thumb_hot_brush
                       : state->scroll_thumb_brush;
    if (brush == nullptr) {
        return;
    }
    HPEN pen = CreatePen(PS_SOLID, 1, DialogFieldBorderColor());
    if (pen == nullptr) {
        return;
    }
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, brush);
    const int radius = std::max(2, MulDiv(4, DialogDpi(state->hwnd), 96));
    RoundRect(dc, thumb.left, thumb.top, thumb.right, thumb.bottom, radius,
              radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

void ResizeDialogDlu(DialogState* state, short height_dlu) {
    RECT desired = {0, 0, 1, height_dlu};
    MapDialogRect(state->hwnd, &desired);
    RECT window = {};
    RECT client = {};
    if (!GetWindowRect(state->hwnd, &window) ||
        !GetClientRect(state->hwnd, &client)) {
        return;
    }
    const int frame = (window.bottom - window.top) - client.bottom;
    const int target = (desired.bottom - desired.top) + frame;
    if (target <= 0) {
        return;
    }

    // Keep the vertical centre when the dialog grows or shrinks, then fit the
    // final rectangle to the monitor's usable area so a tall public-key
    // layout cannot put the footer below the taskbar on a small work area.
    const int desired_top =
        window.top - (target - (window.bottom - window.top)) / 2;
    RECT requested = {window.left, desired_top, window.right,
                      desired_top + target};

    RECT work_area = {};
    HMONITOR monitor = MonitorFromWindow(state->hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE) {
        work_area = info.rcWork;
        requested = connection_dialog_internal::ClampDialogRectToWorkArea(
            requested, work_area);
    }

    if (requested.left == window.left && requested.top == window.top &&
        requested.right == window.right && requested.bottom == window.bottom) {
        return;
    }
    SetWindowPos(state->hwnd, nullptr, requested.left, requested.top,
                 requested.right - requested.left,
                 requested.bottom - requested.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void ClampDialogToWorkArea(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    RECT window = {};
    if (!GetWindowRect(state->hwnd, &window)) {
        return;
    }
    HMONITOR monitor = MonitorFromWindow(state->hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (monitor == nullptr || GetMonitorInfoW(monitor, &info) == FALSE) {
        return;
    }
    const RECT requested = connection_dialog_internal::ClampDialogRectToWorkArea(
        window, info.rcWork);
    if (requested.left == window.left && requested.top == window.top &&
        requested.right == window.right && requested.bottom == window.bottom) {
        return;
    }
    SetWindowPos(state->hwnd, nullptr, requested.left, requested.top,
                 requested.right - requested.left,
                 requested.bottom - requested.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

// A drop-down list shows exactly one item tall, so its closed field follows
// the item height instead of the window height. Matching the item height to
// the edit height keeps both kinds of field the same size.
void SyncComboHeight(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    RECT field = {0, 0, 1, kFieldHeight};
    MapDialogRect(state->hwnd, &field);
    const int target = field.bottom - field.top;
    if (target <= 0) {
        return;
    }
    for (int control_id : kComboIds) {
        HWND combo = GetDlgItem(state->hwnd, control_id);
        if (combo == nullptr) {
            continue;
        }
        SendMessageW(combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), target);
        SendMessageW(combo, CB_SETITEMHEIGHT, 0, target);
        RECT window = {};
        if (GetWindowRect(combo, &window)) {
            SetWindowPos(combo, nullptr, 0, 0, window.right - window.left,
                         target, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    state->combo_item_height = target;
}

void LayoutDialog(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const FormLayout layout = LayoutForState(state);

    // Fit the initial dialog to its content and the monitor. After that the
    // user's chosen size is preserved when switching authentication methods;
    // the scroll viewport handles any content that no longer fits.
    if (state->auto_size) {
        ResizeDialogDlu(state, layout.dialog_height);
    } else {
        ClampDialogToWorkArea(state);
    }
    SyncComboHeight(state);
    UpdateScrollLayout(state);
}

void PaintDialogSurface(DialogState* state, HDC dc) {
    if (state == nullptr || state->hwnd == nullptr || dc == nullptr) {
        return;
    }
    RECT client = {};
    GetClientRect(state->hwnd, &client);
    FillClientRect(dc, client, state->background_brush);

    const int dpi = DialogDpi(state->hwnd);
    const int saved_dc = SaveDC(dc);
    if (saved_dc != 0) {
        IntersectClipRect(dc, 0, state->scroll.track_top, client.right,
                          state->scroll.track_bottom);
    }
    DrawFieldFrame(state, dc, kHostEdit, dpi);
    DrawFieldFrame(state, dc, kPortEdit, dpi);
    DrawFieldFrame(state, dc, kUserEdit, dpi);
    DrawFieldFrame(state, dc, kAuthCombo, dpi);
    DrawFieldFrame(state, dc, kChainList, dpi);
    DrawFieldFrame(state, dc, kJumpHostEdit, dpi);
    DrawFieldFrame(state, dc, kJumpPortEdit, dpi);
    DrawFieldFrame(state, dc, kJumpUserEdit, dpi);
    DrawFieldFrame(state, dc, kJumpAuthCombo, dpi);
    DrawFieldFrame(state, dc, kJumpPasswordEdit, dpi);
    DrawFieldFrame(state, dc, kJumpKeyEdit, dpi);
    DrawFieldFrame(state, dc, kJumpPassphraseEdit, dpi);
    DrawFieldFrame(state, dc, kProxyTypeCombo, dpi);
    DrawFieldFrame(state, dc, kProxyHostEdit, dpi);
    DrawFieldFrame(state, dc, kProxyPortEdit, dpi);
    DrawFieldFrame(state, dc, kProxyAuthCombo, dpi);
    DrawFieldFrame(state, dc, kProxyUsernameEdit, dpi);
    DrawFieldFrame(state, dc, kProxyPasswordEdit, dpi);
    DrawFieldFrame(state, dc, kPasswordEdit, dpi);
    DrawFieldFrame(state, dc, kKeyEdit, dpi);
    DrawFieldFrame(state, dc, kPassphraseEdit, dpi);
    if (saved_dc != 0) {
        RestoreDC(dc, saved_dc);
    }

    if (state->scroll.track_bottom > state->scroll.track_top) {
        RECT xrect = {kLeftMargin, 0,
                      static_cast<short>(kLeftMargin + kFieldWidth), 1};
        MapDialogRect(state->hwnd, &xrect);
        RECT divider = {xrect.left, state->scroll.track_bottom, xrect.right,
                        state->scroll.track_bottom +
                            std::max(1, DluPixels(state->hwnd, 1))};
        FillClientRect(dc, divider, state->divider_brush);
    }
    DrawScrollBar(state, dc);
}

void CreateDialogBrushes(DialogState* state) {
    if (state == nullptr) {
        return;
    }
    state->background_brush = CreateSolidBrush(DialogBackgroundColor());
    state->field_brush = CreateSolidBrush(DialogFieldColor());
    state->divider_brush = CreateSolidBrush(DialogDividerColor());
    state->scroll_track_brush = CreateSolidBrush(DialogScrollTrackColor());
    state->scroll_thumb_brush = CreateSolidBrush(DialogScrollThumbColor());
    state->scroll_thumb_hot_brush = CreateSolidBrush(DialogScrollThumbHotColor());
}

void DestroyDialogBrushes(DialogState* state) noexcept {
    if (state == nullptr) {
        return;
    }
    if (state->background_brush != nullptr) {
        DeleteObject(state->background_brush);
        state->background_brush = nullptr;
    }
    if (state->field_brush != nullptr) {
        DeleteObject(state->field_brush);
        state->field_brush = nullptr;
    }
    if (state->divider_brush != nullptr) {
        DeleteObject(state->divider_brush);
        state->divider_brush = nullptr;
    }
    if (state->scroll_track_brush != nullptr) {
        DeleteObject(state->scroll_track_brush);
        state->scroll_track_brush = nullptr;
    }
    if (state->scroll_thumb_brush != nullptr) {
        DeleteObject(state->scroll_thumb_brush);
        state->scroll_thumb_brush = nullptr;
    }
    if (state->scroll_thumb_hot_brush != nullptr) {
        DeleteObject(state->scroll_thumb_hot_brush);
        state->scroll_thumb_hot_brush = nullptr;
    }
}

void CreateDialogResources(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    CreateDialogBrushes(state);

    // Recreate the template font explicitly so every control renders with
    // ClearType instead of the system default quality.
    LOGFONTW logfont = {};
    logfont.lfHeight = -MulDiv(10, DialogDpi(state->hwnd), 72);
    logfont.lfWeight = FW_NORMAL;
    logfont.lfCharSet = DEFAULT_CHARSET;
    logfont.lfQuality = CLEARTYPE_QUALITY;
    logfont.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
    lstrcpyW(logfont.lfFaceName, L"Segoe UI");
    state->dialog_font = CreateFontIndirectW(&logfont);
}

void DestroyDialogResources(DialogState* state) noexcept {
    if (state == nullptr) {
        return;
    }
    if (state->dialog_font != nullptr) {
        DeleteObject(state->dialog_font);
        state->dialog_font = nullptr;
    }
    DestroyDialogBrushes(state);
}

class WideSecretGuard {
public:
    explicit WideSecretGuard(std::wstring* value) noexcept : value_(value) {}
    ~WideSecretGuard() {
        if (armed_) {
            secure::WipeWideString(*value_);
        }
    }

    WideSecretGuard(const WideSecretGuard&) = delete;
    WideSecretGuard& operator=(const WideSecretGuard&) = delete;

    void Release() noexcept { armed_ = false; }

private:
    std::wstring* value_;
    bool armed_ = true;
};

bool GetControlText(HWND hwnd, int id, std::wstring* value,
                    ConnectionDraftError* error) {
    if (value == nullptr) {
        if (error != nullptr) {
            error->field = ConnectionDraftField::kNone;
            error->message = L"内部错误：文本输出为空";
        }
        return false;
    }
    value->clear();
    HWND control = GetDlgItem(hwnd, id);
    if (control == nullptr) {
        if (error != nullptr) {
            error->field = ConnectionDraftField::kNone;
            error->message = L"内部错误：连接对话框控件缺失";
        }
        return false;
    }

    try {
        const int length = GetWindowTextLengthW(control);
        if (length < 0) {
            if (error != nullptr) {
                error->field = ConnectionDraftField::kNone;
                error->message = L"无法读取连接字段";
            }
            return false;
        }
        std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
        WideSecretGuard guard(&text);
        const int copied =
            GetWindowTextW(control, text.data(), length + 1);
        if (copied < 0) {
            if (error != nullptr) {
                error->field = ConnectionDraftField::kNone;
                error->message = L"无法读取连接字段";
            }
            return false;
        }
        text.resize(static_cast<std::size_t>(copied));
        *value = std::move(text);
        guard.Release();
        return true;
    } catch (...) {
        if (error != nullptr) {
            error->field = ConnectionDraftField::kNone;
            error->message = L"内存不足";
        }
        return false;
    }
}

void ClearPasswordEdits(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const int control_ids[] = {
        kPasswordEdit,      kPassphraseEdit,     kProxyPasswordEdit,
        kJumpPasswordEdit, kJumpPassphraseEdit,
    };
    for (int control_id : control_ids) {
        ClearSecretEdit(state->hwnd, control_id);
    }
}

void UpdateAuthFields(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const LRESULT selection =
        SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_GETCURSEL, 0, 0);
    const bool public_key = selection == 1;
    if (public_key != state->target_auth_public) {
        // R-10: switching target authentication must not leave the unused
        // secret in either the hidden edit control or the draft. Mirror the
        // jump-hop cleanup, but keep private_key_path: it is not a secret and
        // may be reused when switching back.
        if (public_key) {
            ClearSecretEdit(state->hwnd, kPasswordEdit);
        } else {
            ClearSecretEdit(state->hwnd, kPassphraseEdit);
        }
        secure::WipeWideString(state->draft.password);
        secure::WipeWideString(state->draft.passphrase);
    }
    state->target_auth_public = public_key;
    ShowWindow(GetDlgItem(state->hwnd, kPasswordLabel),
               public_key ? SW_HIDE : SW_SHOW);
    ShowWindow(GetDlgItem(state->hwnd, kPasswordEdit),
               public_key ? SW_HIDE : SW_SHOW);
    ShowWindow(GetDlgItem(state->hwnd, kKeyLabel),
               public_key ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(state->hwnd, kKeyEdit),
               public_key ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(state->hwnd, kBrowseButton),
               public_key ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(state->hwnd, kPassphraseLabel),
               public_key ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(state->hwnd, kPassphraseEdit),
               public_key ? SW_SHOW : SW_HIDE);
    LayoutDialog(state);
    HWND focused = GetDlgItem(state->hwnd, state->focused_control);
    if (focused != nullptr && IsWindowVisible(focused)) {
        ScrollControlIntoView(state, focused);
    }
    InvalidateRect(state->hwnd, nullptr, TRUE);
}

int ProxyTypeIndex(ssh::SshProxyType type) {
    return type == ssh::SshProxyType::kSocks5 ? 1 : 0;
}

ssh::SshProxyType ProxyTypeFromIndex(int index) {
    return index == 1 ? ssh::SshProxyType::kSocks5
                      : ssh::SshProxyType::kHttpConnect;
}

int ProxyAuthIndex(ssh::SshProxyAuthMethod method) {
    return method == ssh::SshProxyAuthMethod::kUsernamePassword ? 1 : 0;
}

ssh::SshProxyAuthMethod ProxyAuthFromIndex(int index) {
    return index == 1 ? ssh::SshProxyAuthMethod::kUsernamePassword
                      : ssh::SshProxyAuthMethod::kNone;
}

std::wstring ChainNodeText(const ConnectionChainNode& node,
                           std::size_t index) {
    std::wstring text = std::to_wstring(index + 1) + L". ";
    if (node.kind == ConnectionChainNodeKind::kProxy) {
        text += L"代理 · ";
        text += node.proxy.type == ssh::SshProxyType::kSocks5 ? L"SOCKS5"
                                                              : L"HTTP CONNECT";
        text += L" · ";
        text += node.proxy.host.empty() ? L"（未填写主机）" : node.proxy.host;
        if (node.proxy.port != 0) {
            text += L":" + std::to_wstring(node.proxy.port);
        }
        return text;
    }
    text += L"跳板 · ";
    if (!node.jump.endpoint.user.empty()) {
        text += node.jump.endpoint.user + L"@";
    }
    text += node.jump.endpoint.host.empty() ? L"（未填写主机）"
                                            : node.jump.endpoint.host;
    if (node.jump.endpoint.port != 0) {
        text += L":" + std::to_wstring(node.jump.endpoint.port);
    }
    return text;
}

void RefreshChainList(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    HWND list = GetDlgItem(state->hwnd, kChainList);
    if (list == nullptr) {
        return;
    }
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (std::size_t i = 0; i < state->draft.chain.size(); ++i) {
        const std::wstring text = ChainNodeText(state->draft.chain[i], i);
        SendMessageW(list, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(text.c_str()));
    }
    SendMessageW(list, LB_SETCURSEL,
                 state->selected_node >= 0
                     ? static_cast<WPARAM>(state->selected_node)
                     : static_cast<WPARAM>(-1),
                 0);
}

void UpdateChainActionState(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    std::size_t jumps = 0;
    std::size_t proxies = 0;
    for (const ConnectionChainNode& node : state->draft.chain) {
        if (node.kind == ConnectionChainNodeKind::kJump) {
            ++jumps;
        } else {
            ++proxies;
        }
    }
    const std::size_t total = state->draft.chain.size();
    const bool can_add_proxy = proxies < ssh::kMaxSshProxyHops && total < 8;
    const bool can_add_jump = jumps < ssh::kMaxSshJumpHops && total < 8;
    const int selected = state->selected_node;
    const bool has_selection =
        selected >= 0 && static_cast<std::size_t>(selected) < total;
    EnableWindow(GetDlgItem(state->hwnd, kAddProxyButton), can_add_proxy);
    EnableWindow(GetDlgItem(state->hwnd, kAddJumpButton), can_add_jump);
    EnableWindow(GetDlgItem(state->hwnd, kDeleteNodeButton), has_selection);
    EnableWindow(GetDlgItem(state->hwnd, kMoveUpButton),
                 has_selection && selected > 0);
    EnableWindow(GetDlgItem(state->hwnd, kMoveDownButton),
                 has_selection &&
                     static_cast<std::size_t>(selected + 1) < total);

    std::wstring hint;
    if (total == 0) {
        hint = L"尚未添加节点，将直接连接目标";
    } else if (total >= 8) {
        hint = L"链路节点已达上限（8）";
    } else if (proxies >= ssh::kMaxSshProxyHops &&
               jumps >= ssh::kMaxSshJumpHops) {
        hint = L"跳板和代理均已达上限（4）";
    } else if (proxies >= ssh::kMaxSshProxyHops) {
        hint = L"代理已达上限（4），无法继续添加代理";
    } else if (jumps >= ssh::kMaxSshJumpHops) {
        hint = L"跳板已达上限（4），无法继续添加跳板";
    } else {
        hint = L"节点共 " + std::to_wstring(total) + L" 个（跳板 " +
               std::to_wstring(jumps) + L"，代理 " + std::to_wstring(proxies) +
               L"）";
    }
    SetDlgItemTextW(state->hwnd, kChainHint, hint.c_str());
}

void ShowControlState(DialogState* state, int control_id, bool visible) {
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control != nullptr) {
        ShowWindow(control, visible ? SW_SHOW : SW_HIDE);
    }
}

void UpdateNodeVisibility(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const ConnectionChainNode* node = SelectedNode(state);
    const bool proxy = node != nullptr &&
                       node->kind == ConnectionChainNodeKind::kProxy;
    const bool jump = node != nullptr &&
                      node->kind == ConnectionChainNodeKind::kJump;
    const bool proxy_auth = proxy && ProxyAuthEnabled(state);
    const bool jump_public = jump && JumpPublicKey(state);

    const int proxy_fields[] = {
        kProxyTypeLabel, kProxyTypeCombo, kProxyHostLabel, kProxyHostEdit,
        kProxyPortLabel, kProxyPortEdit, kProxyAuthLabel, kProxyAuthCombo,
    };
    for (int id : proxy_fields) {
        ShowControlState(state, id, proxy);
    }
    const int proxy_auth_fields[] = {
        kProxyUsernameLabel, kProxyUsernameEdit,
        kProxyPasswordLabel, kProxyPasswordEdit,
    };
    for (int id : proxy_auth_fields) {
        ShowControlState(state, id, proxy_auth);
    }
    const int jump_fields[] = {
        kJumpHostLabel, kJumpHostEdit, kJumpPortLabel, kJumpPortEdit,
        kJumpUserLabel, kJumpUserEdit, kJumpAuthLabel, kJumpAuthCombo,
    };
    for (int id : jump_fields) {
        ShowControlState(state, id, jump);
    }
    ShowControlState(state, kJumpPasswordLabel, jump && !jump_public);
    ShowControlState(state, kJumpPasswordEdit, jump && !jump_public);
    const int jump_key_fields[] = {
        kJumpKeyLabel, kJumpKeyEdit, kJumpBrowseButton,
        kJumpPassphraseLabel, kJumpPassphraseEdit,
    };
    for (int id : jump_key_fields) {
        ShowControlState(state, id, jump && jump_public);
    }
}

void LoadNodeEditor(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    ClearSecretEdit(state->hwnd, kProxyPasswordEdit);
    ClearSecretEdit(state->hwnd, kJumpPasswordEdit);
    ClearSecretEdit(state->hwnd, kJumpPassphraseEdit);
    const ConnectionChainNode* node = SelectedNode(state);
    if (node == nullptr) {
        state->jump_auth_public = false;
        UpdateNodeVisibility(state);
        return;
    }
    if (node->kind == ConnectionChainNodeKind::kProxy) {
        SendDlgItemMessageW(state->hwnd, kProxyTypeCombo, CB_SETCURSEL,
                            static_cast<WPARAM>(
                                ProxyTypeIndex(node->proxy.type)),
                            0);
        SendDlgItemMessageW(
            state->hwnd, kProxyAuthCombo, CB_SETCURSEL,
            static_cast<WPARAM>(ProxyAuthIndex(node->proxy.auth_method)), 0);
        SetDlgItemTextW(state->hwnd, kProxyHostEdit,
                        node->proxy.host.c_str());
        const std::wstring port =
            node->proxy.port == 0 ? L"" : std::to_wstring(node->proxy.port);
        SetDlgItemTextW(state->hwnd, kProxyPortEdit, port.c_str());
        SetDlgItemTextW(state->hwnd, kProxyUsernameEdit,
                        node->proxy.username.c_str());
        SetDlgItemTextW(state->hwnd, kProxyPasswordEdit,
                        node->proxy.password.c_str());
        state->jump_auth_public = false;
    } else {
        const int auth_index =
            node->jump.auth.method == ssh::SshAuthMethod::kPublicKey ? 1 : 0;
        SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_SETCURSEL,
                            static_cast<WPARAM>(auth_index), 0);
        SetDlgItemTextW(state->hwnd, kJumpHostEdit,
                        node->jump.endpoint.host.c_str());
        const std::wstring port = node->jump.endpoint.port == 0
                                      ? L""
                                      : std::to_wstring(node->jump.endpoint.port);
        SetDlgItemTextW(state->hwnd, kJumpPortEdit, port.c_str());
        SetDlgItemTextW(state->hwnd, kJumpUserEdit,
                        node->jump.endpoint.user.c_str());
        SetDlgItemTextW(state->hwnd, kJumpPasswordEdit,
                        node->jump.auth.password.c_str());
        SetDlgItemTextW(state->hwnd, kJumpKeyEdit,
                        node->jump.auth.private_key_path.c_str());
        SetDlgItemTextW(state->hwnd, kJumpPassphraseEdit,
                        node->jump.auth.passphrase.c_str());
        state->jump_auth_public = auth_index == 1;
    }
    UpdateNodeVisibility(state);
}

bool CommitNodeEditor(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return false;
    }
    ConnectionChainNode* node = SelectedNode(state);
    if (node == nullptr) {
        return true;
    }
    const int node_index = state->selected_node;
    state->node_port_parse_failed = false;
    state->node_port_error_index = -1;
    state->node_port_error.Clear();
    std::wstring text;
    if (node->kind == ConnectionChainNodeKind::kProxy) {
        if (GetControlText(state->hwnd, kProxyPortEdit, &text, nullptr)) {
            std::uint16_t port = 0;
            ConnectionDraftError ignored;
            if (!ParseConnectionPort(text, &port, &ignored)) {
                state->node_port_parse_failed = true;
                state->node_port_error_index = node_index;
                state->node_port_error.field = ConnectionDraftField::kProxyPort;
                state->node_port_error.message =
                    L"代理端口必须是 1..65535 的整数";
                state->node_port_error.chain_node = true;
                state->node_port_error.chain_index =
                    static_cast<std::size_t>(node_index);
                return false;
            }
            node->proxy.port = port;
        }
        node->proxy.type = ProxyTypeFromIndex(static_cast<int>(
            SendDlgItemMessageW(state->hwnd, kProxyTypeCombo, CB_GETCURSEL, 0,
                                0)));
        node->proxy.auth_method = ProxyAuthFromIndex(static_cast<int>(
            SendDlgItemMessageW(state->hwnd, kProxyAuthCombo, CB_GETCURSEL, 0,
                                0)));
        if (GetControlText(state->hwnd, kProxyHostEdit, &text, nullptr)) {
            node->proxy.host = std::move(text);
        }
        if (node->proxy.auth_method ==
            ssh::SshProxyAuthMethod::kUsernamePassword) {
            if (GetControlText(state->hwnd, kProxyUsernameEdit, &text,
                               nullptr)) {
                node->proxy.username = std::move(text);
            }
            if (GetControlText(state->hwnd, kProxyPasswordEdit, &text,
                               nullptr)) {
                node->proxy.password = std::move(text);
            }
        } else {
            secure::WipeWideString(node->proxy.password);
            node->proxy.username.clear();
        }
        return true;
    }

    if (GetControlText(state->hwnd, kJumpPortEdit, &text, nullptr)) {
        std::uint16_t port = 0;
        ConnectionDraftError ignored;
        if (!ParseConnectionPort(text, &port, &ignored)) {
            state->node_port_parse_failed = true;
            state->node_port_error_index = node_index;
            state->node_port_error.field = ConnectionDraftField::kJumpPort;
            state->node_port_error.message =
                L"跳板端口必须是 1..65535 的整数";
            state->node_port_error.chain_node = true;
            state->node_port_error.chain_index =
                static_cast<std::size_t>(node_index);
            return false;
        }
        node->jump.endpoint.port = port;
    }
    if (GetControlText(state->hwnd, kJumpHostEdit, &text, nullptr)) {
        node->jump.endpoint.host = std::move(text);
    }
    if (GetControlText(state->hwnd, kJumpUserEdit, &text, nullptr)) {
        node->jump.endpoint.user = std::move(text);
    }
    const bool public_key =
        SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_GETCURSEL, 0, 0) ==
        1;
    node->jump.auth.method =
        public_key ? ssh::SshAuthMethod::kPublicKey : ssh::SshAuthMethod::kPassword;
    if (public_key) {
        secure::WipeWideString(node->jump.auth.password);
        if (GetControlText(state->hwnd, kJumpKeyEdit, &text, nullptr)) {
            node->jump.auth.private_key_path = std::move(text);
        }
        if (GetControlText(state->hwnd, kJumpPassphraseEdit, &text, nullptr)) {
            node->jump.auth.passphrase = std::move(text);
        }
    } else {
        secure::WipeWideString(node->jump.auth.passphrase);
        if (GetControlText(state->hwnd, kJumpPasswordEdit, &text, nullptr)) {
            node->jump.auth.password = std::move(text);
        }
    }
    return true;
}

void ShowDraftError(DialogState* state, const ConnectionDraftError& error);

void SelectChainNode(DialogState* state, int index) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    if (!CommitNodeEditor(state)) {
        RefreshChainList(state);
        ShowDraftError(state, state->node_port_error);
        return;
    }
    const int count = static_cast<int>(state->draft.chain.size());
    if (count == 0) {
        state->selected_node = -1;
    } else if (index < 0) {
        state->selected_node = 0;
    } else if (index >= count) {
        state->selected_node = count - 1;
    } else {
        state->selected_node = index;
    }
    RefreshChainList(state);
    LoadNodeEditor(state);
    UpdateChainActionState(state);
    LayoutDialog(state);
    HWND focused = GetDlgItem(state->hwnd, state->focused_control);
    if (focused != nullptr && IsWindowVisible(focused)) {
        ScrollControlIntoView(state, focused);
    }
    InvalidateRect(state->hwnd, nullptr, TRUE);
}

int ControlForField(ConnectionDraftField field) {
    switch (field) {
        case ConnectionDraftField::kHost:
            return kHostEdit;
        case ConnectionDraftField::kPort:
            return kPortEdit;
        case ConnectionDraftField::kUser:
            return kUserEdit;
        case ConnectionDraftField::kAuthMethod:
            return kAuthCombo;
        case ConnectionDraftField::kPrivateKey:
            return kKeyEdit;
        case ConnectionDraftField::kPassword:
            return kPasswordEdit;
        case ConnectionDraftField::kChain:
            return kChainList;
        case ConnectionDraftField::kProxyType:
            return kProxyTypeCombo;
        case ConnectionDraftField::kProxyHost:
            return kProxyHostEdit;
        case ConnectionDraftField::kProxyPort:
            return kProxyPortEdit;
        case ConnectionDraftField::kProxyAuthMethod:
            return kProxyAuthCombo;
        case ConnectionDraftField::kProxyUsername:
            return kProxyUsernameEdit;
        case ConnectionDraftField::kProxyPassword:
            return kProxyPasswordEdit;
        case ConnectionDraftField::kJumpHost:
            return kJumpHostEdit;
        case ConnectionDraftField::kJumpPort:
            return kJumpPortEdit;
        case ConnectionDraftField::kJumpUser:
            return kJumpUserEdit;
        case ConnectionDraftField::kJumpAuthMethod:
            return kJumpAuthCombo;
        case ConnectionDraftField::kJumpPrivateKey:
            return kJumpKeyEdit;
        case ConnectionDraftField::kJumpPassword:
            return kJumpPasswordEdit;
        case ConnectionDraftField::kNone:
        default:
            return kHostEdit;
    }
}

void ShowDraftError(DialogState* state, const ConnectionDraftError& error) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    SetDlgItemTextW(state->hwnd, kErrorText, error.message.c_str());
    HWND control = GetDlgItem(state->hwnd, ControlForField(error.field));
    if (control != nullptr && IsWindowVisible(control)) {
        SetFocus(control);
        SendMessageW(control, EM_SETSEL, 0, -1);
        ScrollControlIntoView(state, control);
        ScrollControlIntoView(state, GetDlgItem(state->hwnd, kErrorText));
    }
    MessageBeep(MB_ICONWARNING);
}

void BrowseForKeyFile(DialogState* state, int edit_id,
                      const wchar_t* title,
                      ConnectionDraftField error_field) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }

    HWND edit_control = GetDlgItem(state->hwnd, edit_id);
    int text_length =
        edit_control != nullptr ? GetWindowTextLengthW(edit_control) : 0;
    if (text_length < 0) {
        text_length = 0;
    }
    std::wstring path(static_cast<std::size_t>(text_length) + MAX_PATH + 1,
                      L'\0');
    if (edit_control != nullptr) {
        GetWindowTextW(edit_control, path.data(),
                       static_cast<int>(path.size()));
    }
    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = state->hwnd;
    dialog.lpstrFilter =
        L"私钥文件\0*.pem;*.key;*.ppk;*id_*;*.cer;*.crt\0所有文件\0*.*\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.lpstrTitle = title;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY |
                   OFN_EXPLORER | OFN_NOCHANGEDIR;

    // Load the Win7 common dialog lazily. This keeps the executable's import
    // surface unchanged and lets the rest of the app start if the system
    // component is unavailable.
    HMODULE comdlg = LoadLibraryW(L"comdlg32.dll");
    if (comdlg == nullptr) {
        ConnectionDraftError error;
        error.field = error_field;
        error.message = L"无法打开文件选择对话框";
        ShowDraftError(state, error);
        return;
    }
    using GetOpenFileNameWProc = BOOL(WINAPI*)(LPOPENFILENAMEW);
    auto open_file = reinterpret_cast<GetOpenFileNameWProc>(
        GetProcAddress(comdlg, "GetOpenFileNameW"));
    if (open_file == nullptr) {
        FreeLibrary(comdlg);
        ConnectionDraftError error;
        error.field = error_field;
        error.message = L"无法打开文件选择对话框";
        ShowDraftError(state, error);
        return;
    }

    const BOOL selected = open_file(&dialog);
    FreeLibrary(comdlg);
    if (selected == FALSE) {
        return;
    }

    SetDlgItemTextW(state->hwnd, edit_id, path.c_str());
    SetDlgItemTextW(state->hwnd, kErrorText, L"");
    HWND edit = GetDlgItem(state->hwnd, edit_id);
    if (edit != nullptr) {
        SetFocus(edit);
        SendMessageW(edit, EM_SETSEL, 0, -1);
    }
}

bool ReadDraftFromControls(DialogState* state, ConnectionDraft* draft,
                           ConnectionDraftError* error) {
    if (state == nullptr || draft == nullptr) {
        if (error != nullptr) {
            error->field = ConnectionDraftField::kNone;
            error->message = L"内部错误：连接草稿为空";
        }
        return false;
    }
    if (error != nullptr) {
        error->Clear();
    }

    ConnectionDraft parsed;
    if (!GetControlText(state->hwnd, kHostEdit, &parsed.host, error) ||
        !GetControlText(state->hwnd, kUserEdit, &parsed.user, error)) {
        return false;
    }

    std::wstring port_text;
    if (!GetControlText(state->hwnd, kPortEdit, &port_text, error)) {
        return false;
    }
    ConnectionDraftError port_error;
    const bool port_ok = ParseConnectionPort(port_text, &parsed.port, &port_error);
    if (!port_ok) {
        // Let the shared model keep its field order (host -> port -> user ->
        // auth) so the first visible error is deterministic. Replace the
        // generic model port message with the parser's specific message only
        // when port is the first field that actually fails.
        parsed.port = 0;
    }

    const LRESULT selection =
        SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_GETCURSEL, 0, 0);
    parsed.auth_method = selection == 1 ? ssh::SshAuthMethod::kPublicKey
                                        : ssh::SshAuthMethod::kPassword;

    if (parsed.auth_method == ssh::SshAuthMethod::kPassword) {
        if (!GetControlText(state->hwnd, kPasswordEdit, &parsed.password,
                            error)) {
            return false;
        }
    } else {
        if (!GetControlText(state->hwnd, kKeyEdit, &parsed.private_key_path,
                            error) ||
            !GetControlText(state->hwnd, kPassphraseEdit, &parsed.passphrase,
                            error)) {
            return false;
        }
    }

    if (!CommitNodeEditor(state)) {
        if (error != nullptr && state->node_port_parse_failed) {
            *error = state->node_port_error;
        }
        return false;
    }
    struct ChainRestoreGuard {
        DialogState* state = nullptr;
        ConnectionDraft* parsed = nullptr;
        bool active = false;
        ChainRestoreGuard(DialogState* dialog_state, ConnectionDraft* draft)
            : state(dialog_state), parsed(draft), active(true) {}
        ChainRestoreGuard(const ChainRestoreGuard&) = delete;
        ChainRestoreGuard& operator=(const ChainRestoreGuard&) = delete;
        ~ChainRestoreGuard() {
            if (active && state != nullptr && parsed != nullptr) {
                state->draft.chain = std::move(parsed->chain);
            }
        }
        void Dismiss() noexcept { active = false; }
    };
    // AUD-100: validation can allocate an error message and throw. Keep the
    // working chain recoverable until validation has completed so an OOM
    // cannot silently drop configured jumps/proxies and allow direct connect.
    parsed.chain = std::move(state->draft.chain);
    ChainRestoreGuard chain_guard(state, &parsed);
    if (!ValidateConnectionDraft(parsed, error)) {
        if (!port_ok && error != nullptr &&
            error->field == ConnectionDraftField::kPort) {
            *error = port_error;
            error->chain_node = false;
            error->chain_index = 0;
        }
        return false;
    }
    chain_guard.Dismiss();
    *draft = std::move(parsed);
    return true;
}

void ResetDraft(ConnectionDraft* draft) noexcept {
    if (draft == nullptr) {
        return;
    }
    draft->ClearSecrets();
    *draft = ConnectionDraft{};
}

void HandleOk(DialogState* state) {
    if (state == nullptr) {
        return;
    }
    try {
        ConnectionDraft draft;
        ConnectionDraftError error;
        if (!ReadDraftFromControls(state, &draft, &error)) {
            if (error.chain_node && error.chain_index < state->draft.chain.size() &&
                static_cast<int>(error.chain_index) != state->selected_node) {
                SelectChainNode(state, static_cast<int>(error.chain_index));
            }
            ShowDraftError(state, error);
            return;
        }
        state->draft = std::move(draft);
        state->accepted = true;
        EndDialog(state->hwnd, IDOK);
    } catch (...) {
        ConnectionDraftError error;
        error.field = ConnectionDraftField::kNone;
        error.message = L"内存不足";
        ShowDraftError(state, error);
    }
}

void FocusNodeEditor(DialogState* state, ConnectionChainNodeKind kind) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const int control_id =
        kind == ConnectionChainNodeKind::kProxy ? kProxyHostEdit
                                                : kJumpHostEdit;
    HWND control = GetDlgItem(state->hwnd, control_id);
    if (control != nullptr && IsWindowVisible(control)) {
        state->focused_control = control_id;
        SetFocus(control);
        SendMessageW(control, EM_SETSEL, 0, -1);
        ScrollControlIntoView(state, control);
    }
}

void AddChainNode(DialogState* state, ConnectionChainNodeKind kind) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    try {
        std::size_t jumps = 0;
        std::size_t proxies = 0;
        for (const ConnectionChainNode& item : state->draft.chain) {
            if (item.kind == ConnectionChainNodeKind::kJump) {
                ++jumps;
            } else {
                ++proxies;
            }
        }
        if (state->draft.chain.size() >= 8) {
            UpdateChainActionState(state);
            return;
        }
        if (kind == ConnectionChainNodeKind::kJump) {
            if (jumps >= ssh::kMaxSshJumpHops) {
                UpdateChainActionState(state);
                return;
            }
        } else if (proxies >= ssh::kMaxSshProxyHops) {
            UpdateChainActionState(state);
            return;
        }
        if (!CommitNodeEditor(state)) {
            ShowDraftError(state, state->node_port_error);
            return;
        }
        int insert_at = state->selected_node >= 0
                            ? state->selected_node + 1
                            : static_cast<int>(state->draft.chain.size());
        if (insert_at < 0 ||
            insert_at > static_cast<int>(state->draft.chain.size())) {
            insert_at = static_cast<int>(state->draft.chain.size());
        }
        ConnectionChainNode node;
        node.kind = kind;
        if (kind == ConnectionChainNodeKind::kProxy) {
            node.proxy.type = ssh::SshProxyType::kHttpConnect;
            node.proxy.port = 8080;
            node.proxy.auth_method = ssh::SshProxyAuthMethod::kNone;
        } else {
            node.jump.endpoint.port = 22;
            node.jump.auth.method = ssh::SshAuthMethod::kPassword;
        }
        state->draft.chain.insert(
            state->draft.chain.begin() + insert_at, std::move(node));
        state->selected_node = insert_at;
        SetDlgItemTextW(state->hwnd, kErrorText, L"");
        RefreshChainList(state);
        LoadNodeEditor(state);
        UpdateChainActionState(state);
        LayoutDialog(state);
        FocusNodeEditor(state, kind);
        InvalidateRect(state->hwnd, nullptr, TRUE);
    } catch (...) {
        SetDlgItemTextW(state->hwnd, kErrorText, L"内存不足");
    }
}

void DeleteSelectedNode(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    if (state->selected_node < 0 ||
        static_cast<std::size_t>(state->selected_node) >=
            state->draft.chain.size()) {
        return;
    }
    try {
        state->draft.chain.erase(state->draft.chain.begin() +
                                 state->selected_node);
        if (state->draft.chain.empty()) {
            state->selected_node = -1;
        } else if (static_cast<std::size_t>(state->selected_node) >=
                   state->draft.chain.size()) {
            state->selected_node =
                static_cast<int>(state->draft.chain.size()) - 1;
        }
        SetDlgItemTextW(state->hwnd, kErrorText, L"");
        RefreshChainList(state);
        LoadNodeEditor(state);
        UpdateChainActionState(state);
        LayoutDialog(state);
        HWND list = GetDlgItem(state->hwnd, kChainList);
        if (list != nullptr) {
            SetFocus(list);
        }
        InvalidateRect(state->hwnd, nullptr, TRUE);
    } catch (...) {
        SetDlgItemTextW(state->hwnd, kErrorText, L"内存不足");
    }
}

void MoveSelectedNode(DialogState* state, int delta) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    const int from = state->selected_node;
    if (from < 0 ||
        static_cast<std::size_t>(from) >= state->draft.chain.size()) {
        return;
    }
    const int to = from + delta;
    if (to < 0 || static_cast<std::size_t>(to) >= state->draft.chain.size()) {
        return;
    }
    try {
        if (!CommitNodeEditor(state)) {
            ShowDraftError(state, state->node_port_error);
            return;
        }
        std::swap(state->draft.chain[static_cast<std::size_t>(from)],
                  state->draft.chain[static_cast<std::size_t>(to)]);
        state->selected_node = to;
        SetDlgItemTextW(state->hwnd, kErrorText, L"");
        RefreshChainList(state);
        LoadNodeEditor(state);
        UpdateChainActionState(state);
        LayoutDialog(state);
        HWND list = GetDlgItem(state->hwnd, kChainList);
        if (list != nullptr) {
            SetFocus(list);
        }
        InvalidateRect(state->hwnd, nullptr, TRUE);
    } catch (...) {
        SetDlgItemTextW(state->hwnd, kErrorText, L"内存不足");
    }
}

void InitializeDialog(DialogState* state) {
    if (state == nullptr || state->hwnd == nullptr) {
        return;
    }
    SetWindowLongPtrW(state->hwnd, DWLP_USER,
                      reinterpret_cast<LONG_PTR>(state));
    CreateDialogResources(state);
    ApplyDialogFont(state);

    InstallEditSubclass(state, kHostEdit, 0);
    InstallEditSubclass(state, kPortEdit, 1);
    InstallEditSubclass(state, kUserEdit, 2);
    InstallEditSubclass(state, kProxyHostEdit, 3);
    InstallEditSubclass(state, kProxyPortEdit, 4);
    InstallEditSubclass(state, kProxyUsernameEdit, 5);
    InstallEditSubclass(state, kProxyPasswordEdit, 6);
    InstallEditSubclass(state, kPasswordEdit, 7);
    InstallEditSubclass(state, kKeyEdit, 8);
    InstallEditSubclass(state, kPassphraseEdit, 9);
    InstallEditSubclass(state, kJumpHostEdit, 10);
    InstallEditSubclass(state, kJumpPortEdit, 11);
    InstallEditSubclass(state, kJumpUserEdit, 12);
    InstallEditSubclass(state, kJumpPasswordEdit, 13);
    InstallEditSubclass(state, kJumpKeyEdit, 14);
    InstallEditSubclass(state, kJumpPassphraseEdit, 15);
    InstallButtonSubclass(state, kOkButton, 0);
    InstallButtonSubclass(state, kCancelButton, 1);
    InstallButtonSubclass(state, kBrowseButton, 2);
    InstallButtonSubclass(state, kJumpBrowseButton, 3);
    InstallButtonSubclass(state, kAddProxyButton, 4);
    InstallButtonSubclass(state, kAddJumpButton, 5);
    InstallButtonSubclass(state, kDeleteNodeButton, 6);
    InstallButtonSubclass(state, kMoveUpButton, 7);
    InstallButtonSubclass(state, kMoveDownButton, 8);

    InstallComboSubclass(state, kAuthCombo, 0);
    InstallComboSubclass(state, kProxyTypeCombo, 1);
    InstallComboSubclass(state, kProxyAuthCombo, 2);
    InstallComboSubclass(state, kJumpAuthCombo, 3);

    SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"密码"));
    SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"公钥"));
    const int auth_index =
        state->draft.auth_method == ssh::SshAuthMethod::kPublicKey ? 1 : 0;
    SendDlgItemMessageW(state->hwnd, kAuthCombo, CB_SETCURSEL,
                        static_cast<WPARAM>(auth_index), 0);

    SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"密码"));
    SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"公钥"));
    SendDlgItemMessageW(state->hwnd, kJumpAuthCombo, CB_SETCURSEL, 0, 0);

    // Chain proxy nodes are always HTTP CONNECT or SOCKS5; the chain list
    // decides whether a proxy node exists at all.
    SendDlgItemMessageW(state->hwnd, kProxyTypeCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"HTTP CONNECT"));
    SendDlgItemMessageW(state->hwnd, kProxyTypeCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"SOCKS5"));
    SendDlgItemMessageW(state->hwnd, kProxyTypeCombo, CB_SETCURSEL, 0, 0);

    SendDlgItemMessageW(state->hwnd, kProxyAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"无认证"));
    SendDlgItemMessageW(state->hwnd, kProxyAuthCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(L"用户名密码"));
    SendDlgItemMessageW(state->hwnd, kProxyAuthCombo, CB_SETCURSEL, 0, 0);

    CreateClipCovers(state);
    EnsureClipSiblings(state);

    SetDlgItemTextW(state->hwnd, kHostEdit, state->draft.host.c_str());
    SetDlgItemTextW(state->hwnd, kPortEdit,
                    std::to_wstring(state->draft.port).c_str());
    SetDlgItemTextW(state->hwnd, kUserEdit, state->draft.user.c_str());
    SetDlgItemTextW(state->hwnd, kPasswordEdit,
                    state->draft.password.c_str());
    SetDlgItemTextW(state->hwnd, kKeyEdit,
                    state->draft.private_key_path.c_str());
    SetDlgItemTextW(state->hwnd, kPassphraseEdit,
                    state->draft.passphrase.c_str());
    state->target_auth_public =
        state->draft.auth_method == ssh::SshAuthMethod::kPublicKey;
    state->selected_node = state->draft.chain.empty() ? -1 : 0;
    RefreshChainList(state);
    LoadNodeEditor(state);
    UpdateChainActionState(state);
    SetDlgItemTextW(state->hwnd, kErrorText,
                    state->initial_notice.empty()
                        ? L""
                        : state->initial_notice.c_str());
    UpdateAuthFields(state);
    state->auto_size = false;

    // BS_OWNERDRAW cannot also carry BS_DEFPUSHBUTTON, so make the primary
    // action the dialog's explicit default; Enter must keep accepting.
    SendMessageW(state->hwnd, DM_SETDEFID, kOkButton, 0);

    state->focused_control = kHostEdit;
    HWND focus = nullptr;
    if (state->focus_password && !state->target_auth_public) {
        focus = GetDlgItem(state->hwnd, kPasswordEdit);
        if (focus != nullptr) {
            state->focused_control = kPasswordEdit;
        }
    }
    if (focus == nullptr) {
        focus = GetDlgItem(state->hwnd, kHostEdit);
        if (focus == nullptr) {
            focus = GetDlgItem(state->hwnd, kAuthCombo);
            state->focused_control = kAuthCombo;
        }
    }
    SetFocus(focus);
    if (focus != nullptr) {
        SendMessageW(focus, EM_SETSEL, 0, -1);
        ScrollControlIntoView(state, focus);
    }
    state->initialized = true;
    InvalidateRect(state->hwnd, nullptr, TRUE);
}

INT_PTR CALLBACK ConnectionDialogProc(HWND hwnd, UINT message, WPARAM w_param,
                                      LPARAM l_param) {
    if (message == WM_INITDIALOG) {
        DialogState* state = reinterpret_cast<DialogState*>(l_param);
        if (state == nullptr) {
            return FALSE;
        }
        state->hwnd = hwnd;
        try {
            InitializeDialog(state);
        } catch (...) {
            state->initialization_failed = true;
            state->error = L"内存不足";
            EndDialog(hwnd, IDCANCEL);
        }
        return FALSE;
    }

    DialogState* state = StateFrom(hwnd);
    if (state == nullptr) {
        return FALSE;
    }

    switch (message) {
        case WM_COMMAND: {
            const int id = LOWORD(w_param);
            const WORD code = HIWORD(w_param);
            if (id == kOkButton && code == BN_CLICKED) {
                HandleOk(state);
                return TRUE;
            }
            if (id == kCancelButton && code == BN_CLICKED) {
                state->draft.ClearSecrets();
                EndDialog(hwnd, IDCANCEL);
                return TRUE;
            }
            if (id == kBrowseButton && code == BN_CLICKED) {
                BrowseForKeyFile(state, kKeyEdit, L"选择 SSH 私钥",
                                 ConnectionDraftField::kPrivateKey);
                return TRUE;
            }
            if (id == kJumpBrowseButton && code == BN_CLICKED) {
                BrowseForKeyFile(state, kJumpKeyEdit,
                                 L"选择跳板机 SSH 私钥",
                                 ConnectionDraftField::kJumpPrivateKey);
                return TRUE;
            }
            if (id == kAddProxyButton && code == BN_CLICKED) {
                AddChainNode(state, ConnectionChainNodeKind::kProxy);
                return TRUE;
            }
            if (id == kAddJumpButton && code == BN_CLICKED) {
                AddChainNode(state, ConnectionChainNodeKind::kJump);
                return TRUE;
            }
            if (id == kDeleteNodeButton && code == BN_CLICKED) {
                DeleteSelectedNode(state);
                return TRUE;
            }
            if (id == kMoveUpButton && code == BN_CLICKED) {
                MoveSelectedNode(state, -1);
                return TRUE;
            }
            if (id == kMoveDownButton && code == BN_CLICKED) {
                MoveSelectedNode(state, 1);
                return TRUE;
            }
            if (id == kChainList && code == LBN_SELCHANGE) {
                const int selected = static_cast<int>(SendDlgItemMessageW(
                    hwnd, kChainList, LB_GETCURSEL, 0, 0));
                if (selected != state->selected_node) {
                    SetDlgItemTextW(hwnd, kErrorText, L"");
                    SelectChainNode(state, selected);
                }
                return TRUE;
            }
            if (id == kJumpAuthCombo && code == CBN_SELCHANGE) {
                SetDlgItemTextW(hwnd, kErrorText, L"");
                const bool public_key =
                    SendDlgItemMessageW(hwnd, kJumpAuthCombo, CB_GETCURSEL, 0,
                                        0) == 1;
                if (public_key != state->jump_auth_public) {
                    ConnectionChainNode* node = SelectedNode(state);
                    if (public_key) {
                        ClearSecretEdit(hwnd, kJumpPasswordEdit);
                        if (node != nullptr) {
                            secure::WipeWideString(
                                node->jump.auth.password);
                        }
                    } else {
                        ClearSecretEdit(hwnd, kJumpPassphraseEdit);
                        if (node != nullptr) {
                            secure::WipeWideString(
                                node->jump.auth.passphrase);
                        }
                    }
                    state->jump_auth_public = public_key;
                }
                UpdateNodeVisibility(state);
                LayoutDialog(state);
                InvalidateRect(hwnd, nullptr, TRUE);
                return TRUE;
            }
            if (id == kAuthCombo && code == CBN_SELCHANGE) {
                SetDlgItemTextW(hwnd, kErrorText, L"");
                UpdateAuthFields(state);
                HWND combo = GetDlgItem(hwnd, kAuthCombo);
                if (combo != nullptr) {
                    InvalidateRect(combo, nullptr, TRUE);
                }
                InvalidateRect(hwnd, nullptr, TRUE);
                return TRUE;
            }
            if (id == kAuthCombo && code == CBN_DROPDOWN) {
                PostMessageW(hwnd, kComboResizeMessage, id, 0);
                return TRUE;
            }
            if (id == kProxyTypeCombo && code == CBN_SELCHANGE) {
                SetDlgItemTextW(hwnd, kErrorText, L"");
                std::wstring port_text;
                if (GetControlText(hwnd, kProxyPortEdit, &port_text,
                                   nullptr)) {
                    const LRESULT type =
                        SendDlgItemMessageW(hwnd, kProxyTypeCombo,
                                            CB_GETCURSEL, 0, 0);
                    const wchar_t* default_port = type == 1 ? L"1080" : L"8080";
                    const wchar_t* other_default =
                        type == 1 ? L"8080" : L"1080";
                    if (port_text.empty() || port_text == other_default) {
                        SetDlgItemTextW(hwnd, kProxyPortEdit, default_port);
                    }
                }
                UpdateNodeVisibility(state);
                LayoutDialog(state);
                InvalidateRect(hwnd, nullptr, TRUE);
                return TRUE;
            }
            if (id == kProxyAuthCombo && code == CBN_SELCHANGE) {
                SetDlgItemTextW(hwnd, kErrorText, L"");
                const bool user_password =
                    SendDlgItemMessageW(hwnd, kProxyAuthCombo, CB_GETCURSEL, 0,
                                        0) == 1;
                if (!user_password) {
                    ClearSecretEdit(hwnd, kProxyPasswordEdit);
                    ConnectionChainNode* node = SelectedNode(state);
                    if (node != nullptr) {
                        secure::WipeWideString(node->proxy.password);
                    }
                }
                UpdateNodeVisibility(state);
                LayoutDialog(state);
                InvalidateRect(hwnd, nullptr, TRUE);
                return TRUE;
            }
            if ((id == kProxyTypeCombo || id == kProxyAuthCombo ||
                 id == kJumpAuthCombo) &&
                code == CBN_DROPDOWN) {
                PostMessageW(hwnd, kComboResizeMessage, id, 0);
                return TRUE;
            }
            const bool field_control =
                id == kHostEdit || id == kPortEdit || id == kUserEdit ||
                id == kProxyHostEdit || id == kProxyPortEdit ||
                id == kProxyUsernameEdit || id == kProxyPasswordEdit ||
                id == kJumpHostEdit || id == kJumpPortEdit ||
                id == kJumpUserEdit || id == kJumpPasswordEdit ||
                id == kJumpKeyEdit || id == kJumpPassphraseEdit ||
                id == kPasswordEdit || id == kKeyEdit ||
                id == kPassphraseEdit || id == kAuthCombo ||
                id == kProxyTypeCombo || id == kProxyAuthCombo ||
                id == kJumpAuthCombo;
            if (field_control && (code == EN_SETFOCUS || code == CBN_SETFOCUS)) {
                state->focused_control = id;
                ScrollControlIntoView(state, GetDlgItem(hwnd, id));
                InvalidateRect(hwnd, nullptr, FALSE);
                return TRUE;
            }
            if (field_control &&
                (code == EN_KILLFOCUS || code == CBN_KILLFOCUS)) {
                if (state->focused_control == id) {
                    state->focused_control = 0;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return TRUE;
            }
            if (id == kChainList && code == LBN_SETFOCUS) {
                state->focused_control = id;
                ScrollControlIntoView(state, GetDlgItem(hwnd, id));
                InvalidateRect(hwnd, nullptr, FALSE);
                return TRUE;
            }
            if (id == kChainList && code == LBN_KILLFOCUS) {
                if (state->focused_control == id) {
                    state->focused_control = 0;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return TRUE;
            }
            return FALSE;
        }
        case WM_CLOSE:
            SendMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
            return TRUE;
        case WM_SIZE:
            if (state->initialized) {
                UpdateScrollLayout(state);
                HWND focus = GetDlgItem(hwnd, state->focused_control);
                if (focus != nullptr && GetFocus() == focus) {
                    ScrollControlIntoView(state, focus);
                }
            }
            return TRUE;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(l_param);
            RECT window = {};
            RECT client = {};
            if (info != nullptr && GetWindowRect(hwnd, &window) &&
                GetClientRect(hwnd, &client)) {
                const int frame_width =
                    (window.right - window.left) - client.right;
                const int frame_height =
                    (window.bottom - window.top) - client.bottom;
                const int min_width =
                    DluPixels(hwnd,
                              static_cast<short>(kLeftMargin + kFieldWidth +
                                                 kRightMargin)) +
                    frame_width;
                const int min_height = DluPixels(
                    hwnd, static_cast<short>(kFormTop + kFooterHeight +
                                             kScrollLineDlu)) +
                    frame_height;
                info->ptMinTrackSize.x =
                    std::max(static_cast<int>(info->ptMinTrackSize.x),
                             min_width);
                info->ptMinTrackSize.y =
                    std::max(static_cast<int>(info->ptMinTrackSize.y),
                             min_height);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (!state->scroll.visible) {
                return FALSE;
            }
            const int wheel_delta = GET_WHEEL_DELTA_WPARAM(w_param);
            int steps = wheel_delta / WHEEL_DELTA;
            if (steps == 0) {
                steps = wheel_delta > 0 ? 1 : -1;
            }
            const int line =
                std::max(12, DluPixels(hwnd, kScrollLineDlu));
            ScrollDialogBy(state, -steps * line * 3);
            return TRUE;
        }
        case WM_LBUTTONDOWN: {
            if (!state->scroll.visible) {
                return FALSE;
            }
            const int x = GET_X_LPARAM(l_param);
            const int y = GET_Y_LPARAM(l_param);
            if (x < state->scroll.bar_left ||
                x >= state->scroll.bar_left + state->scroll.bar_width ||
                y < state->scroll.track_top ||
                y >= state->scroll.track_bottom) {
                return FALSE;
            }
            if (y >= state->scroll.thumb_top &&
                y < state->scroll.thumb_bottom) {
                state->scroll.dragging = true;
                state->scroll.drag_start_y = y;
                state->scroll.drag_start_offset = state->scroll.offset;
                SetCapture(hwnd);
            } else {
                const int line =
                    std::max(12, DluPixels(hwnd, kScrollLineDlu));
                const int page = std::max(
                    state->scroll.page - line, line);
                ScrollDialogBy(state,
                               y < state->scroll.thumb_top ? -page : page);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return TRUE;
        }
        case WM_MOUSEMOVE: {
            if (state->scroll.dragging) {
                const int travel = state->scroll.track_bottom -
                                   state->scroll.track_top -
                                   (state->scroll.thumb_bottom -
                                    state->scroll.thumb_top);
                if (travel > 0 && state->scroll.max > 0) {
                    const int y = GET_Y_LPARAM(l_param);
                    const int delta = y - state->scroll.drag_start_y;
                    const int offset = state->scroll.drag_start_offset +
                                       delta * state->scroll.max / travel;
                    ScrollDialogBy(state,
                                   offset - state->scroll.offset);
                }
                return TRUE;
            }
            if (!state->scroll.visible) {
                return FALSE;
            }
            const int x = GET_X_LPARAM(l_param);
            const int y = GET_Y_LPARAM(l_param);
            const bool over =
                x >= state->scroll.bar_left &&
                x < state->scroll.bar_left + state->scroll.bar_width &&
                y >= state->scroll.track_top &&
                y < state->scroll.track_bottom;
            if (over && !state->scroll.mouse_tracking) {
                TRACKMOUSEEVENT tracking = {};
                tracking.cbSize = sizeof(tracking);
                tracking.dwFlags = TME_LEAVE;
                tracking.hwndTrack = hwnd;
                const BOOL tracked = TrackMouseEvent(&tracking);
                state->scroll.mouse_tracking = tracked != FALSE;
            }
            if (over != state->scroll.hover) {
                state->scroll.hover = over;
                RECT bar = {state->scroll.bar_left, state->scroll.track_top,
                            state->scroll.bar_left + state->scroll.bar_width,
                            state->scroll.track_bottom};
                InvalidateRect(hwnd, &bar, FALSE);
            }
            return TRUE;
        }
        case WM_MOUSELEAVE:
            state->scroll.mouse_tracking = false;
            if (state->scroll.hover) {
                state->scroll.hover = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (state->scroll.dragging) {
                state->scroll.dragging = false;
                ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                return TRUE;
            }
            return FALSE;
        case WM_CAPTURECHANGED: {
            const bool redraw = state->scroll.dragging || state->scroll.hover;
            state->scroll.dragging = false;
            state->scroll.hover = false;
            state->scroll.mouse_tracking = false;
            if (redraw) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case kComboResizeMessage:
            ResizeComboDropList(state, static_cast<int>(w_param));
            return TRUE;
        case WM_SYSCOLORCHANGE:
            // The surface uses system colors; rebuild the cached brushes when
            // the user changes theme or high-contrast settings.
            DestroyDialogBrushes(state);
            CreateDialogBrushes(state);
            RedrawWindow(hwnd, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
            return 0;
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(w_param);
            RECT client = {};
            GetClientRect(hwnd, &client);
            FillClientRect(dc, client,
                           state->background_brush != nullptr
                               ? state->background_brush
                               : GetSysColorBrush(COLOR_3DFACE));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            HDC dc = BeginPaint(hwnd, &paint);
            PaintDialogSurface(state, dc);
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_PRINTCLIENT:
            PaintDialogSurface(state, reinterpret_cast<HDC>(w_param));
            return 0;
        case WM_CTLCOLORSTATIC: {
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(l_param));
            HDC dc = reinterpret_cast<HDC>(w_param);
            SetBkMode(dc, TRANSPARENT);
            if (id == kErrorText) {
                SetTextColor(dc, DialogErrorTextColor());
            } else if (id == kSubtitleText) {
                SetTextColor(dc, DialogSubtleTextColor());
            } else {
                SetTextColor(dc, DialogMutedTextColor());
            }
            HBRUSH brush = state->background_brush != nullptr
                               ? state->background_brush
                               : GetSysColorBrush(COLOR_3DFACE);
            return reinterpret_cast<INT_PTR>(brush);
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(w_param);
            SetTextColor(dc, DialogTextColor());
            SetBkColor(dc, DialogFieldColor());
            HBRUSH brush = state->field_brush;
            if (brush == nullptr) {
                brush = GetSysColorBrush(COLOR_WINDOW);
            }
            return reinterpret_cast<INT_PTR>(brush);
        }
        case WM_MEASUREITEM: {
            MEASUREITEMSTRUCT* item =
                reinterpret_cast<MEASUREITEMSTRUCT*>(l_param);
            if (item == nullptr || !IsComboControl(item->CtlID)) {
                return FALSE;
            }
            item->itemHeight = static_cast<UINT>(
                state->combo_item_height > 0
                    ? state->combo_item_height
                    : std::max(16, MulDiv(22, DialogDpi(hwnd), 96)));
            return TRUE;
        }
        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* item =
                reinterpret_cast<const DRAWITEMSTRUCT*>(l_param);
            if (item == nullptr) {
                return FALSE;
            }
            const int dpi = DialogDpi(hwnd);
            if (item->CtlID == kHeaderCover || item->CtlID == kFooterCover) {
                RECT cover = {};
                if (GetClientRect(item->hwndItem, &cover)) {
                    FillClientRect(item->hDC, cover,
                                   state->background_brush != nullptr
                                       ? state->background_brush
                                       : GetSysColorBrush(COLOR_3DFACE));
                    if (item->CtlID == kFooterCover &&
                        cover.bottom > cover.top) {
                        RECT divider = cover;
                        divider.bottom =
                            divider.top +
                            std::max(1, DluPixels(hwnd, 1));
                        FillClientRect(item->hDC, divider,
                                       state->divider_brush != nullptr
                                           ? state->divider_brush
                                           : GetSysColorBrush(COLOR_3DFACE));
                    }
                }
                return TRUE;
            }
            if (IsComboControl(item->CtlID)) {
                DrawComboItem(state, *item, dpi);
                return TRUE;
            }
            if (IsOwnerDrawButton(item->CtlID)) {
                DrawOwnerButton(state, *item, dpi);
                return TRUE;
            }
            return FALSE;
        }
        case WM_DESTROY:
            ClearPasswordEdits(state);
            return FALSE;
        case WM_NCDESTROY:
            DestroyDialogResources(state);
            return FALSE;
        default:
            return FALSE;
    }
}

}  // namespace

ConnectionDialogResult ShowConnectionDialog(HWND owner,
                                             ConnectionDraft* draft,
                                             const ConnectionDialogOptions& options) {
    ConnectionDialogResult result;
    if (draft == nullptr) {
        result.error = L"内部错误：连接草稿为空";
        return result;
    }

    std::vector<BYTE> dialog_template;
    try {
        dialog_template = BuildDialogTemplate();
    } catch (...) {
        ResetDraft(draft);
        result.error = L"内存不足，无法创建连接对话框";
        return result;
    }

    DialogState state;
    try {
        state.focus_password = options.focus_password;
        state.initial_notice = options.initial_notice;
        state.draft = std::move(*draft);
    } catch (...) {
        state.draft.ClearSecrets();
        ResetDraft(draft);
        result.error = L"内存不足，无法创建连接对话框";
        return result;
    }

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    if (instance == nullptr) {
        state.draft.ClearSecrets();
        ResetDraft(draft);
        result.error = L"无法获取程序模块";
        return result;
    }

    const INT_PTR code = DialogBoxIndirectParamW(
        instance, reinterpret_cast<LPCDLGTEMPLATEW>(dialog_template.data()),
        owner, ConnectionDialogProc, reinterpret_cast<LPARAM>(&state));

    if (state.initialization_failed) {
        state.draft.ClearSecrets();
        ResetDraft(draft);
        result.error = state.error.empty() ? L"连接对话框初始化失败" : state.error;
        return result;
    }
    if (code == IDOK && state.accepted) {
        *draft = std::move(state.draft);
        result.outcome = ConnectionDialogOutcome::kAccepted;
        return result;
    }
    if (code == IDCANCEL) {
        state.draft.ClearSecrets();
        ResetDraft(draft);
        result.outcome = ConnectionDialogOutcome::kCanceled;
        return result;
    }

    state.draft.ClearSecrets();
    ResetDraft(draft);
    result.error = L"无法创建连接对话框";
    return result;
}

}  // namespace sutty
