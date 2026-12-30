#include "stereo_output.hpp"
#include "log.hpp"

#include <algorithm>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace {

constexpr auto scene_format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr UINT max_allocation_padding = 7;

bool replaces_scene_color(ID3D11DeviceContext* context) {
    ComPtr<ID3D11BlendState> blend;
    UINT sample_mask = 0;
    context->OMGetBlendState(&blend, nullptr, &sample_mask);
    if (!(sample_mask & 1)) return false;
    if (!blend) return true;

    D3D11_BLEND_DESC description{};
    blend->GetDesc(&description);
    const auto& target = description.RenderTarget[0];
    constexpr auto rgb = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                         D3D11_COLOR_WRITE_ENABLE_BLUE;
    return !target.BlendEnable && (target.RenderTargetWriteMask & rgb) == rgb;
}

}

void StereoOutput::reset_frame(UINT width, UINT height) {
    backbuffer_.Reset();
    width_ = width;
    height_ = height;
    if (verbose_logging_) {
        trace_budget_ = 0;
        backbuffer_copies_ = {};
    }
    scene_finished_ = false;
    right_eye_pending_ = false;
    left_presented_ = false;
    second_eye_ready_ = false;
    copied_right_ = false;
    resolve_ = StereoResolve::unobserved;
    native_right_targets_.clear();
    scene_output_.Reset();
    scene_shader_.Reset();
}

void StereoOutput::start_trace() {
    trace_budget_ = 96;
    log_message("Stereo draw and copy trace begins");
}

void StereoOutput::trace_draw(ID3D11DeviceContext* context, UINT count) {
    if (!trace_budget_ || scene_finished_ || count > 12) return;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(1, &target, &depth);
    if (!target || depth) return;
    ComPtr<ID3D11Resource> resource;
    target->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource.As(&texture))) return;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Width < width_ / 2 || desc.Height < height_ / 2 ||
        (desc.Format != scene_format && resource.Get() != backbuffer_.Get())) return;

    D3D11_VIEWPORT viewport{};
    D3D11_RECT scissor{};
    UINT states = 1;
    context->RSGetViewports(&states, &viewport);
    states = 1;
    context->RSGetScissorRects(&states, &scissor);
    ComPtr<ID3D11PixelShader> shader;
    ComPtr<ID3D11ShaderResourceView> input;
    ComPtr<ID3D11Resource> source;
    context->PSGetShader(&shader, nullptr, nullptr);
    context->PSGetShaderResources(0, 1, &input);
    if (input) input->GetResource(&source);
    char details[300]{};
    std::snprintf(details, sizeof(details),
                  "Stereo draw n=%u target %p %ux%u format %u viewport %.0f,%.0f %.0fx%.0f scissor %ld,%ld-%ld,%ld "
                  "shader %p source %p opaque %d",
                  count, static_cast<void*>(resource.Get()), desc.Width, desc.Height, static_cast<unsigned>(desc.Format),
                  viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height,
                  scissor.left, scissor.top, scissor.right, scissor.bottom,
                  static_cast<void*>(shader.Get()), static_cast<void*>(source.Get()), replaces_scene_color(context));
    log_message(details);
    --trace_budget_;
}

void StereoOutput::trace_copy(const char* type, ID3D11Resource* destination, UINT subresource, UINT x, UINT y,
                              ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* region) {
    if (!trace_budget_ || scene_finished_ || destination != backbuffer_.Get()) return;
    char details[256]{};
    if (region) {
        std::snprintf(details, sizeof(details), "Stereo %s to backbuffer at %u,%u mip %u source %p mip %u box %u,%u-%u,%u",
                      type, x, y, subresource, static_cast<void*>(source), source_subresource,
                      region->left, region->top, region->right, region->bottom);
    } else {
        std::snprintf(details, sizeof(details), "Stereo %s to backbuffer at %u,%u mip %u source %p mip %u",
                      type, x, y, subresource, static_cast<void*>(source), source_subresource);
    }
    log_message(details);
    --trace_budget_;
}

