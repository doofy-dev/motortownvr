#include "game_build.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

namespace game {
namespace {

using Bytes = std::span<const unsigned char>;

struct FileImage {
    HANDLE file{INVALID_HANDLE_VALUE};
    HANDLE mapping{};
    Bytes bytes;

    explicit FileImage(const std::filesystem::path& path) {
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER size{};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart <= 0) return;
        mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping) return;
        const auto* data = static_cast<const unsigned char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        if (data) bytes = {data, static_cast<std::size_t>(size.QuadPart)};
    }

    ~FileImage() {
        if (!bytes.empty()) UnmapViewOfFile(bytes.data());
        if (mapping) CloseHandle(mapping);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

template <class T>
std::optional<T> read(Bytes bytes, std::size_t offset) {
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) return {};
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

struct Section {
    Region region;
    Bytes bytes;

    Bytes at(std::uintptr_t rva) const {
        if (rva < region.rva || rva - region.rva >= bytes.size()) return {};
        return bytes.subspan(rva - region.rva);
    }
};

struct Image {
    IMAGE_NT_HEADERS64 headers{};
    Section text, rdata, data;

    bool parse(Bytes bytes) {
        const auto dos = read<IMAGE_DOS_HEADER>(bytes, 0);
        if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(*dos))) return false;
        const auto nt = read<IMAGE_NT_HEADERS64>(bytes, dos->e_lfanew);
        if (!nt || nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            (nt->FileHeader.Characteristics & (IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL)) != IMAGE_FILE_EXECUTABLE_IMAGE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64)) return false;
        headers = *nt;

        std::size_t offset = dos->e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt->FileHeader.SizeOfOptionalHeader;
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, offset += sizeof(IMAGE_SECTION_HEADER)) {
            const auto section = read<IMAGE_SECTION_HEADER>(bytes, offset);
            if (!section) return false;
            const auto size = section->Misc.VirtualSize;
            const auto raw_size = std::min(size, section->SizeOfRawData);
            const auto rva = section->VirtualAddress;
            if (!Region{0, nt->OptionalHeader.SizeOfImage}.contains(rva, size) ||
                section->PointerToRawData > bytes.size() || raw_size > bytes.size() - section->PointerToRawData) return false;
            const Section value{{rva, size}, bytes.subspan(section->PointerToRawData, raw_size)};
            const auto access = section->Characteristics & (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE);
            const auto name = std::string_view(reinterpret_cast<const char*>(section->Name), sizeof(section->Name));
            if (name == std::string_view(".text\0\0\0", 8) && access == (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE)) text = value;
            if (name == std::string_view(".rdata\0\0", 8) && access == IMAGE_SCN_MEM_READ) rdata = value;
            if (name == std::string_view(".data\0\0\0", 8) && access == (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE)) data = value;
        }
        return !text.bytes.empty() && !rdata.bytes.empty() && data.region.size != 0;
    }

    std::uintptr_t rip_target(std::uintptr_t displacement) const {
        if (const auto relative = read<std::int32_t>(text.at(displacement), 0)) {
            const auto target = static_cast<std::int64_t>(displacement + sizeof(*relative)) + *relative;
            if (target > 0 && target < headers.OptionalHeader.SizeOfImage) return static_cast<std::uintptr_t>(target);
        }
        return 0;
    }

    bool name_at(std::uintptr_t rva, std::wstring_view name) const {
        const auto bytes = rdata.at(rva);
        const auto size = (name.size() + 1) * sizeof(wchar_t);
        return bytes.size() >= size && std::memcmp(bytes.data(), name.data(), size - sizeof(wchar_t)) == 0 &&
               bytes[size - 2] == 0 && bytes[size - 1] == 0;
    }

    bool writable(std::uintptr_t rva, std::size_t bytes) const {
        return data.region.contains(rva, bytes) && rva % bytes == 0;
    }
};

struct Pattern {
    std::array<unsigned char, 96> bytes{};
    std::array<bool, 96> fixed{};
    std::size_t size{}, anchor_start{}, anchor_size{};

