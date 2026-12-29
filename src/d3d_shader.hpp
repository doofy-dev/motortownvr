#pragma once

#include <d3dcompiler.h>
#include <dxgiformat.h>
#include <wrl/client.h>

#include <string_view>

#include "log.hpp"

inline bool needs_sdr_decode(DXGI_FORMAT source) {
    return source == DXGI_FORMAT_R10G10B10A2_UNORM || source == DXGI_FORMAT_R8G8B8A8_UNORM ||
        source == DXGI_FORMAT_B8G8R8A8_UNORM || source == DXGI_FORMAT_B8G8R8X8_UNORM;
}

inline HRESULT compile_shader(std::string_view code, const char* name, const char* entry, const char* profile,
                              bool decode_sdr, ID3DBlob** bytecode) {
    const D3D_SHADER_MACRO definitions[] = {{"DECODE_SDR", decode_sdr ? "1" : "0"}, {nullptr, nullptr}};
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const auto result = D3DCompile(code.data(), code.size(), name, definitions, nullptr, entry, profile,
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode, &errors);
    if (FAILED(result) && errors) log_message(static_cast<const char*>(errors->GetBufferPointer()), result);
    return result;
}
