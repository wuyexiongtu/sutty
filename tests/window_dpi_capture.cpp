// P1-04d-3 evidence probe. This is not a CTest: it captures the 80x24 real
// AppWindow at injected 96/168 DPI metrics and the 200x50 offscreen D2D target
// used because 200x50 at 168 DPI does not fit a real desktop window.
//
// The text snapshot is supplied through the existing AppWindow test seam, so
// the 80x24 images exercise the product WM_PAINT -> PaintD2DText path. The
// offscreen images intentionally use the same TextRunBuilder output and only
// prove text/decorations/tofu/DPI metrics; they are not called window shots.
#include "app_window.h"
#include "text_run.h"

#include <windows.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

D2D1_COLOR_F Color(unsigned r, unsigned g, unsigned b, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a);
}

const D2D1_COLOR_F kTextColor = Color(235, 238, 245);
const D2D1_COLOR_F kMutedColor = Color(160, 166, 176);
const D2D1_COLOR_F kAccentColor = Color(120, 190, 255);
const D2D1_COLOR_F kCanvasColor = Color(16, 18, 22);
const D2D1_COLOR_F kSelectionColor = Color(66, 128, 214, 0.62f);
const D2D1_COLOR_F kCursorColor = Color(70, 140, 210);
const D2D1_COLOR_F kCursorTextColor = Color(16, 18, 22);
const D2D1_COLOR_F kCursorBorderColor = Color(190, 225, 255);

WNDPROC g_previous_window_proc = nullptr;

LRESULT CALLBACK CaptureWindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wparam,
    LPARAM lparam) {
    if (message == WM_GETMINMAXINFO && g_previous_window_proc != nullptr) {
        const LRESULT result =
            CallWindowProcW(g_previous_window_proc, hwnd, message, wparam, lparam);
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        // The 168 DPI 80x24 client is taller than the host work area by a few
        // pixels. This is an evidence-harness override only: the product still
        // owns layout, painting and hit testing, but the test window is allowed
        // to extend beyond the desktop so all 24 rows exist in one target.
        info->ptMaxTrackSize.x = 4096;
        info->ptMaxTrackSize.y = 4096;
        return result;
    }
    return g_previous_window_proc != nullptr
               ? CallWindowProcW(
                     g_previous_window_proc, hwnd, message, wparam, lparam)
               : DefWindowProcW(hwnd, message, wparam, lparam);
}

void FillRect(
    ID2D1RenderTarget* target,
    const D2D1_RECT_F& rect,
    ID2D1Brush* brush) {
    target->FillRectangle(&rect, brush);
}

void StrokeRect(
    ID2D1RenderTarget* target,
    const D2D1_RECT_F& rect,
    ID2D1Brush* brush,
    float width) {
    target->DrawRectangle(&rect, brush, width);
}

struct Image {
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> pixels;
};

struct WindowCapture {
    HBITMAP bitmap = nullptr;
    HDC memory_dc = nullptr;
    HDC window_dc = nullptr;
    HGDIOBJ previous_bitmap = nullptr;
    const std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;
};

void ReleaseCapture(WindowCapture& capture) {
    if (capture.memory_dc != nullptr) {
        if (capture.previous_bitmap != nullptr) {
            SelectObject(capture.memory_dc, capture.previous_bitmap);
        }
        DeleteDC(capture.memory_dc);
    }
    if (capture.bitmap != nullptr) {
        DeleteObject(capture.bitmap);
    }
    if (capture.window_dc != nullptr) {
        ReleaseDC(nullptr, capture.window_dc);
    }
    capture = WindowCapture{};
}