    constexpr explicit Pattern(std::string_view hex) {
        auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        std::size_t run = 0;
        for (std::size_t i = 0; i < hex.size(); i += 3, ++size) {
            if (hex[i] == '?') {
                run = 0;
                continue;
            }
            fixed[size] = true;
            bytes[size] = static_cast<unsigned char>(16 * digit(hex[i]) + digit(hex[i + 1]));
            if (++run > anchor_size) {
                anchor_start = size + 1 - run;
                anchor_size = run;
            }
        }
    }

    bool matches(Bytes code) const {
        if (code.size() < size) return false;
        for (std::size_t i = 0; i < size; ++i) {
            if (fixed[i] && code[i] != bytes[i]) return false;
        }
        return true;
    }
};

template <class Accept>
std::uintptr_t unique_match(const Section& section, Bytes anchor, std::size_t anchor_offset, Accept accept) {
    const auto* begin = section.bytes.data();
    const auto* end = begin + section.bytes.size();
    const std::boyer_moore_horspool_searcher search(anchor.begin(), anchor.end());
    std::uintptr_t result = 0;
    for (const auto* cursor = begin; (cursor = std::search(cursor, end, search)) != end; ++cursor) {
        const auto offset = static_cast<std::size_t>(cursor - begin);
        if (offset < anchor_offset) continue;
        const auto candidate = section.region.rva + offset - anchor_offset;
        if (!accept(candidate)) continue;
        if (result) return 0;
        result = candidate;
    }
    return result;
}

template <class Accept>
std::uintptr_t locate_code(const Image& image, const Pattern& pattern, std::uintptr_t known, Accept accept) {
    auto matches = [&](std::uintptr_t rva) { return pattern.matches(image.text.at(rva)) && accept(rva); };
    if (known) return matches(known) ? known : 0;
    const Bytes anchor(pattern.bytes.data() + pattern.anchor_start, pattern.anchor_size);
    return unique_match(image.text, anchor, pattern.anchor_start, matches);
}

// The instruction shapes preserve the UE calling conventions and vtable slots used by the mod.
// RIP-relative references can move when the game is linked again.
struct Site {
    const char* name;
    std::uintptr_t Hooks::* location;
    std::uintptr_t known_rva;
    std::size_t add;
    Pattern pattern;
};

