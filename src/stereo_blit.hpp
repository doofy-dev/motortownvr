#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct StereoFormat {
    DXGI_FORMAT target{DXGI_FORMAT_UNKNOWN};
    bool convert{};
};

StereoFormat select_stereo_format(DXGI_FORMAT source, std::span<const std::int64_t> supported);

class SceneMirror {
public:
    HRESULT initialize(ID3D11Device* device);
    HRESULT draw(ID3D11DeviceContext* immediate, ID3D11Texture2D* source, ID3D11Texture2D* desktop);

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
};

class StereoBlit {
public:
    HRESULT initialize(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source);
    HRESULT add_target(ID3D11Texture2D* texture, DXGI_FORMAT format);
    HRESULT draw(ID3D11DeviceContext* immediate, ID3D11Texture2D* source, std::size_t target_index, bool use_left_for_both);

private:
    HRESULT create_input_copy();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 2> eye_offsets_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> input_copy_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> input_copy_view_;
    std::vector<std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, 2>> targets_;
    D3D11_TEXTURE2D_DESC source_{};
};
