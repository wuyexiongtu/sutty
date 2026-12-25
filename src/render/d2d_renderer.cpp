#include "d2d_renderer.h"

#include <d2d1helper.h>

namespace sutty::render {

namespace {
constexpr unsigned kMaxTargetCreationFailures = 3;
constexpr unsigned kMaxConsecutiveFrameFailures = 3;
}

D2DRenderer::D2DRenderer() noexcept = default;

D2DRenderer::~D2DRenderer() {
    Shutdown();
}

bool D2DRenderer::Initialize(HWND hwnd, unsigned width, unsigned height) noexcept {
    // AUD-71: same rule as Resize - never release a target that an open frame
    // is still using.
    if (in_frame_) {
        return false;
    }
    if (hwnd == nullptr || width == 0 || height == 0) {
        last_hr_ = E_INVALIDARG;
        return false;
    }

    Shutdown();
    hwnd_ = hwnd;
    width_ = width;
    height_ = height;

    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory_);
    if (FAILED(hr) || factory_ == nullptr) {
        factory_ = nullptr;
        state_ = RendererState::kUnavailable;
        last_hr_ = FAILED(hr) ? hr : E_FAIL;
        return false;
    }

    if (!CreateTarget()) {
        if (state_ != RendererState::kUnavailable) {
            state_ = RendererState::kNoTarget;
        }
        return false;
    }

    return true;
}

bool D2DRenderer::TryRecover(HWND hwnd, unsigned width, unsigned height) noexcept {
    if (state_ != RendererState::kUnavailable || in_frame_) {
        return false;
    }
    if (hwnd == nullptr || width == 0 || height == 0) {
        last_hr_ = E_INVALIDARG;
        return false;
    }

    if (Initialize(hwnd, width, height)) {
        consecutive_frame_failures_ = 0;
        target_creation_failures_ = 0;
        return true;
    }

    // Initialize() leaves kNoTarget when target creation failed. That state is
    // retried from OnPaint, which would hammer the device on every frame; the
    // explicit recovery path must stay unavailable until the next event.
    state_ = RendererState::kUnavailable;
    return false;
}

bool D2DRenderer::Resize(unsigned width, unsigned height) noexcept {
    // SUT-20: state rejections must not overwrite the diagnostic that explains
    // why the renderer is in this state; only the zero-size argument error
    // below is a fresh caller error.
    // AUD-71: reject before the zero-size DiscardTarget path so an open frame
    // keeps its target.
    if (in_frame_) {
        return false;
    }
    if (width == 0 || height == 0) {
        DiscardTarget();
        last_hr_ = E_INVALIDARG;
        return false;
    }
    if (state_ == RendererState::kUnavailable || state_ == RendererState::kUninitialized) {
        return false;
    }

    width_ = width;
    height_ = height;

    if (target_ == nullptr) {
        if (!CreateTarget()) {
            if (state_ != RendererState::kUnavailable) {
                state_ = RendererState::kNoTarget;
            }
            return false;
        }
        return true;
    }

    HRESULT hr = target_->Resize(D2D1::SizeU(width, height));
    if (FAILED(hr)) {
        // The target is gone; width_/height_ stay as the request for the next
        // CreateTarget() rather than describing a live target.
        DiscardTarget();
        last_hr_ = hr;
        return false;
    }

    last_hr_ = S_OK;
    state_ = RendererState::kReady;
    return true;
}

bool D2DRenderer::BeginFrame() noexcept {
    // R8: a renderer parked in kUnavailable/kUninitialized keeps the diagnostic
    // that explains the state instead of overwriting it with E_FAIL.
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return false;
    }
    if (in_frame_) {
        last_hr_ = E_FAIL;
        return false;
    }

    if (target_ == nullptr) {
        if (!CreateTarget()) {
            if (state_ != RendererState::kUnavailable) {
                state_ = RendererState::kNoTarget;
            }
            return false;
        }
    }

    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    in_frame_ = true;
    last_hr_ = S_OK;
    return true;
}

