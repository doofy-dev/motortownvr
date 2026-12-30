#include <windows.h>

#include "d3d_shader.hpp"
#include "world_ui.hpp"

#include <algorithm>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {

constexpr char shader[] = R"(
Texture2D<float4> slate : register(t0);
SamplerState filtered : register(s0);

struct Vertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Vertex vertex_main(uint index : SV_VertexID) {
    Vertex output;
    output.uv = float2(index == 1 ? 2.0 : 0.0, index == 2 ? 2.0 : 0.0);
    output.position = float4(output.uv.x * 2.0 - 1.0, 1.0 - output.uv.y * 2.0, 0.0, 1.0);
    return output;
}

float4 pixel_main(Vertex vertex) : SV_Target {
    float4 color = slate.SampleLevel(filtered, vertex.uv, 0);
    float3 straight = saturate(color.rgb / max(color.a, 0.0001));
    float3 linear_rgb = lerp(straight / 12.92, pow((straight + 0.055) / 1.055, 2.4), step(0.04045, straight));
    return float4(linear_rgb * color.a, color.a);
}

float4 cursor_main(Vertex vertex) : SV_Target {
    static const float2 outline[] = {
        float2(1, 1), float2(16, 14), float2(9, 14), float2(12, 21),
        float2(9, 23), float2(5, 15), float2(1, 19), float2(1, 1)
    };
    float2 sample_pos = vertex.uv * float2(18, 25);
    float distance_squared = 625.0;
    bool inside = false;
    [unroll]
    for (uint i = 0; i < 7; ++i) {
        float2 edge = outline[i + 1] - outline[i];
        float2 offset = sample_pos - outline[i];
        float2 nearest = offset - edge * saturate(dot(offset, edge) / dot(edge, edge));
        distance_squared = min(distance_squared, dot(nearest, nearest));
        bool crosses = (outline[i].y > sample_pos.y) != (outline[i + 1].y > sample_pos.y);
        if (crosses && ((edge.x * offset.y > edge.y * offset.x) == (edge.y > 0.0))) {
            inside = !inside;
        }
    }
    float distance_to_edge = sqrt(distance_squared) * (inside ? 1.0 : -1.0);
    float alpha = saturate(distance_to_edge + 1.0);
    float color = lerp(0.012, 1.0, saturate(distance_to_edge - 0.7));
    return float4(float3(color, color, color) * alpha, alpha);
}
)";

}

HRESULT WorldUi::capture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* desktop, ID3D11Texture2D* scene) {
    D3D11_TEXTURE2D_DESC desc{};
    desktop->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) return E_INVALIDARG;
    if (!slate_target_) {
        device_ = device;
        source_desc_ = desc;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ComPtr<ID3D11Texture2D> slate;
        auto result = device->CreateTexture2D(&desc, nullptr, &slate);
        if (FAILED(result)) return result;
        result = device->CreateRenderTargetView(slate.Get(), nullptr, &slate_target_);
        if (FAILED(result)) return result;
        result = device->CreateShaderResourceView(slate.Get(), nullptr, &slate_view_);
        if (FAILED(result)) return result;
    } else if (desc.Width != source_desc_.Width || desc.Height != source_desc_.Height || desc.Format != source_desc_.Format) {
        return E_INVALIDARG;
    }
    constexpr FLOAT transparent[4]{};
    context->ClearRenderTargetView(slate_target_.Get(), transparent);
    captured_source_ = desktop;
    scene_ = scene;
    return S_OK;
}

void WorldUi::reset_capture() {
    captured_source_ = nullptr;
    scene_ = nullptr;
    processed_slate_ = false;
    if (verbose_logging_) diagnostics_ = {};
    desktop_backgrounds_.clear();
}

void WorldUi::discard_draws() {
    processed_slate_ = false;
    if (verbose_logging_) diagnostics_.discarded = true;
}

bool WorldUi::prepare_blend(ID3D11BlendState* source, const D3D11_BLEND_DESC& desc) {
    if (slate_blend_ && blend_source_.Get() == source) return true;
    auto premultiplied = desc;
    auto& target = premultiplied.RenderTarget[0];
    if (!target.BlendEnable) {
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = D3D11_BLEND_OP_ADD;
    }
    target.RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    target.SrcBlendAlpha = D3D11_BLEND_ONE;
    target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    slate_blend_.Reset();
    blend_source_ = source;
    return SUCCEEDED(device_->CreateBlendState(&premultiplied, &slate_blend_));
}