constexpr Site stereo_sites[]{
    {"stereo pass method", &Hooks::view_pass, 0x0468b860, 0, Pattern{
         "84 d2 75 03 33 c0 c3 83 3d ?? ?? ?? ?? 01 76 06 b8 01 00 00 "
         "00 c3 41 83 e0 01 41 8d 40 01 c3"}},
    {"view rectangle method", &Hooks::view_rect, 0x0467ac50, 0, Pattern{
         "48 89 5c 24 08 48 8b 5c 24 28 44 8b da 4c 8b 54 24 30 d1 2b "
         "8b 41 1c 99 2b c2 33 d2 d1 f8 8b c8 41 8b 02 f7 f1"}},
    {"view offset method", &Hooks::view_offset, 0x0467c720, 0, Pattern{
         "48 8b c4 48 89 68 10 48 89 70 18 57 48 83 ec 70 0f 29 70 e8 "
         "49 8b f0 48 89 58 08 0f 28 f3 8b fa 48 8b e9 e8 ?? ?? ?? ?? "
         "48 8b d8 48 83 b8 10 01 00 00 00"}},
    {"projection method", &Hooks::projection, 0x0468b470, 0, Pattern{
         "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 41 10 48 8b fa f3 0f "
         "59 05 ?? ?? ?? ?? 48 8b d9 e8 ?? ?? ?? ?? f3 0f 10 0d ?? ?? "
         "?? ?? 33 c9 66 0f 6e 53 14"}},
    {"separate stereo target method", &Hooks::separate_render_target, 0x046a8950, 0, Pattern{
         "48 83 ec 28 48 83 c1 f8 80 79 20 00 74 11 48 8b 01 ff 50 08 84 c0 74 07 b0 01 "
         "48 83 c4 28 c3 32 c0 48 83 c4 28 c3"}},
    {"stereo target sizing method", &Hooks::stereo_target_size, 0x0467c710, 0, Pattern{
         "8b 41 0c 41 89 00 8b 41 10 41 89 01 c3 cc cc cc 48 8b c4 48 89 68 10 48 89"}},
    {"stereo texture allocation method", &Hooks::allocate_stereo_textures, 0x0467ade0, 0, Pattern{
         "48 89 5c 24 08 48 89 74 24 10 48 89 7c 24 18 4c 89 74 24 20 55 48 8d 6c 24 "
         "a0 48 81 ec ?? ?? ?? ?? 48 8b 05 ?? ?? ?? ?? 48 33 c4 48 89 45 50"}},
    {"scene viewport texture method", &Hooks::scene_texture, 0x0459e820, 0, Pattern{
         "40 53 48 83 ec 20 48 8b d9 e8 ?? ?? ?? ?? 84 c0 48 8d 83 d8 02 00 00 "
         "75 04 48 8d 43 08 48 83 c4 20 5b c3"}},
    {"player rectangle call", &Hooks::player_rect_return, 0x041c59b5, 16, Pattern{
         "48 8b 88 80 0f 00 00 41 8b d6 48 8b 01 ff 50 40 0f b6 54 24 "
         "30 83 3d ?? ?? ?? ?? 00 49 8b 47 30"}},
    {"player pose call", &Hooks::player_pose_return, 0x041c5b57, 79, Pattern{
         "48 8b 05 ?? ?? ?? ?? 49 8b cf 48 8b b8 80 0f 00 00 48 8b 07 "
         "48 8b 58 58 49 8b 07 ff 90 98 01 00 00 41 b0 01 33 d2 48 8b "
         "c8 e8 ?? ?? ?? ?? 8b 54 24 48 48 8d 4d 88 48 89 4c 24 20 4c "
         "8d 85 38 03 00 00 48 8b cf f3 0f 10 98 28 03 00 00 ff d3 4d "
         "85 f6"}},
    {"player projection call", &Hooks::player_projection_return, 0x041c5f2f, 30, Pattern{
         "48 8b 05 ?? ?? ?? ?? 48 8d 95 20 02 00 00 45 8b c6 48 8b 88 "
         "80 0f 00 00 48 8b 01 ff 50 60 8b 4c 24 4c 8b 54 24 50 89 4c "
         "24 38 0f 10 00"}},
    {"culling pose call", &Hooks::culling_pose_return, 0x044f8a72, 61, Pattern{
         "ba ff ff ff ff 0f 10 83 f8 0b 00 00 f2 0f 11 4c 24 60 f2 0f "
         "10 8b 08 0c 00 00 0f 11 44 24 30 f2 0f 11 4c 24 40 48 8b 01 "
         "44 0f 29 8c 24 70 05 00 00 44 0f 29 94 24 60 05 00 00 ff 50 "
         "58 f2 0f 10 4c 24 38"}},
    {"culling projection call", &Hooks::culling_projection_return, 0x044f8d01, 33, Pattern{
         "48 8b 05 ?? ?? ?? ?? 48 8d 95 20 02 00 00 41 b8 ff ff ff ff "
         "48 8b 88 80 0f 00 00 48 8b 01 ff 50 60 4c 8b c0 48 8d 95 a0 "
         "03 00 00 48 8d 8d a0 01 00 00"}},
    {"pre-Slate stereo output call", &Hooks::slate_backbuffer_return, 0x035301bb, 29, Pattern{
         "48 8b 0d ?? ?? ?? ?? 48 8d 54 24 70 4c 8b 45 08 48 8b 01 4d "
         "8b 40 10 ff 90 c8 02 00 00 48 8b 74 24 70 48 89 b5 a8 00 00 "
         "00 48 85 f6"}},
    {"Slate render target selection", &Hooks::slate_use_stereo_target, 0x035302f3, 2, Pattern{
         "32 c0 84 c0 88 44 24 38 48 8b fe 49 8b cd 48 0f 45 fb 48 8b d7 48 89 bd"}},
    {"D3D11 viewport backbuffer method", &Hooks::viewport_backbuffer, 0x03252db0, 0, Pattern{
         "49 8b 40 70 48 89 02 48 85 c0 74 04 f0 ff 40 08 48 8b c2 c3"}},
};