void D2DRenderer::FillRect(const D2D1_RECT_F& rect, const D2D1_COLOR_F& color) noexcept {
    // R8: state rejection preserves the diagnostic; protocol misuse (no open
    // frame or missing target/brush) reports E_FAIL.
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return;
    }
    if (!in_frame_ || target_ == nullptr || brush_ == nullptr) {
        last_hr_ = E_FAIL;
        return;
    }

    brush_->SetColor(color);
    target_->FillRectangle(rect, brush_);
    last_hr_ = S_OK;
}

bool D2DRenderer::DrawGlyphRun(
    const DWRITE_GLYPH_RUN& run,
    const D2D1_POINT_2F& baseline_origin,
    const D2D1_COLOR_F& color) noexcept {
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return false;
    }
    if (!in_frame_ || target_ == nullptr || brush_ == nullptr) {
        last_hr_ = E_FAIL;
        return false;
    }
    if (run.fontFace == nullptr || run.fontEmSize <= 0.0f ||
        run.glyphCount == 0 || run.glyphIndices == nullptr) {
        last_hr_ = E_INVALIDARG;
        return false;
    }

    brush_->SetColor(color);
    target_->DrawGlyphRun(
        baseline_origin,
        &run,
        brush_,
        DWRITE_MEASURING_MODE_NATURAL);
    last_hr_ = S_OK;
    return true;
}

bool D2DRenderer::DrawRect(
    const D2D1_RECT_F& rect,
    const D2D1_COLOR_F& color,
    float stroke_width) noexcept {
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return false;
    }
    if (!in_frame_ || target_ == nullptr || brush_ == nullptr) {
        last_hr_ = E_FAIL;
        return false;
    }
    if (stroke_width <= 0.0f || rect.right <= rect.left || rect.bottom <= rect.top) {
        last_hr_ = E_INVALIDARG;
        return false;
    }

    brush_->SetColor(color);
    target_->DrawRectangle(rect, brush_, stroke_width);
    last_hr_ = S_OK;
    return true;
}

bool D2DRenderer::PushClip(const D2D1_RECT_F& rect) noexcept {
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return false;
    }
    if (!in_frame_ || target_ == nullptr) {
        last_hr_ = E_FAIL;
        return false;
    }
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        last_hr_ = E_INVALIDARG;
        return false;
    }
    target_->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);
    last_hr_ = S_OK;
    return true;
}

void D2DRenderer::PopClip() noexcept {
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return;
    }
    if (!in_frame_ || target_ == nullptr) {
        last_hr_ = E_FAIL;
        return;
    }
    target_->PopAxisAlignedClip();
    last_hr_ = S_OK;
}

FrameResult D2DRenderer::EndFrame() noexcept {
    // R8: same rule as BeginFrame/FillRect — state rejection keeps last_hr_.
    if (state_ == RendererState::kUnavailable ||
        state_ == RendererState::kUninitialized) {
        return FrameResult::kUnavailable;
    }
    if (!in_frame_ || target_ == nullptr) {
        last_hr_ = E_FAIL;
        return FrameResult::kUnavailable;
    }

    HRESULT hr = S_OK;
#ifdef SUTTY_D2D_TEST_HOOKS
    if (end_draw_result_overridden_) {
        hr = end_draw_result_override_;
    } else
#endif
    {
        hr = target_->EndDraw();
    }
    in_frame_ = false;
    last_hr_ = hr;

    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardTarget();
        ++consecutive_frame_failures_;
        if (consecutive_frame_failures_ >= kMaxConsecutiveFrameFailures) {
            state_ = RendererState::kUnavailable;
            return FrameResult::kUnavailable;
        }
        return FrameResult::kRetry;
    }

    if (FAILED(hr)) {
        // AUD-17: a hard EndDraw failure must consume the same frame budget as
        // RECREATE; otherwise "create ok, EndDraw failed" rebuilds every frame.
        DiscardTarget();
        ++consecutive_frame_failures_;
        if (consecutive_frame_failures_ >= kMaxConsecutiveFrameFailures) {
            state_ = RendererState::kUnavailable;
        }
        return FrameResult::kUnavailable;
    }

    consecutive_frame_failures_ = 0;
    target_creation_failures_ = 0;
    return FrameResult::kOk;
}

