#include <windows.h>

#include "d3d_shader.hpp"
#include "stereo_blit.hpp"

#include <algorithm>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {

constexpr char shader[] = R"(
Texture2D<float4> stereo : register(t0);
SamplerState filtered : register(s0);

cbuffer EyeOffset : register(b0) {
    uint source_x;
};

struct Vertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Vertex vertex_main(uint corner : SV_VertexID) {
    Vertex output;
    output.uv = float2(corner == 1 ? 2.0 : 0.0, corner == 2 ? 2.0 : 0.0);
    output.position = float4(output.uv.x * 2.0 - 1.0, 1.0 - output.uv.y * 2.0, 0.0, 1.0);
    return output;
}

float4 mirror_main(Vertex vertex) : SV_Target {
    return float4(stereo.SampleLevel(filtered, vertex.uv, 0).rgb, 1.0);
}

float4 pixel_main(float4 position : SV_Position) : SV_Target {
    uint2 pixel = uint2(position.xy);
    pixel.x += source_x;
    float3 color = stereo.Load(int3(pixel, 0)).rgb;
#if DECODE_SDR
    color = lerp(color / 12.92, pow((color + 0.055) / 1.055, 2.4), step(0.04045, color));
#endif
    return float4(color, 1.0);
}
)";

DXGI_FORMAT srgb_counterpart(DXGI_FORMAT source) {
    switch (source) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

}

StereoFormat select_stereo_format(DXGI_FORMAT source, std::span<const std::int64_t> supported) {
    const auto has = [supported](DXGI_FORMAT format) {
        return format != DXGI_FORMAT_UNKNOWN && std::ranges::find(supported, format) != supported.end();
    };
    if (const auto srgb = srgb_counterpart(source); has(srgb)) return {srgb, false};
    if (!needs_sdr_decode(source) && has(source)) return {source, false};

    constexpr DXGI_FORMAT formats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
    };
    for (const auto format : formats) {
        if (has(format)) return {format, true};
    }
    return {};
}

HRESULT SceneMirror::initialize(ID3D11Device* device) {
    device_ = device;
    auto result = device_->CreateDeferredContext(0, &deferred_);
    if (FAILED(result)) return result;

    ComPtr<ID3DBlob> bytecode;
    result = compile_shader(shader, "MotorTownSceneMirror", "vertex_main", "vs_5_0", false, &bytecode);
    if (FAILED(result)) return result;
    result = device_->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &vertex_);
    if (FAILED(result)) return result;
    result = compile_shader(shader, "MotorTownSceneMirror", "mirror_main", "ps_5_0", false,
                            bytecode.ReleaseAndGetAddressOf());
    if (FAILED(result)) return result;
    result = device_->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &pixel_);
    if (FAILED(result)) return result;

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    return device_->CreateSamplerState(&sampler, &sampler_);
}

HRESULT SceneMirror::draw(ID3D11DeviceContext* immediate, ID3D11Texture2D* source, ID3D11Texture2D* desktop) {
    ComPtr<ID3D11ShaderResourceView> source_view;
    auto result = device_->CreateShaderResourceView(source, nullptr, &source_view);
    if (FAILED(result)) return result;
    ComPtr<ID3D11RenderTargetView> target_view;
    result = device_->CreateRenderTargetView(desktop, nullptr, &target_view);
    if (FAILED(result)) return result;

    D3D11_TEXTURE2D_DESC desc{};
    desktop->GetDesc(&desc);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0, 1};
    auto* input = source_view.Get();
    auto* target = target_view.Get();
    auto* sampler = sampler_.Get();
    deferred_->PSSetShaderResources(0, 1, &input);
    deferred_->PSSetSamplers(0, 1, &sampler);
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(vertex_.Get(), nullptr, 0);
    deferred_->PSSetShader(pixel_.Get(), nullptr, 0);
    deferred_->RSSetViewports(1, &viewport);
    deferred_->OMSetRenderTargets(1, &target, nullptr);
    deferred_->Draw(3, 0);

    ComPtr<ID3D11CommandList> commands;
    result = deferred_->FinishCommandList(FALSE, &commands);
    if (SUCCEEDED(result)) immediate->ExecuteCommandList(commands.Get(), TRUE);
    return result;
}