bool StereoOutput::resize_target(ID3D11DeviceContext* context, D3D11_TEXTURE2D_DESC desc) {
    if (right_eye_target_ && target_width_ == desc.Width && target_height_ == desc.Height) return true;

    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = 0;
    right_eye_target_.Reset();
    right_eye_.Reset();
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &right_eye_)) ||
        FAILED(device->CreateRenderTargetView(right_eye_.Get(), nullptr, &right_eye_target_))) return false;
    target_width_ = desc.Width;
    target_height_ = desc.Height;
    return true;
}

bool StereoOutput::before_draw(ID3D11DeviceContext* context, SceneTarget scene_target) {
    if (scene_finished_ || saved_target_ || !width_ || width_ % 2 != 0 || !height_) return false;

    const auto eye_width = static_cast<float>(width_ / 2);
    D3D11_VIEWPORT viewport{};
    UINT count = 1;
    context->RSGetViewports(&count, &viewport);
    if (count != 1 || viewport.TopLeftY != 0 || viewport.Width != eye_width ||
        viewport.Height != static_cast<float>(height_) ||
        (viewport.TopLeftX != 0 && viewport.TopLeftX != eye_width)) return false;
    const bool native_right = viewport.TopLeftX == eye_width;
    if (!native_right && (right_eye_pending_ || copied_right_ || resolve_ == StereoResolve::native_stereo)) return false;

    D3D11_RECT scissor{};
    count = 1;
    context->RSGetScissorRects(&count, &scissor);
    if (count != 1 || scissor.left != static_cast<LONG>(viewport.TopLeftX) || scissor.top != 0 ||
        scissor.right != scissor.left + static_cast<LONG>(eye_width) ||
        scissor.bottom != static_cast<LONG>(height_)) return false;

    ID3D11RenderTargetView* targets[2]{};
    ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(2, targets, &depth);
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11RenderTargetView> other;
    target.Attach(targets[0]);
    other.Attach(targets[1]);
    if (!target || other || depth) return false;

    D3D11_RENDER_TARGET_VIEW_DESC view{};
    target->GetDesc(&view);
    if (view.Format != scene_format || view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
        view.Texture2D.MipSlice != 0) return false;

    ComPtr<ID3D11Resource> resource;
    target->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    // Unreal can align the intermediate allocation while the viewport and copy box retain their exact eye size.
    if (desc.Width < width_ || desc.Width - width_ > max_allocation_padding ||
        desc.Height < height_ || desc.Height - height_ > max_allocation_padding || desc.Format != scene_format ||
        desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.Usage != D3D11_USAGE_DEFAULT) return false;

    ComPtr<ID3D11PixelShader> shader;
    context->PSGetShader(&shader, nullptr, nullptr);
    if (!shader || !replaces_scene_color(context)) return false;

    // Loading can replace the viewport texture without changing its size.
    // Resolve its identity on the render thread before classifying this frame's draws and copies.
    if (!backbuffer_) backbuffer_ = scene_target();

    // The final right-eye blit may follow draws into an intermediate target. Record
    // its destination separately from the candidate used for left-rectangle repair.
    if (native_right &&
        std::ranges::none_of(native_right_targets_, [&](const auto& seen) { return seen.Get() == texture.Get(); })) {
        native_right_targets_.push_back(texture);
    }

    // A draw that samples the intermediate scene can finish the left eye before any copy.
    if (!native_right && !left_presented_ && texture.Get() == backbuffer_.Get() && scene_output_ &&
        scene_output_.Get() != texture.Get()) {
        ComPtr<ID3D11ShaderResourceView> input;
        ComPtr<ID3D11Resource> source;
        context->PSGetShaderResources(0, 1, &input);
        if (input) input->GetResource(&source);
        if (source.Get() == scene_output_.Get()) {
            left_presented_ = true;
            return false;
        }
    }

    if (!native_right && left_presented_ && texture.Get() != backbuffer_.Get()) {
        // The left output is complete. Remember the next scene output without requiring
        // both eyes to use the same intermediate texture or pixel shader.
        scene_output_ = texture;
        scene_shader_ = shader;
        second_eye_ready_ = true;
        return false;
    }

    // Both eyes normally resolve to adjacent halves of the same scene output. In some worlds Unreal
    // resolves both into the left rectangle. Preserve that rectangle and let the second resolve run
    // with its original shader coordinates in a temporary target of the same size.
    if (scene_output_.Get() != texture.Get() || scene_shader_.Get() != shader.Get()) {
        if (!native_right) {
            scene_output_ = texture;
            scene_shader_ = shader;
            resolve_ = StereoResolve::left_only;
        }
        return false;
    }
    if (native_right) {
        if (right_eye_pending_) {
            // A subsequent native right-eye resolve means the repeated left draw belonged to the left eye.
            const D3D11_BOX left_rect{0, 0, 0, width_ / 2, height_, 1};
            context->CopySubresourceRegion(texture.Get(), 0, 0, 0, 0, right_eye_.Get(), 0, &left_rect);
            right_eye_pending_ = false;
        }
        resolve_ = StereoResolve::native_stereo;
        return false;
    }
    if (!resize_target(context, desc)) return false;

    saved_target_ = target;
    auto* right_eye_target = right_eye_target_.Get();
    context->OMSetRenderTargets(1, &right_eye_target, nullptr);
    return true;
}