bool CaptureWindow(HWND hwnd, Image* out) {
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return false;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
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

    WindowCapture capture{};
    void* bits = nullptr;
    capture.bitmap =
        CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (capture.bitmap == nullptr || bits == nullptr) {
        return false;
    }
    capture.window_dc = GetDC(hwnd);
    capture.memory_dc = CreateCompatibleDC(capture.window_dc);
    if (capture.window_dc == nullptr || capture.memory_dc == nullptr) {
        ReleaseCapture(capture);
        return false;
    }
    capture.previous_bitmap = SelectObject(capture.memory_dc, capture.bitmap);
    if (capture.previous_bitmap == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    // PrintWindow asks USER32 for the full client surface, including the part
    // outside a small remote desktop. BitBlt remains the fallback for drivers
    // that do not implement PrintWindow for a D2D window.
    bool copied = PrintWindow(hwnd, capture.memory_dc, PW_CLIENTONLY) != FALSE;
    if (copied) {
        const std::uint32_t* probe = static_cast<const std::uint32_t*>(bits);
        bool any = false;
        for (int i = 0; i < width * height; ++i) {
            if (probe[i] != 0) {
                any = true;
                break;
            }
        }
        copied = any;
    }
    if (!copied) {
        copied = BitBlt(
            capture.memory_dc,
            0,
            0,
            width,
            height,
            capture.window_dc,
            0,
            0,
            SRCCOPY) != FALSE;
    }

    if (copied) {
        out->width = width;
        out->height = height;
        const std::uint32_t* source = static_cast<const std::uint32_t*>(bits);
        out->pixels.assign(source, source + static_cast<std::size_t>(width) * height);
    }
    ReleaseCapture(capture);
    return copied;
}

bool SavePng(const std::wstring& path, const Image& image) {
    if (image.width <= 0 || image.height <= 0 || image.pixels.empty()) {
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(stream.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    }

    ComPtr<IWICBitmapEncoder> encoder;
    if (SUCCEEDED(hr)) {
        hr = factory->CreateEncoder(
            GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    if (SUCCEEDED(hr)) {
        hr = encoder->CreateNewFrame(frame.GetAddressOf(), properties.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Initialize(properties.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = frame->SetSize(static_cast<UINT>(image.width), static_cast<UINT>(image.height));
    }
    if (SUCCEEDED(hr)) {
        hr = frame->SetResolution(96.0, 96.0);
    }
    if (SUCCEEDED(hr)) {
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        hr = frame->SetPixelFormat(&format);
    }
    if (SUCCEEDED(hr)) {
        const UINT stride = static_cast<UINT>(image.width) * 4;
        hr = frame->WritePixels(
            static_cast<UINT>(image.height),
            stride,
            stride * static_cast<UINT>(image.height),
            reinterpret_cast<BYTE*>(const_cast<std::uint32_t*>(image.pixels.data())));
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }
    return SUCCEEDED(hr);
}

bool IsWide(wchar_t ch) {
    const unsigned value = static_cast<unsigned>(ch);
    return (value >= 0x1100 && value <= 0x115F) ||
           (value >= 0x2E80 && value <= 0xA4CF) ||
           (value >= 0xAC00 && value <= 0xD7A3) ||
           (value >= 0xF900 && value <= 0xFAFF) ||
           (value >= 0xFE10 && value <= 0xFE19) ||
           (value >= 0xFE30 && value <= 0xFE6F) ||
           (value >= 0xFF00 && value <= 0xFF60) ||
           (value >= 0xFFE0 && value <= 0xFFE6);
}

void PutCluster(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    std::wstring cluster,
    unsigned width_cells,
    const D2D1_COLOR_F& color,
    bool underline = false,
    bool strikethrough = false) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return;
    }
    sutty::render::TextCell& cell = snapshot.rows[row].cells[column];
    cell.cluster = std::move(cluster);
    cell.width_cells = width_cells;
    cell.color = color;
    cell.underline = underline;
    cell.strikethrough = strikethrough;
    if (width_cells == 2 && column + 1 < snapshot.rows[row].cells.size()) {
        snapshot.rows[row].cells[column + 1] = sutty::render::TextCell{};
        snapshot.rows[row].cells[column + 1].width_cells = 0;
    }
}

void PutText(
    sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    const std::wstring& text,
    const D2D1_COLOR_F& color,
    bool underline = false,
    bool strikethrough = false) {
    if (row >= snapshot.rows.size()) {
        return;
    }
    unsigned col = column;
    for (wchar_t ch : text) {
        if (col >= snapshot.rows[row].cells.size()) {
            break;
        }
        const unsigned width = IsWide(ch) ? 2u : 1u;
        PutCluster(
            snapshot,
            row,
            col,
            std::wstring(1, ch),
            width,
            color,
            underline,
            strikethrough);
        col += width;
    }
}

void FillSample(
    sutty::render::TextSnapshot& snapshot,
    unsigned columns,
    unsigned rows) {
    snapshot = sutty::render::TextSnapshot{};
    snapshot.rows.resize(rows);
    for (sutty::render::TextRow& row : snapshot.rows) {
        row.cells.resize(columns);
    }
    if (columns == 0 || rows == 0) {
        return;
    }

    wchar_t header[80]{};
    swprintf_s(header, L"sutty P1-04d-3  grid %ux%u", columns, rows);
    PutText(snapshot, 1, 1, header, kTextColor);
    PutText(snapshot, 2, 1, L"ASCII: Aa 0123 [] {} # @ % + - * / = < >", kMutedColor);
    PutText(snapshot, 3, 1, L"CJK: 中文 简体 繁體 日本語 カタカナ 한국어", kTextColor);
    PutText(snapshot, 4, 1, L"tab: ->  symbols: + - * / = < > [ ] { }", kMutedColor);
    PutText(
        snapshot,
        5,
        1,
        L"Powerline: \uE0A0 \uE0A2 \uE0B0 \uE0B2 (expected tofu)",
        kAccentColor);
    PutText(snapshot, 6, 1, L"underline decoration", kTextColor, true, false);
    PutText(snapshot, 7, 1, L"strikethrough decoration", kTextColor, false, true);
    PutText(snapshot, 8, 1, L"selection overlay + cursor text", kMutedColor);

    // The cursor cell is deliberately separate so its glyph is repainted in
    // cursor-text colour by the product path.
    PutText(snapshot, 7, 0, L">", kAccentColor);

    for (unsigned row = 10; row < rows; ++row) {
        wchar_t line[256]{};
        swprintf_s(
            line,
            L"row %02u | abcdefghijklmnopqrstuvwxyz 0123456789 | 中文 | 日本語 | 한국어 |",
            row);
        PutText(snapshot, row, 1, line, row % 2 == 0 ? kMutedColor : kTextColor);
        if (columns > 80) {
            std::wstring tail(columns > 150 ? 40u : 12u, L'.');
            PutText(snapshot, row, columns - static_cast<unsigned>(tail.size()) - 1, tail, kMutedColor);
        }
    }
}

bool ResizeToGrid(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows,
    int* out_client_width,
    int* out_client_height) {
    const sutty::ShellLayout& layout = window.layout();
    const int tab_height = layout.canvas.top;
    const int status_height = layout.status_bar.bottom - layout.status_bar.top;
    const int client_width =
        static_cast<int>(columns) * static_cast<int>(window.grid_cell_width());
    const int client_height =
        static_cast<int>(rows) * static_cast<int>(window.grid_cell_height()) +
        tab_height + status_height;
    if (client_width <= 0 || client_height <= 0) {
        return false;
    }

    RECT outer{0, 0, client_width, client_height};
    if (AdjustWindowRectEx(&outer, WS_OVERLAPPEDWINDOW, TRUE, 0) == FALSE) {
        return false;
    }
    if (SetWindowPos(
            window.hwnd(),
            nullptr,
            0,
            0,
            outer.right - outer.left,
            outer.bottom - outer.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
        return false;
    }
    UpdateWindow(window.hwnd());

    RECT client{};
    if (GetClientRect(window.hwnd(), &client) == FALSE) {
        return false;
    }
    if (out_client_width != nullptr) {
        *out_client_width = client.right - client.left;
    }
    if (out_client_height != nullptr) {
        *out_client_height = client.bottom - client.top;
    }
    std::printf(
        "resize target=%dx%d actual=%dx%d tab=%d status=%d cell=%ux%u\n",
        client_width,
        client_height,
        client.right - client.left,
        client.bottom - client.top,
        tab_height,
        status_height,
        window.grid_cell_width(),
        window.grid_cell_height());
    return true;
}

void InvalidateAndPaint(HWND hwnd) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
        Sleep(20);
    }
}

bool ResizeToExactGrid(
    sutty::AppWindow& window,
    unsigned columns,
    unsigned rows,
    int* out_client_width,
    int* out_client_height) {
    bool resized = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        resized = ResizeToGrid(
            window, columns, rows, out_client_width, out_client_height);
        if (resized && window.grid_columns() == columns &&
            window.grid_rows() == rows) {
            return true;
        }
    }
    return false;
}

bool RunWindowCapture(
    int dpi,
    const std::wstring& path,
    bool* antialias_ok) {
    sutty::AppWindow window(
        GetModuleHandleW(nullptr),
        sutty::win32::DpiMetrics{dpi, dpi});
    if (!window.Create(SW_HIDE)) {
        std::printf("window dpi=%d create=0\n", dpi);
        return false;
    }

    const HWND hwnd = window.hwnd();
    g_previous_window_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(
            hwnd,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&CaptureWindowProc)));
    if (g_previous_window_proc == nullptr) {
        std::printf("window dpi=%d subclass=0\n", dpi);
        return false;
    }

    int client_width = 0;
    int client_height = 0;
    const bool resized =
        ResizeToExactGrid(window, 80, 24, &client_width, &client_height);

    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndPaint(hwnd);

    // Install the capture snapshot only after the initial ShowWindow/WM_SIZE
    // pass: the grid changes there, so UpdateGridLayout rebuilds the static
    // sample; replacing it earlier would silently capture the placeholder text
    // again. Same-size layouts now preserve the injected snapshot (SUT-29).
    // Force the same purposefully narrow chain used by P1-04d-2 so the PUA row
    // is a real missing-glyph tofu box, not a symbol another fallback owns.
    const bool chain_ok =
        window.set_text_chain_families_for_testing(
            {L"Consolas",
             L"Microsoft YaHei",
             L"Malgun Gothic",
             L"Gulim",
             L"Batang",
             L"Arial Unicode MS"});
    InvalidateAndPaint(hwnd);

    sutty::render::TextSnapshot snapshot;
    FillSample(snapshot, window.grid_columns(), window.grid_rows());
    window.set_text_snapshot_for_testing(std::move(snapshot));
    window.set_selection_spans_for_testing({
        sutty::SelectionSpan{7, 4, 8},
        sutty::SelectionSpan{8, 10, 6},
    });
    window.SetCursorCell(7, 0);
    window.set_cursor_visible_for_testing(true);
    InvalidateAndPaint(hwnd);

    D2D1_TEXT_ANTIALIAS_MODE mode = D2D1_TEXT_ANTIALIAS_MODE_DEFAULT;
    if (window.d2d_ready()) {
        mode = window.renderer_for_testing().text_antialias_mode_for_testing();
    }
    *antialias_ok = window.d2d_ready() && mode == D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;

    Image image;
    const bool captured = CaptureWindow(hwnd, &image);
    const bool saved = captured && SavePng(path, image);

    std::printf(
        "window dpi=%d client=%dx%d grid=%ux%u cell=%ux%u d2d=%d mode=%d "
        "capture=%d save=%d path=%ls\n",
        dpi,
        client_width,
        client_height,
        window.grid_columns(),
        window.grid_rows(),
        window.grid_cell_width(),
        window.grid_cell_height(),
        window.d2d_ready() ? 1 : 0,
        static_cast<int>(mode),
        captured ? 1 : 0,
        saved ? 1 : 0,
        path.c_str());

    if (g_previous_window_proc != nullptr) {
        SetWindowLongPtrW(
            hwnd,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(g_previous_window_proc));
        g_previous_window_proc = nullptr;
    }
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    return resized && chain_ok && saved && result == 0 && IsWindow(hwnd) == FALSE;
}