bool WorldUi::prepare_depth(ID3D11DepthStencilState* source) {
    if (slate_depth_ && depth_source_.Get() == source) return true;
    D3D11_DEPTH_STENCIL_DESC depth{};
    if (source) {
        source->GetDesc(&depth);
    } else {
        depth.DepthEnable = TRUE;
        depth.DepthFunc = D3D11_COMPARISON_LESS;
        depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
        depth.BackFace = depth.FrontFace;
    }
    // Keep Slate's stencil test, including clip masks drawn into its original depth target.
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.StencilWriteMask = 0;
    slate_depth_.Reset();
    depth_source_ = source;
    return SUCCEEDED(device_->CreateDepthStencilState(&depth, &slate_depth_));
}

bool WorldUi::reads_desktop_background(ID3D11DeviceContext* context) const {
    // Slate's D3D11 blur shaders pass the source through pixel shader slot t0.
    ComPtr<ID3D11ShaderResourceView> source;
    context->PSGetShaderResources(0, 1, &source);
    if (!source) return false;
    ComPtr<ID3D11Resource> resource;
    source->GetResource(&resource);
    return resource.Get() == captured_source_ || resource.Get() == scene_ ||
           std::ranges::find(desktop_backgrounds_, resource.Get(), &ComPtr<ID3D11Resource>::Get) !=
               desktop_backgrounds_.end();
}

bool WorldUi::begin_slate_draw(ID3D11DeviceContext* context) {
    if (!captured_source_) return false;
    ID3D11RenderTargetView* targets[2]{};
    ComPtr<ID3D11DepthStencilView> depth_view;
    context->OMGetRenderTargets(2, targets, &depth_view);
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11RenderTargetView> second_target;
    target.Attach(targets[0]);
    second_target.Attach(targets[1]);
    if (!target || second_target) return false;

    ComPtr<ID3D11Resource> resource;
    target->GetResource(&resource);
    if (resource.Get() != captured_source_) {
        if (reads_desktop_background(context) &&
            std::ranges::find(desktop_backgrounds_, resource.Get(), &ComPtr<ID3D11Resource>::Get) ==
                desktop_backgrounds_.end()) {
            desktop_backgrounds_.push_back(std::move(resource));
        }
        return false;
    }
    // The final blur composite has scene pixels baked into it. The projection layer
    // already supplies the scene behind the translucent widgets in the headset.
    if (reads_desktop_background(context)) {
        if (verbose_logging_) ++diagnostics_.background_skipped;
        return false;
    }

    ComPtr<ID3D11BlendState> blend;
    context->OMGetBlendState(&blend, saved_blend_factor_.data(), &saved_sample_mask_);
    D3D11_BLEND_DESC blend_desc{};
    if (blend) {
        blend->GetDesc(&blend_desc);
    } else {
        blend_desc.RenderTarget[0] = {FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD,
                                      D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    }
    // A clip-mask draw updates stencil only. Its result has already been drawn into the game's depth target.
    if (!(blend_desc.RenderTarget[0].RenderTargetWriteMask & (D3D11_COLOR_WRITE_ENABLE_RED |
        D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE))) return false;
    ComPtr<ID3D11DepthStencilState> depth;
    context->OMGetDepthStencilState(&depth, &saved_stencil_ref_);
    if (!prepare_blend(blend.Get(), blend_desc) || !prepare_depth(depth.Get())) {
        if (verbose_logging_) ++diagnostics_.state_failures;
        return false;
    }

    saved_target_ = std::move(target);
    saved_depth_view_ = std::move(depth_view);
    saved_blend_ = std::move(blend);
    saved_depth_ = std::move(depth);
    auto* slate_target = slate_target_.Get();
    context->OMSetRenderTargets(1, &slate_target, saved_depth_view_.Get());
    context->OMSetBlendState(slate_blend_.Get(), saved_blend_factor_.data(), saved_sample_mask_);
    context->OMSetDepthStencilState(slate_depth_.Get(), saved_stencil_ref_);
    return true;
}

void WorldUi::end_slate_draw(ID3D11DeviceContext* context) {
    if (verbose_logging_) ++diagnostics_.replayed;
    auto* target = saved_target_.Get();
    context->OMSetRenderTargets(1, &target, saved_depth_view_.Get());
    context->OMSetBlendState(saved_blend_.Get(), saved_blend_factor_.data(), saved_sample_mask_);
    context->OMSetDepthStencilState(saved_depth_.Get(), saved_stencil_ref_);
    saved_target_.Reset();
    saved_depth_view_.Reset();
    saved_blend_.Reset();
    saved_depth_.Reset();
    processed_slate_ = true;
}

HRESULT WorldUi::initialize_panel(ID3D11Device* device, UINT width, UINT height) {
    device_ = device;
    width_ = width;
    height_ = height;
    auto result = device->CreateDeferredContext(0, &deferred_);
    if (FAILED(result)) return result;

    ComPtr<ID3DBlob> bytecode;
    result = compile_shader(shader, "MotorTownWorldUi", "vertex_main", "vs_5_0", false, &bytecode);
    if (FAILED(result)) return result;
    result = device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &vertex_);
    if (FAILED(result)) return result;
    result = compile_shader(shader, "MotorTownWorldUi", "pixel_main", "ps_5_0", false,
                            bytecode.ReleaseAndGetAddressOf());
    if (FAILED(result)) return result;
    result = device->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &pixel_);
    if (FAILED(result)) return result;

    result = compile_shader(shader, "MotorTownWorldUi", "cursor_main", "ps_5_0", false,
                            bytecode.ReleaseAndGetAddressOf());
    if (FAILED(result)) return result;
    result = device->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &cursor_pixel_);
    if (FAILED(result)) return result;

    D3D11_BLEND_DESC cursor_blend{};
    cursor_blend.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                                   D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                                   D3D11_COLOR_WRITE_ENABLE_ALL};
    result = device->CreateBlendState(&cursor_blend, &cursor_blend_);
    if (FAILED(result)) return result;

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    return device->CreateSamplerState(&sampler, &sampler_);
}