HRESULT StereoBlit::initialize(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source) {
    device_ = device;
    source_ = source;
    auto result = device_->CreateDeferredContext(0, &deferred_);
    if (FAILED(result)) return result;

    ComPtr<ID3DBlob> bytecode;
    result = compile_shader(shader, "MotorTownStereoBlit", "vertex_main", "vs_5_0", false, &bytecode);
    if (FAILED(result)) return result;
    result = device_->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &vertex_);
    if (FAILED(result)) return result;

    result = compile_shader(shader, "MotorTownStereoBlit", "pixel_main", "ps_5_0", needs_sdr_decode(source.Format),
                            bytecode.ReleaseAndGetAddressOf());
    if (FAILED(result)) return result;
    result = device_->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &pixel_);
    if (FAILED(result)) return result;

    D3D11_BUFFER_DESC offsets{};
    offsets.ByteWidth = 16;
    offsets.Usage = D3D11_USAGE_IMMUTABLE;
    offsets.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    for (UINT eye = 0; eye < eye_offsets_.size(); ++eye) {
        const std::array<UINT, 4> constants{eye * (source.Width / 2)};
        const D3D11_SUBRESOURCE_DATA data{constants.data(), 0, 0};
        result = device_->CreateBuffer(&offsets, &data, &eye_offsets_[eye]);
        if (FAILED(result)) return result;
    }
    return (source.BindFlags & D3D11_BIND_SHADER_RESOURCE) ? S_OK : create_input_copy();
}

HRESULT StereoBlit::create_input_copy() {
    auto description = source_;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    description.CPUAccessFlags = 0;
    description.MiscFlags = 0;
    auto result = device_->CreateTexture2D(&description, nullptr, &input_copy_);
    if (FAILED(result)) return result;
    return device_->CreateShaderResourceView(input_copy_.Get(), nullptr, &input_copy_view_);
}

HRESULT StereoBlit::add_target(ID3D11Texture2D* texture, DXGI_FORMAT format) {
    std::array<ComPtr<ID3D11RenderTargetView>, 2> views;
    D3D11_RENDER_TARGET_VIEW_DESC description{};
    description.Format = format;
    description.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    description.Texture2DArray.ArraySize = 1;
    for (UINT eye = 0; eye < views.size(); ++eye) {
        description.Texture2DArray.FirstArraySlice = eye;
        const auto result = device_->CreateRenderTargetView(texture, &description, &views[eye]);
        if (FAILED(result)) return result;
    }
    targets_.push_back(std::move(views));
    return S_OK;
}

HRESULT StereoBlit::draw(ID3D11DeviceContext* immediate, ID3D11Texture2D* source, std::size_t target_index,
                         bool use_left_for_both) {
    if (target_index >= targets_.size()) return E_INVALIDARG;

    ComPtr<ID3D11ShaderResourceView> source_view;
    if (!input_copy_) {
        if (FAILED(device_->CreateShaderResourceView(source, nullptr, &source_view))) {
            const auto result = create_input_copy();
            if (FAILED(result)) return result;
        }
    }
    if (input_copy_) {
        deferred_->CopyResource(input_copy_.Get(), source);
        source_view = input_copy_view_;
    }

    ID3D11ShaderResourceView* input = source_view.Get();
    deferred_->PSSetShaderResources(0, 1, &input);
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(vertex_.Get(), nullptr, 0);
    deferred_->PSSetShader(pixel_.Get(), nullptr, 0);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(source_.Width / 2), static_cast<float>(source_.Height), 0, 1};
    deferred_->RSSetViewports(1, &viewport);
    for (UINT eye = 0; eye < 2; ++eye) {
        auto* target = targets_[target_index][eye].Get();
        auto* offset = eye_offsets_[use_left_for_both ? 0 : eye].Get();
        deferred_->PSSetConstantBuffers(0, 1, &offset);
        deferred_->OMSetRenderTargets(1, &target, nullptr);
        deferred_->Draw(3, 0);
    }

    ComPtr<ID3D11CommandList> commands;
    const auto result = deferred_->FinishCommandList(FALSE, &commands);
    if (SUCCEEDED(result)) immediate->ExecuteCommandList(commands.Get(), TRUE);
    return result;
}