void DrawTextBuild(
    ID2D1RenderTarget* target,
    ID2D1SolidColorBrush* brush,
    const sutty::render::TextRunBuildResult& built) {
    for (const sutty::render::TextRun& run : built.runs) {
        if (run.face.Get() == nullptr || run.glyph_indices.empty() ||
            run.glyph_advances.size() != run.glyph_indices.size() ||
            run.glyph_offsets.size() != run.glyph_indices.size()) {
            continue;
        }
        DWRITE_GLYPH_RUN glyph_run{};
        glyph_run.fontFace = run.face.Get();
        glyph_run.fontEmSize = run.font_em_size;
        glyph_run.glyphCount = static_cast<UINT32>(run.glyph_indices.size());
        glyph_run.glyphIndices = run.glyph_indices.data();
        glyph_run.glyphAdvances = run.glyph_advances.data();
        glyph_run.glyphOffsets = run.glyph_offsets.data();
        glyph_run.isSideways = FALSE;
        glyph_run.bidiLevel = 0;

        brush->SetColor(run.color);
        target->DrawGlyphRun(run.baseline_origin, &glyph_run, brush);
        if (run.synthetic_bold) {
            D2D1_POINT_2F offset = run.baseline_origin;
            offset.x += 1.0f;
            target->DrawGlyphRun(offset, &glyph_run, brush);
        }
    }

    for (const sutty::render::TextDecoration& decoration : built.decorations) {
        brush->SetColor(decoration.color);
        FillRect(target, decoration.rect, brush);
    }
    for (const sutty::render::TextTofuBox& tofu : built.tofu_boxes) {
        brush->SetColor(tofu.color);
        StrokeRect(target, tofu.rect, brush, 1.0f);
    }
}