// FD3D11Viewport passes its swapchain, sync interval, and flags to IDXGISwapChain::Present.
constexpr Pattern d3d11_present_call{
    "48 8b 4b 68 44 8b c7 8b 55 97 48 8b 01 ff 50 40 80 7d bb 00 8b f8 74 ?? "
    "48 8d 4d a7 ff 15 ?? ?? ?? ??"};

constexpr Pattern lag_registration{
    "48 8d 15 ?? ?? ?? ?? ff 50 18 48 8b d0 48 8d 0d ?? ?? ?? ?? "
    "e8 ?? ?? ?? ?? 48 8b 0d ?? ?? ?? ?? 48 8d 05 ?? ?? ?? ?? 48 "
    "89 05 ?? ?? ?? ?? 48 8b 01 ff 50 68 48 8d 0d ?? ?? ?? ?? 48 "
    "89 05 ?? ?? ?? ??"};

constexpr Pattern integer_registration{
    "48 8d 15 ?? ?? ?? ?? 45 33 c0 48 89 7c 24 30 c7 44 24 20 ?? "
    "?? ?? ?? ff 50 18 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? "
    "48 89 0d ?? ?? ?? ?? 48 8b 08 48 8b 51 18 48 8b c8 ff d2 0f "
    "ba e0 09"};

constexpr Pattern pair_pointer{
    "48 8b 0d ?? ?? ?? ?? 48 8d 05 ?? ?? ?? ?? 48 89 05 ?? ?? ?? "
    "?? 48 8b 01 ff 50 68 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? "
    "??"};

constexpr Pattern float_pair_pointer{
    "48 8b 0d ?? ?? ?? ?? 48 8d 05 ?? ?? ?? ?? 48 89 05 ?? ?? ?? "
    "?? 48 8b 01 ff 50 70 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? "
    "??"};

constexpr Pattern translucency_scale_registration{
    "48 8d 15 ?? ?? ?? ?? 48 89 5c 24 40 48 89 7c 24 30 c7 44 24 20 "
    "40 00 00 00 ff 50 10 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? "
    "48 89 0d ?? ?? ?? ?? 48 8b 08 48 8b 51 18 48 8b c8 ff d2 0f ba e0 09"};

constexpr Pattern water_shadow_registration{
    "48 8d 15 ?? ?? ?? ?? 41 b8 01 00 00 00 48 89 7c 24 30 c7 44 24 20 "
    "60 00 00 00 ff 50 18 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? "
    "48 89 0d ?? ?? ?? ?? 48 8b 08 48 8b 51 18 48 8b c8 ff d2 0f ba e0 09"};

constexpr Pattern translucency_upsample_reference{
    "4c 8d 05 ?? ?? ?? ?? 48 8d 15 ?? ?? ?? ?? 48 89 7c 24 30 c7 "
    "44 24 20 40 00 00 00 ff 50 38"};

constexpr Pattern float_reference{
    "4c 8d 05 ?? ?? ?? ?? c7 44 24 20 20 00 00 00 48 8d 15 ?? ?? "
    "?? ?? ff 50 30 48 8b d0 48 8d 0d ?? ?? ?? ?? e8 ?? ?? ?? ??"};

constexpr Pattern integer_reference{
    "4c 8d 05 ?? ?? ?? ?? 48 8d 15 ?? ?? ?? ?? 48 89 7c 24 30 c7 "
    "44 24 20 20 00 00 00 ff 50 38"};