HRESULT WorldUi::add_target(ID3D11Texture2D* texture, DXGI_FORMAT format) {
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> view;
    const auto result = device_->CreateRenderTargetView(texture, &desc, &view);
    if (SUCCEEDED(result)) targets_.push_back(std::move(view));
    return result;
}

void WorldUi::draw_cursor(HWND window) {
    if (verbose_logging_) diagnostics_.cursor = "desktop not focused";
    if (!window || GetForegroundWindow() != window) return;
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (verbose_logging_) diagnostics_.cursor = "cursor hidden or unavailable";
    if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING) || !cursor.hCursor) return;

    auto position = cursor.ptScreenPos;
    RECT client{};
    if (verbose_logging_) diagnostics_.cursor = "outside client or coordinate conversion failed";
    if (!ScreenToClient(window, &position) || !GetClientRect(window, &client) || !PtInRect(&client, position)) return;
    if (verbose_logging_) {
        diagnostics_.cursor_position = position;
        diagnostics_.cursor = "client size differs from Slate backbuffer";
    }
    if (static_cast<UINT>(client.right) != source_desc_.Width || static_cast<UINT>(client.bottom) != source_desc_.Height) return;

    // Draw the cursor in the same pixels as Slate before copying the panel to the headset.
    const D3D11_VIEWPORT viewport{static_cast<float>(position.x), static_cast<float>(position.y), 18, 25, 0, 1};
    auto* target = slate_target_.Get();
    deferred_->OMSetRenderTargets(1, &target, nullptr);
    deferred_->RSSetViewports(1, &viewport);
    deferred_->OMSetBlendState(cursor_blend_.Get(), nullptr, UINT_MAX);
    deferred_->PSSetShader(cursor_pixel_.Get(), nullptr, 0);
    deferred_->Draw(3, 0);
    if (verbose_logging_) diagnostics_.cursor = "drawn in desktop client pixels";
}

HRESULT WorldUi::draw(ID3D11DeviceContext* context, std::size_t target_index, HWND window) {
    if (!processed_slate_ || target_index >= targets_.size()) return E_INVALIDARG;
    auto* input = slate_view_.Get();
    auto* sampler = sampler_.Get();
    auto* target = targets_[target_index].Get();
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(vertex_.Get(), nullptr, 0);
    draw_cursor(window);

    deferred_->OMSetRenderTargets(1, &target, nullptr);
    deferred_->OMSetBlendState(nullptr, nullptr, UINT_MAX);
    deferred_->PSSetShaderResources(0, 1, &input);
    deferred_->PSSetSamplers(0, 1, &sampler);
    deferred_->PSSetShader(pixel_.Get(), nullptr, 0);
    deferred_->RSSetViewports(1, &viewport);
    deferred_->Draw(3, 0);
    ComPtr<ID3D11CommandList> commands;
    const auto result = deferred_->FinishCommandList(FALSE, &commands);
    if (SUCCEEDED(result)) context->ExecuteCommandList(commands.Get(), TRUE);
    return result;
}