bool BuildSingleCursorText(
    const sutty::render::TextSnapshot& snapshot,
    unsigned row,
    unsigned column,
    sutty::render::TextChain& chain,
    const sutty::render::FontMetrics& metrics,
    const sutty::render::GridLayout& grid,
    sutty::render::TextRunBuildResult* out) {
    if (row >= snapshot.rows.size() || column >= snapshot.rows[row].cells.size()) {
        return false;
    }
    sutty::render::TextSnapshot single;
    single.rows.resize(1);
    single.rows[0].cells.resize(1);
    single.rows[0].cells[0] = snapshot.rows[row].cells[column];
    single.rows[0].cells[0].color = kCursorTextColor;

    sutty::render::TextRunBuilder builder;
    if (!builder.Build(single, chain, metrics, grid, out)) {
        return false;
    }
    const float dx = static_cast<float>(column) * static_cast<float>(grid.cell_width);
    const float dy = static_cast<float>(row) * static_cast<float>(grid.cell_height);
    for (sutty::render::TextRun& run : out->runs) {
        run.baseline_origin.x += dx;
        run.baseline_origin.y += dy;
    }
    for (sutty::render::TextDecoration& decoration : out->decorations) {
        decoration.rect = D2D1::RectF(
            decoration.rect.left + dx,
            decoration.rect.top + dy,
            decoration.rect.right + dx,
            decoration.rect.bottom + dy);
    }
    for (sutty::render::TextTofuBox& tofu : out->tofu_boxes) {
        tofu.rect = D2D1::RectF(
            tofu.rect.left + dx,
            tofu.rect.top + dy,
            tofu.rect.right + dx,
            tofu.rect.bottom + dy);
    }
    return true;
}

