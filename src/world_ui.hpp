#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <vector>

class WorldUi {
public:
    struct CaptureDiagnostics {
        unsigned replayed{};
        unsigned background_skipped{};
        unsigned state_failures{};
        bool discarded{};
        const char* cursor{"not drawn"};
        POINT cursor_position{};
    };

    HRESULT capture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* desktop, ID3D11Texture2D* scene);
    void reset_capture();
    bool has_capture() const { return captured_source_ != nullptr; }
    bool has_draws() const { return processed_slate_; }
    void discard_draws();
    void enable_verbose_logging() { verbose_logging_ = true; }
    const CaptureDiagnostics& diagnostics() const { return diagnostics_; }
    bool begin_slate_draw(ID3D11DeviceContext* context);
    void end_slate_draw(ID3D11DeviceContext* context);
    HRESULT initialize_panel(ID3D11Device* device, UINT width, UINT height);
    HRESULT add_target(ID3D11Texture2D* texture, DXGI_FORMAT format);
    HRESULT draw(ID3D11DeviceContext* context, std::size_t target_index, HWND window);

private:
    bool prepare_blend(ID3D11BlendState* source, const D3D11_BLEND_DESC& desc);
    bool prepare_depth(ID3D11DepthStencilState* source);
    bool reads_desktop_background(ID3D11DeviceContext* context) const;
    void draw_cursor(HWND window);

    ID3D11Texture2D* captured_source_{};
    ID3D11Texture2D* scene_{};
    bool processed_slate_{};
    bool verbose_logging_{};
    CaptureDiagnostics diagnostics_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Resource>> desktop_backgrounds_;
    D3D11_TEXTURE2D_DESC source_desc_{};
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> slate_target_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> slate_view_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> saved_target_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> saved_depth_view_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> saved_blend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> saved_depth_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_source_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> slate_blend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_source_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> slate_depth_;
    std::array<FLOAT, 4> saved_blend_factor_{};
    UINT saved_sample_mask_{};
    UINT saved_stencil_ref_{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_pixel_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursor_blend_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> targets_;
    UINT width_{};
    UINT height_{};
};