constexpr Pattern bool_reference{
    "4c 8d 05 ?? ?? ?? ?? 48 8d 15 ?? ?? ?? ?? 48 89 7c 24 30 c7 "
    "44 24 20 20 00 00 00 ff 50 40"};

constexpr Pattern ao_history_reference{
    "4c 8d 05 ?? ?? ?? ?? c7 44 24 20 20 00 00 00 48 8d 15 ?? ?? ?? ?? ff 50 38"};

constexpr Pattern shadow_transition_registration{
    "f3 0f 10 15 ?? ?? ?? ?? 48 8d 15 ?? ?? ?? ?? c7 44 24 20 60 00 00 00 ff 50 10 "
    "48 8b d0 48 8d 0d ?? ?? ?? ?? e8 ?? ?? ?? ?? 48 8b 0d ?? ?? ?? ?? "
    "48 8d 05 ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? 48 8b 01 ff 50 70 "
    "48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ??"};

std::uintptr_t shadow_transition_value(const Image& image, bool original) {
    // The registration saves the float accessor's game and render thread value pair.
    constexpr std::size_t name_displacement = 0x0b;
    constexpr std::size_t value_displacement = 0x4e;
    const auto registration = locate_code(image, shadow_transition_registration, original ? 0x00cd74f6 : 0,
                                          [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + name_displacement), L"r.Shadow.CSM.TransitionScale") &&
               image.writable(image.rip_target(rva + value_displacement), sizeof(void*));
    });
    return registration ? image.rip_target(registration + value_displacement) : 0;
}

std::uintptr_t stereo_vtable(const Image& image, const Hooks& hooks, bool original) {
    constexpr std::size_t rect_offset = view_rect_slot * sizeof(std::uintptr_t);
    constexpr Pattern target_manager{"33 d2 48 8d 41 08 48 85 c9 48 0f 44 c2 c3"};
    const auto base = image.headers.OptionalHeader.ImageBase;
    auto matches = [&](std::uintptr_t rva) {
        const auto table = image.rdata.at(rva);
        const auto manager = read<std::uintptr_t>(table, render_target_manager_slot * sizeof(std::uintptr_t));
        return rva % sizeof(std::uintptr_t) == 0 &&
            read<std::uintptr_t>(table, view_pass_slot * sizeof(std::uintptr_t)) == base + hooks.view_pass &&
            read<std::uintptr_t>(table, rect_offset) == base + hooks.view_rect &&
            read<std::uintptr_t>(table, view_offset_slot * sizeof(std::uintptr_t)) == base + hooks.view_offset &&
               read<std::uintptr_t>(table, projection_slot * sizeof(std::uintptr_t)) == base + hooks.projection &&
               manager && *manager >= base && target_manager.matches(image.text.at(*manager - base)) &&
               read<std::uintptr_t>(table, separate_render_target_slot * sizeof(std::uintptr_t)) == base + hooks.separate_render_target &&
               read<std::uintptr_t>(table, stereo_target_size_slot * sizeof(std::uintptr_t)) == base + hooks.stereo_target_size &&
               read<std::uintptr_t>(table, allocate_stereo_textures_slot * sizeof(std::uintptr_t)) == base + hooks.allocate_stereo_textures;
    };
    if (original) return matches(0x08958750) ? 0x08958750 : 0;

    const std::uintptr_t rect = base + hooks.view_rect;
    const Bytes anchor(reinterpret_cast<const unsigned char*>(&rect), sizeof(rect));
    return unique_match(image.rdata, anchor, rect_offset, matches);
}

std::uintptr_t frame_lag_value(const Image& image, bool original) {
    const auto rva = locate_code(image, lag_registration, original ? 0x00e8a894 : 0, [&](std::uintptr_t candidate) {
        return image.name_at(image.rip_target(candidate + 3), L"r.OneFrameThreadLag") &&
               image.writable(image.rip_target(candidate + 0x3e), sizeof(void*));
    });
    return rva ? image.rip_target(rva + 0x3e) : 0;
}