bool RunOffscreenCapture(
    int dpi,
    unsigned columns,
    unsigned rows,
    const std::wstring& path,
    bool* antialias_ok) {
    sutty::render::TextChain chain;
    if (!chain.Initialize(
            {L"Consolas",
             L"Microsoft YaHei",
             L"Malgun Gothic",
             L"Gulim",
             L"Batang",
             L"Arial Unicode MS"})) {
        std::printf("offscreen dpi=%d chain=0\n", dpi);
        return false;
    }
    sutty::render::FontMetrics metrics;
    if (!chain.ComputeMetrics(
            sutty::render::kDefaultFontSizePoints,
            static_cast<unsigned>(dpi),
            &metrics) ||
        !metrics.valid) {
        std::printf("offscreen dpi=%d metrics=0\n", dpi);
        return false;
    }

    sutty::render::GridLayout grid;
    grid.canvas = RECT{
        0,
        0,
        static_cast<LONG>(columns * metrics.cell_width),
        static_cast<LONG>(rows * metrics.cell_height)};
    grid.cell_width = metrics.cell_width;
    grid.cell_height = metrics.cell_height;
    grid.columns = columns;
    grid.rows = rows;
    grid.origin_x = 0;
    grid.origin_y = 0;
    grid.valid = true;

    sutty::render::TextSnapshot snapshot;
    FillSample(snapshot, columns, rows);
    sutty::render::TextRunBuildResult built;
    sutty::render::TextRunBuilder builder;
    if (!builder.Build(snapshot, chain, metrics, grid, &built)) {
        std::printf("offscreen dpi=%d build=0\n", dpi);
        return false;
    }

    const int width = static_cast<int>(grid.canvas.right);
    const int height = static_cast<int>(grid.canvas.bottom);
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

    void* bits = nullptr;
    HBITMAP bitmap =
        CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        return false;
    }
    HDC memory_dc = CreateCompatibleDC(nullptr);
    if (memory_dc == nullptr) {
        DeleteObject(bitmap);
        return false;
    }
    HGDIOBJ previous = SelectObject(memory_dc, bitmap);
    if (previous == nullptr) {
        DeleteDC(memory_dc);
        DeleteObject(bitmap);
        return false;
    }

    ComPtr<ID2D1Factory> factory;
    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
    ComPtr<ID2D1DCRenderTarget> target;
    if (SUCCEEDED(hr)) {
        const D2D1_RENDER_TARGET_PROPERTIES properties =
            D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(
                    DXGI_FORMAT_B8G8R8A8_UNORM,
                    D2D1_ALPHA_MODE_IGNORE),
                96.0f,
                96.0f);
        hr = factory->CreateDCRenderTarget(
            &properties, target.GetAddressOf());
    }
    RECT bind_rect{0, 0, width, height};
    if (SUCCEEDED(hr)) {
        hr = target->BindDC(memory_dc, &bind_rect);
    }
    if (SUCCEEDED(hr)) {
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    const D2D1_TEXT_ANTIALIAS_MODE mode =
        SUCCEEDED(hr) ? target->GetTextAntialiasMode()
                      : D2D1_TEXT_ANTIALIAS_MODE_DEFAULT;
    *antialias_ok = SUCCEEDED(hr) &&
                    mode == D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;

    ComPtr<ID2D1SolidColorBrush> brush;
    if (SUCCEEDED(hr)) {
        hr = target->CreateSolidColorBrush(kTextColor, brush.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        target->BeginDraw();
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->Clear(kCanvasColor);

        // Selection is drawn before glyphs, matching AppWindow's order.
        brush->SetColor(kSelectionColor);
        for (const sutty::SelectionSpan& span : {
                 sutty::SelectionSpan{7, 4, 8},
                 sutty::SelectionSpan{8, 10, 6}}) {
            if (span.row >= grid.rows || span.first_column >= grid.columns) {
                continue;
            }
            const unsigned count =
                std::min(span.column_count, grid.columns - span.first_column);
            RECT cell = grid.CellRect(span.row, span.first_column);
            cell.right = cell.left + static_cast<LONG>(count * grid.cell_width);
            FillRect(
                target.Get(),
                D2D1::RectF(
                    static_cast<float>(cell.left),
                    static_cast<float>(cell.top),
                    static_cast<float>(cell.right),
                    static_cast<float>(cell.bottom)),
                brush.Get());
        }

        DrawTextBuild(target.Get(), brush.Get(), built);

        // Cursor block and cursor-coloured text, matching the product's final
        // PaintD2DCursor pass.
        RECT cursor = grid.CellRect(7, 0);
        brush->SetColor(kCursorColor);
        FillRect(
            target.Get(),
            D2D1::RectF(
                static_cast<float>(cursor.left),
                static_cast<float>(cursor.top),
                static_cast<float>(cursor.right),
                static_cast<float>(cursor.bottom)),
            brush.Get());
        sutty::render::TextRunBuildResult cursor_text;
        if (BuildSingleCursorText(
                snapshot, 7, 0, chain, metrics, grid, &cursor_text)) {
            DrawTextBuild(target.Get(), brush.Get(), cursor_text);
        }
        brush->SetColor(kCursorBorderColor);
        FillRect(
            target.Get(),
            D2D1::RectF(
                static_cast<float>(cursor.left),
                static_cast<float>(cursor.top),
                static_cast<float>(cursor.right),
                static_cast<float>(cursor.top + 1)),
            brush.Get());
        FillRect(
            target.Get(),
            D2D1::RectF(
                static_cast<float>(cursor.left),
                static_cast<float>(cursor.bottom - 1),
                static_cast<float>(cursor.right),
                static_cast<float>(cursor.bottom)),
            brush.Get());
        FillRect(
            target.Get(),
            D2D1::RectF(
                static_cast<float>(cursor.left),
                static_cast<float>(cursor.top),
                static_cast<float>(cursor.left + 1),
                static_cast<float>(cursor.bottom)),
            brush.Get());
        FillRect(
            target.Get(),
            D2D1::RectF(
                static_cast<float>(cursor.right - 1),
                static_cast<float>(cursor.top),
                static_cast<float>(cursor.right),
                static_cast<float>(cursor.bottom)),
            brush.Get());

        hr = target->EndDraw();
    }

    Image image;
    bool saved = false;
    if (SUCCEEDED(hr)) {
        image.width = width;
        image.height = height;
        const std::uint32_t* source = static_cast<const std::uint32_t*>(bits);
        image.pixels.assign(source, source + static_cast<std::size_t>(width) * height);
        saved = SavePng(path, image);
    }

    // Release D2D before the DIB/DC it is bound to.
    target.Reset();
    factory.Reset();
    SelectObject(memory_dc, previous);
    DeleteDC(memory_dc);
    DeleteObject(bitmap);

    std::printf(
        "offscreen dpi=%d grid=%ux%u cell=%ux%u pixels=%dx%d mode=%d "
        "missing=%u save=%d path=%ls\n",
        dpi,
        columns,
        rows,
        metrics.cell_width,
        metrics.cell_height,
        width,
        height,
        static_cast<int>(mode),
        built.missing_glyphs,
        saved ? 1 : 0,
        path.c_str());
    return saved;
}

bool EndsWith(const std::wstring& value, const std::wstring& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring out_dir;
    std::wstring prefix;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--out-dir" && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (arg == L"--prefix" && i + 1 < argc) {
            prefix = argv[++i];
        }
    }
    if (out_dir.empty() || (prefix != L"host" && prefix != L"win7")) {
        std::printf(
            "usage: window_dpi_capture --prefix host|win7 --out-dir <dir>\n");
        return 2;
    }
    if (!EndsWith(out_dir, L"\\") && !EndsWith(out_dir, L"/")) {
        out_dir += L"\\";
    }

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = true;
    bool window_mode_96 = false;
    bool window_mode_168 = false;
    bool offscreen_mode_96 = false;
    bool offscreen_mode_168 = false;

    ok = RunWindowCapture(
             96,
             out_dir + L"p1-04d3-" + prefix + L"-96-80x24.png",
             &window_mode_96) &&
         ok;
    ok = RunWindowCapture(
             168,
             out_dir + L"p1-04d3-" + prefix + L"-168-80x24.png",
             &window_mode_168) &&
         ok;
    ok = RunOffscreenCapture(
             96,
             200,
             50,
             out_dir + L"p1-04d3-" + prefix + L"-96-200x50.png",
             &offscreen_mode_96) &&
         ok;
    ok = RunOffscreenCapture(
             168,
             200,
             50,
             out_dir + L"p1-04d3-" + prefix + L"-168-200x50.png",
             &offscreen_mode_168) &&
         ok;

    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    const bool cleartype_96 = window_mode_96 && offscreen_mode_96;
    const bool cleartype_168 = window_mode_168 && offscreen_mode_168;
    std::printf(
        "window_dpi_capture prefix=%ls cleartype96=%d cleartype168=%d "
        "exit=%d\n",
        prefix.c_str(),
        cleartype_96 ? 1 : 0,
        cleartype_168 ? 1 : 0,
        ok ? 0 : 1);
    return ok ? 0 : 1;
}
