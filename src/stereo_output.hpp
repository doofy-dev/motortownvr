#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <vector>

enum class StereoResolve { unobserved, left_only, native_stereo, repaired_right, routed_right_copy, separate_right };

class StereoOutput {
public:
    using SceneTarget = Microsoft::WRL::ComPtr<ID3D11Texture2D> (*)();

    void reset_frame(UINT width, UINT height);
    bool before_draw(ID3D11DeviceContext* context, SceneTarget scene_target);
    void after_draw(ID3D11DeviceContext* context);
    void route_copy(ID3D11Resource* destination, UINT subresource, UINT& x, UINT y, UINT z,
                    ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* region, SceneTarget scene_target);
    bool before_slate(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer);
    void enable_verbose_logging() { verbose_logging_ = true; }
    ID3D11Texture2D* backbuffer() const { return backbuffer_.Get(); }
    StereoResolve resolve() const { return resolve_; }
    const std::array<unsigned, 2>& backbuffer_copies() const { return backbuffer_copies_; }
    void start_trace();
    void trace_draw(ID3D11DeviceContext* context, UINT count);
    void trace_copy(const char* type, ID3D11Resource* destination, UINT subresource, UINT x, UINT y,
                    ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* region);

private:
    bool resize_target(ID3D11DeviceContext* context, D3D11_TEXTURE2D_DESC desc);

    UINT width_{};
    UINT height_{};
    UINT target_width_{};
    UINT target_height_{};
    bool verbose_logging_{};
    unsigned trace_budget_{};
    std::array<unsigned, 2> backbuffer_copies_{};
    bool scene_finished_{};
    bool right_eye_pending_{};
    bool left_presented_{};
    bool second_eye_ready_{};
    bool copied_right_{};
    StereoResolve resolve_{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> native_right_targets_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_output_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> scene_shader_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> saved_target_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> right_eye_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> right_eye_target_;
};