#ifdef SUTTY_D2D_TEST_HOOKS
void D2DRenderer::SetEndDrawResultForTesting(HRESULT result) noexcept {
    end_draw_result_overridden_ = true;
    end_draw_result_override_ = result;
}
#endif

void D2DRenderer::DiscardTarget() noexcept {
    // AUD-71: an open frame owns the target; callers must end the frame first.
    if (in_frame_) {
        return;
    }
    ReleaseTarget();
    if (state_ == RendererState::kReady) {
        state_ = RendererState::kNoTarget;
    }
}

void D2DRenderer::Shutdown() noexcept {
    // AUD-71: never release a target that still has an open BeginDraw frame;
    // close it first so explicit mid-frame teardown stays well defined.
    if (in_frame_ && target_ != nullptr) {
        target_->EndDraw();
    }
    ReleaseTarget();
    if (factory_ != nullptr) {
        factory_->Release();
        factory_ = nullptr;
    }

    hwnd_ = nullptr;
    width_ = 0;
    height_ = 0;
    target_creation_failures_ = 0;
    consecutive_frame_failures_ = 0;
    software_target_ = false;
    state_ = RendererState::kUninitialized;
    last_hr_ = E_NOTIMPL;
#ifdef SUTTY_D2D_TEST_HOOKS
    end_draw_result_overridden_ = false;
    end_draw_result_override_ = S_OK;
#endif
}

RendererState D2DRenderer::state() const noexcept {
    return state_;
}

bool D2DRenderer::ready() const noexcept {
    return state_ == RendererState::kReady;
}

bool D2DRenderer::software_target() const noexcept {
    return software_target_;
}

HRESULT D2DRenderer::last_hr() const noexcept {
    return last_hr_;
}

bool D2DRenderer::CreateTarget() noexcept {
    ReleaseTarget();

    if (factory_ == nullptr || hwnd_ == nullptr || width_ == 0 || height_ == 0) {
        last_hr_ = E_UNEXPECTED;
        return RegisterTargetCreationFailure();
    }
    if (IsWindow(hwnd_) == FALSE) {
        last_hr_ = E_INVALIDARG;
        return RegisterTargetCreationFailure();
    }

    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    const D2D1_HWND_RENDER_TARGET_PROPERTIES hwnd_properties = D2D1::HwndRenderTargetProperties(
        hwnd_, D2D1::SizeU(width_, height_), D2D1_PRESENT_OPTIONS_IMMEDIATELY);

    HRESULT hr = factory_->CreateHwndRenderTarget(properties, hwnd_properties, &target_);
    if (FAILED(hr) || target_ == nullptr) {
        target_ = nullptr;
        last_hr_ = FAILED(hr) ? hr : E_FAIL;
        return RegisterTargetCreationFailure();
    }

    hr = target_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f), &brush_);
    if (FAILED(hr) || brush_ == nullptr) {
        ReleaseTarget();
        last_hr_ = FAILED(hr) ? hr : E_FAIL;
        return RegisterTargetCreationFailure();
    }

    // P1-04b-1: terminal body text defaults to ClearType on the opaque software
    // target. If real output shows colour fringing, P1-04c/d can drop to
    // grayscale without changing the glyph-run API.
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

    target_creation_failures_ = 0;
    software_target_ = true;
    state_ = RendererState::kReady;
    last_hr_ = S_OK;
    return true;
}

bool D2DRenderer::RegisterTargetCreationFailure() noexcept {
    ++target_creation_failures_;
    if (target_creation_failures_ >= kMaxTargetCreationFailures) {
        state_ = RendererState::kUnavailable;
    }
    return false;
}

void D2DRenderer::ReleaseTarget() noexcept {
    in_frame_ = false;
    if (brush_ != nullptr) {
        brush_->Release();
        brush_ = nullptr;
    }
    if (target_ != nullptr) {
        target_->Release();
        target_ = nullptr;
    }
    software_target_ = false;
}

}  // namespace sutty::render
