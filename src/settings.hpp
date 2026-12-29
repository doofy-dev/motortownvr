#pragma once

#include <windows.h>

#include <cmath>
#include <cwchar>
#include <filesystem>
#include <optional>

namespace settings {

inline DWORD read(const std::filesystem::path& ini, const wchar_t* key, const wchar_t* environment,
                  const wchar_t* fallback, wchar_t (&value)[32]) {
    constexpr DWORD capacity = sizeof(value) / sizeof(*value);
    const DWORD length = GetEnvironmentVariableW(environment, value, capacity);
    if (length != 0) {
        if (length >= capacity) value[0] = L'\0';
        return length;
    }
    return GetPrivateProfileStringW(L"VR", key, fallback, value, capacity, ini.c_str());
}

inline bool enabled(const std::filesystem::path& ini, const wchar_t* key, const wchar_t* environment, bool fallback) {
    wchar_t value[32]{};
    const auto length = read(ini, key, environment, fallback ? L"1" : L"0", value);
    if (length == 1 && (value[0] == L'0' || value[0] == L'1')) return value[0] == L'1';
    return fallback;
}

enum class AOHistory { game_default, shortened, disabled };

inline AOHistory ao_history(const std::filesystem::path& ini) {
    wchar_t value[32]{};
    if (read(ini, L"StabilizeAO", L"MOTORTOWN_VR_STABILIZE_AO", L"1", value) == 1) {
        if (value[0] == L'0') return AOHistory::game_default;
        if (value[0] == L'2') return AOHistory::disabled;
    }
    return AOHistory::shortened;
}

inline std::optional<double> render_scale(const std::filesystem::path& ini) {
    wchar_t value[32]{};
    const auto length = read(ini, L"RenderScale", L"MOTORTOWN_VR_RENDER_SCALE", L"1.0", value);
    wchar_t* end = nullptr;
    const double scale = std::wcstod(value, &end);
    if (length >= std::size(value) - 1 || end == value || *end != L'\0' || !std::isfinite(scale) || scale <= 0.0)
        return std::nullopt;
    return scale;
}

}