std::uintptr_t registered_value(const Image& image, std::wstring_view name, std::uintptr_t known,
                                const Pattern& registration_pattern, std::size_t object_displacement,
                                const Pattern& accessor_pattern) {
    const auto registration = locate_code(image, registration_pattern, known, [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + 3), name);
    });
    if (!registration) return 0;

    // Follow this registration's console object into the accessor call that stores its value pair.
    const auto object = image.rip_target(registration + object_displacement);
    if (!image.writable(object, sizeof(void*))) return 0;
    const auto code = image.text.at(registration);
    const Section nearby{{static_cast<std::uint32_t>(registration), 0}, code.first(std::min<std::size_t>(code.size(), 0x110))};
    const Bytes anchor(accessor_pattern.bytes.data() + accessor_pattern.anchor_start, accessor_pattern.anchor_size);
    const auto accessor = unique_match(nearby, anchor, accessor_pattern.anchor_start, [&](std::uintptr_t rva) {
        return accessor_pattern.matches(nearby.at(rva)) && image.rip_target(rva + 3) == object &&
               image.writable(image.rip_target(rva + 0x25), sizeof(void*));
    });
    return accessor ? image.rip_target(accessor + 0x25) : 0;
}

std::uintptr_t integer_value(const Image& image, std::wstring_view name, std::uintptr_t known) {
    return registered_value(image, name, known, integer_registration, 0x24, pair_pointer);
}

std::uintptr_t reference_value(const Image& image, const Pattern& pattern, std::size_t name_displacement,
                               std::wstring_view name, std::uintptr_t known, std::size_t size = sizeof(LONG)) {
    const auto registration = locate_code(image, pattern, known, [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + name_displacement), name) &&
               image.writable(image.rip_target(rva + 3), size);
    });
    return registration ? image.rip_target(registration + 3) : 0;
}

} // namespace

bool running_under_wine() {
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}

