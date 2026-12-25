#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

namespace sutty::render {

enum class RendererState {
    kUninitialized,
    kReady,
    kNoTarget,
    kUnavailable
};

enum class FrameResult {
    kOk,
    kRetry,
    kUnavailable
};

// P1-03a D2D 1.0 software render-target wrapper. P1-03a-C owns the software
// target lifecycle, frame bracketing, resize, and target recreation; P1-03a-E
// adds the consecutive-recreation failure guard; SUT-01 adds a separate
// consecutive-frame failure budget so repeated EndFrame recreate errors cannot
// bypass the fallback limit; grid and text rendering remain later phases.
class D2DRenderer {
public:
    D2DRenderer() noexcept;
    ~D2DRenderer();

    D2DRenderer(const D2DRenderer&) = delete;
    D2DRenderer& operator=(const D2DRenderer&) = delete;

    bool Initialize(HWND hwnd, unsigned width, unsigned height) noexcept;
    // SUT-19: only a renderer already parked in kUnavailable (frame/target
    // failure budget exhausted) may be revived, and only from an explicit
    // display/DPI event. A failed recovery stays kUnavailable so WM_PAINT
    // cannot start retrying targets on every frame.
    bool TryRecover(HWND hwnd, unsigned width, unsigned height) noexcept;
    bool Resize(unsigned width, unsigned height) noexcept;
    bool BeginFrame() noexcept;
    void FillRect(const D2D1_RECT_F& rect, const D2D1_COLOR_F& color) noexcept;
    // P1-04b-1: the single D2D text primitive. Callers own the glyph arrays and
    // font face for the duration of the call; the renderer only binds the brush
    // and issues DrawGlyphRun with natural measuring.
    bool DrawGlyphRun(
        const DWRITE_GLYPH_RUN& run,
        const D2D1_POINT_2F& baseline_origin,
        const D2D1_COLOR_F& color) noexcept;
    // P1-04b-4 uses this for missing-glyph tofu; P1-04c reuses it for underline
    // and strikethrough rectangles.
    bool DrawRect(
        const D2D1_RECT_F& rect,
        const D2D1_COLOR_F& color,
        float stroke_width) noexcept;
    // P4-07 P2-2: per-pane viewport clipping. Push returns false without
    // touching the clip stack when no frame/target is active; callers pop only
    // after a successful push.
    bool PushClip(const D2D1_RECT_F& rect) noexcept;
    void PopClip() noexcept;
    FrameResult EndFrame() noexcept;

    void DiscardTarget() noexcept;
    // SUT-25: a released renderer reports E_NOTIMPL so callers can tell
    // "nothing implemented yet / already shut down" from a real success code.
    void Shutdown() noexcept;

    RendererState state() const noexcept;
    bool ready() const noexcept;
    bool software_target() const noexcept;
    // R8: failures caused by the renderer state (kUnavailable/kUninitialized)
    // leave this value untouched so it still explains how we got there; only
    // protocol misuse such as an unexpected BeginFrame/EndFrame overwrites it.
    HRESULT last_hr() const noexcept;
    unsigned width() const noexcept { return width_; }
    unsigned height() const noexcept { return height_; }

#ifdef SUTTY_D2D_TEST_HOOKS
    // Test-only: simulate ID2D1HwndRenderTarget::EndDraw's HRESULT without
    // replacing the real render target. Used by the SUT-01 failure-budget test.
    void SetEndDrawResultForTesting(HRESULT result) noexcept;
    bool in_frame_for_testing() const noexcept { return in_frame_; }
    // P1-04d-3: expose the mode the target actually accepted after
    // SetTextAntialiasMode, rather than assuming the requested mode stuck.
    D2D1_TEXT_ANTIALIAS_MODE text_antialias_mode_for_testing() const noexcept {
        return target_ != nullptr ? target_->GetTextAntialiasMode()
                                  : D2D1_TEXT_ANTIALIAS_MODE_DEFAULT;
    }
#endif

private:
    bool CreateTarget() noexcept;
    bool RegisterTargetCreationFailure() noexcept;
    void ReleaseTarget() noexcept;

    RendererState state_ = RendererState::kUninitialized;
    HRESULT last_hr_ = E_NOTIMPL;
    HWND hwnd_ = nullptr;
    ID2D1Factory* factory_ = nullptr;
    ID2D1HwndRenderTarget* target_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    unsigned width_ = 0;
    unsigned height_ = 0;
    unsigned target_creation_failures_ = 0;
    unsigned consecutive_frame_failures_ = 0;
    bool software_target_ = false;
    bool in_frame_ = false;
#ifdef SUTTY_D2D_TEST_HOOKS
    bool end_draw_result_overridden_ = false;
    HRESULT end_draw_result_override_ = S_OK;
#endif
};

}  // namespace sutty::render