void StereoOutput::after_draw(ID3D11DeviceContext* context) {
    auto* target = saved_target_.Get();
    context->OMSetRenderTargets(1, &target, nullptr);
    saved_target_.Reset();
    right_eye_pending_ = true;
}

void StereoOutput::route_copy(ID3D11Resource* destination, UINT subresource, UINT& x, UINT y, UINT z,
                              ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* region,
                              SceneTarget scene_target) {
    if (scene_finished_ || !width_ || !height_ || subresource != 0 || y != 0 || z != 0 || source_subresource != 0 ||
        !region || region->top != 0 || region->bottom != height_ || region->front != 0 || region->back != 1 ||
        region->right != region->left + width_ / 2 || (x != 0 && x != width_ / 2)) return;
    if (!backbuffer_) backbuffer_ = scene_target();
    if (!backbuffer_ || destination != backbuffer_.Get()) return;

    if (x == width_ / 2) {
        copied_right_ = true;
        if (verbose_logging_) ++backbuffer_copies_[1];
        return;
    }
    if (region->left != 0) return;
    if (source == scene_output_.Get() && second_eye_ready_ && !copied_right_) {
        x = width_ / 2;
        copied_right_ = true;
        resolve_ = StereoResolve::routed_right_copy;
        if (verbose_logging_) ++backbuffer_copies_[1];
        return;
    }
    if (source == scene_output_.Get() && !right_eye_pending_ && !copied_right_) left_presented_ = true;
    if (verbose_logging_) ++backbuffer_copies_[0];
}

bool StereoOutput::before_slate(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer) {
    D3D11_TEXTURE2D_DESC desc{};
    backbuffer->GetDesc(&desc);
    if (desc.Width != width_ || desc.Height != height_ || desc.Format != scene_format ||
        desc.ArraySize != 1 || desc.SampleDesc.Count != 1) {
        return false;
    }

    scene_finished_ = true;
    if (trace_budget_) {
        char details[192]{};
        std::snprintf(details, sizeof(details), "Stereo output before Slate backbuffer %p scene %p "
                      "left presented %d second scene drawn %d scratch pending %d right copied %d",
                      static_cast<void*>(backbuffer), static_cast<void*>(scene_output_.Get()),
                      left_presented_, second_eye_ready_, right_eye_pending_, copied_right_);
        log_message(details);
    }
    const bool native_copy = copied_right_ && backbuffer_.Get() == backbuffer;
    if (resolve_ == StereoResolve::routed_right_copy && native_copy) return true;
    if (native_copy || std::ranges::any_of(native_right_targets_, [&](const auto& seen) { return seen.Get() == backbuffer; })) {
        right_eye_pending_ = false;
        resolve_ = StereoResolve::native_stereo;
        return false;
    }
    if (!right_eye_pending_) return false;

    // Both the desktop mirror and OpenXR use this scene after the eye has been repaired.
    const D3D11_BOX right_eye_rect{0, 0, 0, width_ / 2, height_, 1};
    context->CopySubresourceRegion(backbuffer, 0, width_ / 2, 0, 0, right_eye_.Get(), 0, &right_eye_rect);
    right_eye_pending_ = false;
    resolve_ = StereoResolve::repaired_right;
    return true;
}