Build resolve(const std::filesystem::path& path) {
    Build result;
    result.failure = "Could not read the Motor Town 64-bit executable and its code sections";
    if (_wcsicmp(path.filename().c_str(), executable) != 0) return result;
    const FileImage file(path);
    Image image;
    if (!image.parse(file.bytes)) return result;

    result.stamp = image.headers.FileHeader.TimeDateStamp;
    result.image_size = image.headers.OptionalHeader.SizeOfImage;
    const bool original = result.stamp == 0x80c3b4db && result.image_size == 0x0b047000;
    result.original_build = original;
    auto& hooks = result.hooks;
    hooks.code = image.text.region;
    hooks.read_only = image.rdata.region;
    for (const auto& site : stereo_sites) {
        const auto rva = locate_code(image, site.pattern, original ? site.known_rva : 0, [](auto) { return true; });
        if (!rva) {
            result.failure = site.name;
            return result;
        }
        hooks.*site.location = rva + site.add;
    }
    hooks.stereo_vtable = stereo_vtable(image, hooks, original);
    if (!hooks.stereo_vtable) {
        result.failure = "stereo device vtable and method slots";
        return result;
    }
    // Both projection sites and the player pose site load the same Unreal engine singleton.
    const auto engine = image.rip_target(hooks.player_projection_return - 30 + 3);
    if (!image.writable(engine, sizeof(void*)) || image.rip_target(hooks.player_pose_return - 79 + 3) != engine ||
        image.rip_target(hooks.culling_projection_return - 33 + 3) != engine) {
        result.failure = "shared engine reference at the stereo call sites";
        return result;
    }
    hooks.dynamic_rhi = image.rip_target(hooks.slate_backbuffer_return - 26);
    hooks.frame_lag_value = frame_lag_value(image, original);
    hooks.instanced_stereo_value = integer_value(image, L"vr.InstancedStereo", original ? 0x00da282b : 0);
    if (!image.writable(hooks.dynamic_rhi, sizeof(void*)) || !hooks.frame_lag_value || !hooks.instanced_stereo_value) {
        result.failure = !hooks.frame_lag_value ? "r.OneFrameThreadLag registration" :
            !hooks.instanced_stereo_value ? "vr.InstancedStereo registration" : "pre-Slate D3D11 RHI reference";
        return result;
    }

    if (!running_under_wine()) {
        constexpr std::size_t argument_setup = 4;
        const auto call = locate_code(image, d3d11_present_call, original ? 0x0324c724 : 0, [](auto rva) {
            return (rva + argument_setup) % sizeof(LONG64) == 0;
        });
        if (!call) {
            result.failure = "native D3D11 Present call";
            return result;
        }
        hooks.d3d11_present = call + argument_setup;
    }

    hooks.instance_occlusion_value = integer_value(image, L"r.InstanceCulling.OcclusionCull", original ? 0x00d4decb : 0);
    hooks.hzb_occlusion_storage = reference_value(image, integer_reference, 10, L"r.HZBOcclusion", original ? 0x00da7d5b : 0);
    hooks.octree_culling_storage = reference_value(image, bool_reference, 10, L"r.Visibility.FrustumCull.UseOctree",
                                                   original ? 0x00da73eb : 0, sizeof(char));
    hooks.ao_use_history_storage = reference_value(image, ao_history_reference, 18, L"r.AOUseHistory",
                                                    original ? 0x00d34176 : 0);
    hooks.ao_history_weight_storage = reference_value(image, float_reference, 18, L"r.AOHistoryWeight", original ? 0x00d34096 : 0);
    hooks.ao_history_distance_storage = reference_value(image, float_reference, 18, L"r.AOHistoryDistanceThreshold",
                                                         original ? 0x00d33fb6 : 0);
    hooks.shadow_transition_value = shadow_transition_value(image, original);
    hooks.water_distance_field_shadow_value = registered_value(image, L"r.Water.SingleLayer.DistanceFieldShadow",
                                                               original ? 0x00db714b : 0, water_shadow_registration,
                                                               0x27, pair_pointer);
    hooks.translucency_scale_value = registered_value(image, L"r.SeparateTranslucencyScreenPercentage",
                                                     original ? 0x00dc09ee : 0, translucency_scale_registration,
                                                     0x26, float_pair_pointer);
    hooks.translucency_upsample_storage = reference_value(image, translucency_upsample_reference, 10,
                                                         L"r.SeparateTranslucencyUpsampleMode",
                                                         original ? 0x00dc0afb : 0);
    if (original) {
        // These tuning registrations have only been validated for the original build.
        hooks.mirror_distance_value = 0x0a56a138;
        hooks.shadow_distance_value = 0x0a184a00;
        hooks.reflection_quality_value = 0x0a370f78;
        // The game tick increments its counter, then the queued render command
        // publishes the same counter on the render thread.
        constexpr std::uintptr_t game_tick = 0x047d9378;
        constexpr std::uintptr_t copy_render_frame = 0x047dc0f0;
        constexpr Pattern advance_frame{"4c 8b 3d ?? ?? ?? ?? 49 ff c7 4c 89 3d ?? ?? ?? ??"};
        constexpr Pattern publish_render_frame{"48 8b 01 48 89 05 ?? ?? ?? ?? c3"};
        if (advance_frame.matches(image.text.at(game_tick)) &&
            publish_render_frame.matches(image.text.at(copy_render_frame))) {
            const auto game_counter = image.rip_target(game_tick + 3);
            const auto render_counter = image.rip_target(copy_render_frame + 6);
            if (game_counter == image.rip_target(game_tick + 13) && game_counter != render_counter &&
                image.writable(game_counter, sizeof(std::uint64_t)) &&
                image.writable(render_counter, sizeof(std::uint64_t))) {
                hooks.game_frame_counter = game_counter;
                hooks.render_frame_counter = render_counter;
            }
        }
    }
    result.failure = nullptr;
    return result;
}

} // namespace game
