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

    Section range(std::uintptr_t rva, std::size_t size) const {
        const auto start = at(rva);
        const auto available = static_cast<std::uint32_t>(std::min(start.size(), size));
        return {{static_cast<std::uint32_t>(rva), available}, start.first(available)};
    }

    template <class T>
    T value(std::uintptr_t rva) const {
        return read<T>(at(rva), 0).value_or(0);
    }
};

struct Image {
    IMAGE_NT_HEADERS64 headers{};
    Section text, rdata, data, pdata;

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
            if (name == std::string_view(".pdata\0\0", 8) && access == IMAGE_SCN_MEM_READ) pdata = value;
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

    std::uintptr_t method(std::uintptr_t table, std::size_t slot) const {
        if (!table || slot > 512) return 0;
        const auto entry = rdata.value<std::uintptr_t>(table + slot * sizeof(void*));
        const auto rva = entry - headers.OptionalHeader.ImageBase;
        return text.region.contains(rva, 1) ? rva : 0;
    }

    std::uintptr_t function_start(std::uintptr_t rva) const {
        struct RuntimeFunction { std::uint32_t begin, end, unwind; };
        std::size_t first = 0, last = pdata.bytes.size() / sizeof(RuntimeFunction);
        while (first < last) {
            const auto middle = first + (last - first) / 2;
            auto function = *read<RuntimeFunction>(pdata.bytes, middle * sizeof(RuntimeFunction));
            if (rva < function.begin) {
                last = middle;
            } else if (rva >= function.end) {
                first = middle + 1;
            } else {
                // MSVC splits some functions into chained unwind entries.
                for (unsigned depth = 0; depth < 16; ++depth) {
                    if (function.end <= function.begin ||
                        !text.region.contains(function.begin, function.end - function.begin)) return 0;
                    const auto unwind = rdata.at(function.unwind);
                    if (unwind.size() < 4) return 0;
                    constexpr unsigned chained_info = 0x20;
                    if (!(unwind[0] & chained_info)) return function.begin;
                    const auto entry = read<RuntimeFunction>(unwind, 4 + ((unwind[2] + 1) & ~1U) * 2);
                    if (!entry) return 0;
                    function = *entry;
                }
                return 0;
            }
        }
        return 0;
    }
};

struct Pattern {
    std::array<unsigned char, 96> bytes{};
    std::array<bool, 96> fixed{};
    std::size_t size{}, anchor_start{}, anchor_size{};

    consteval explicit Pattern(std::string_view hex) {
        auto digit = [](char c) {
            if ('0' <= c && c <= '9') return c - '0';
            if ('a' <= c && c <= 'f') return c - 'a' + 10;
            throw "Invalid hexadecimal byte in executable pattern";
        };
        std::size_t run = 0;
        for (std::size_t i = 0; i < hex.size(); i += 3, ++size) {
            if (size == bytes.size() || i + 1 >= hex.size() || (i + 2 < hex.size() && hex[i + 2] != ' '))
                throw "Invalid executable pattern length or separator";
            if (hex[i] == '?' && hex[i + 1] == '?') {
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
        if (!anchor_size) throw "Executable pattern needs at least one fixed byte";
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
    if (section.bytes.size() < anchor.size()) return 0;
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
std::uintptr_t find_code(const Section& section, const Pattern& pattern, Accept accept) {
    auto matches = [&](std::uintptr_t rva) { return pattern.matches(section.at(rva)) && accept(rva); };
    const Bytes anchor(pattern.bytes.data() + pattern.anchor_start, pattern.anchor_size);
    return unique_match(section, anchor, pattern.anchor_start, matches);
}

std::uintptr_t find_code(const Section& section, const Pattern& pattern) {
    return find_code(section, pattern, [](auto) { return true; });
}

template <class Accept>
std::uintptr_t find_vtable(const Image& image, std::uintptr_t method, std::size_t slot, Accept accept) {
    if (!method || slot > 512) return 0;
    const std::uintptr_t entry = image.headers.OptionalHeader.ImageBase + method;
    const Bytes anchor(reinterpret_cast<const unsigned char*>(&entry), sizeof(entry));
    return unique_match(image.rdata, anchor, slot * sizeof(void*), [&](std::uintptr_t table) {
        return table % alignof(void*) == 0 && accept(table);
    });
}

// The instruction shapes preserve the UE calling conventions and vtable slots used by the mod.
// RIP-relative references can move when the game is linked again.
struct Site {
    const char* name;
    std::uintptr_t Hooks::* location;
    std::size_t add;
    Pattern pattern;
};

constexpr Site stereo_sites[]{
    {"stereo pass method", &Hooks::view_pass, 0, Pattern{
         "84 d2 75 03 33 c0 c3 83 3d ?? ?? ?? ?? 01 76 06 b8 01 00 00 "
         "00 c3 41 83 e0 01 41 8d 40 01 c3"}},
    {"view rectangle method", &Hooks::view_rect, 0, Pattern{
         "48 89 5c 24 08 48 8b 5c 24 28 44 8b da 4c 8b 54 24 30 d1 2b "
         "8b 41 1c 99 2b c2 33 d2 d1 f8 8b c8 41 8b 02 f7 f1"}},
    {"view offset method", &Hooks::view_offset, 0, Pattern{
         "48 8b c4 48 89 68 10 48 89 70 18 57 48 83 ec 70 0f 29 70 e8 "
         "49 8b f0 48 89 58 08 0f 28 f3 8b fa 48 8b e9 e8 ?? ?? ?? ?? "
         "48 8b d8 48 83 b8 10 01 00 00 00"}},
    {"projection method", &Hooks::projection, 0, Pattern{
         "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 41 10 48 8b fa f3 0f "
         "59 05 ?? ?? ?? ?? 48 8b d9 e8 ?? ?? ?? ?? f3 0f 10 0d ?? ?? "
         "?? ?? 33 c9 66 0f 6e 53 14"}},
    {"separate stereo target method", &Hooks::separate_render_target, 0, Pattern{
         "48 83 ec 28 48 83 c1 f8 80 79 20 00 74 11 48 8b 01 ff 50 08 84 c0 74 07 b0 01 "
         "48 83 c4 28 c3 32 c0 48 83 c4 28 c3"}},
    {"stereo target sizing method", &Hooks::stereo_target_size, 0, Pattern{
         "8b 41 0c 41 89 00 8b 41 10 41 89 01 c3 cc cc cc 48 8b c4 48 89 68 10 48 89"}},
    {"stereo texture allocation method", &Hooks::allocate_stereo_textures, 0, Pattern{
         "48 89 5c 24 08 48 89 74 24 10 48 89 7c 24 18 4c 89 74 24 20 55 48 8d 6c 24 "
         "a0 48 81 ec ?? ?? ?? ?? 48 8b 05 ?? ?? ?? ?? 48 33 c4 48 89 45 50"}},
    {"scene viewport texture method", &Hooks::scene_texture, 0, Pattern{
         "40 53 48 83 ec 20 48 8b d9 e8 ?? ?? ?? ?? 84 c0 48 8d 83 d8 02 00 00 "
         "75 04 48 8d 43 08 48 83 c4 20 5b c3"}},
    {"player rectangle call", &Hooks::player_rect_return, 16, Pattern{
         "48 8b 88 80 0f 00 00 41 8b d6 48 8b 01 ff 50 40 0f b6 54 24 "
         "30 83 3d ?? ?? ?? ?? 00 49 8b 47 30"}},
    {"player pose call", &Hooks::player_pose_return, 79, Pattern{
         "48 8b 05 ?? ?? ?? ?? 49 8b cf 48 8b b8 80 0f 00 00 48 8b 07 "
         "48 8b 58 58 49 8b 07 ff 90 98 01 00 00 41 b0 01 33 d2 48 8b "
         "c8 e8 ?? ?? ?? ?? 8b 54 24 48 48 8d 4d 88 48 89 4c 24 20 4c "
         "8d 85 38 03 00 00 48 8b cf f3 0f 10 98 28 03 00 00 ff d3 4d "
         "85 f6"}},
    {"player projection call", &Hooks::player_projection_return, 30, Pattern{
         "48 8b 05 ?? ?? ?? ?? 48 8d 95 20 02 00 00 45 8b c6 48 8b 88 "
         "80 0f 00 00 48 8b 01 ff 50 60 8b 4c 24 4c 8b 54 24 50 89 4c "
         "24 38 0f 10 00"}},
    {"culling pose call", &Hooks::culling_pose_return, 61, Pattern{
         "ba ff ff ff ff 0f 10 83 f8 0b 00 00 f2 0f 11 4c 24 60 f2 0f "
         "10 8b 08 0c 00 00 0f 11 44 24 30 f2 0f 11 4c 24 40 48 8b 01 "
         "44 0f 29 8c 24 70 05 00 00 44 0f 29 94 24 60 05 00 00 ff 50 "
         "58 f2 0f 10 4c 24 38"}},
    {"culling projection call", &Hooks::culling_projection_return, 33, Pattern{
         "48 8b 05 ?? ?? ?? ?? 48 8d 95 20 02 00 00 41 b8 ff ff ff ff "
         "48 8b 88 80 0f 00 00 48 8b 01 ff 50 60 4c 8b c0 48 8d 95 a0 "
         "03 00 00 48 8d 8d a0 01 00 00"}},
    {"pre-Slate stereo output call", &Hooks::slate_backbuffer_return, 29, Pattern{
         "48 8b 0d ?? ?? ?? ?? 48 8d 54 24 70 4c 8b 45 08 48 8b 01 4d "
         "8b 40 10 ff 90 c8 02 00 00 48 8b 74 24 70 48 89 b5 a8 00 00 "
         "00 48 85 f6"}},
    {"Slate render target selection", &Hooks::slate_use_stereo_target, 2, Pattern{
         "32 c0 84 c0 88 44 24 38 48 8b fe 49 8b cd 48 0f 45 fb 48 8b d7 48 89 bd"}},
    {"D3D11 viewport backbuffer method", &Hooks::viewport_backbuffer, 0, Pattern{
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

constexpr Pattern mirror_distance_registration{
    "48 8d 15 ?? ?? ?? ?? 48 89 5c 24 40 48 89 7c 24 30 c7 44 24 20 "
    "?? ?? ?? ?? ff 50 10 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? "
    "48 89 0d ?? ?? ?? ?? 48 8b 08 48 8b 51 18 48 8b c8 ff d2 0f ba e0 09"};

constexpr Pattern reflection_quality_registration{
    "48 8d 15 ?? ?? ?? ?? 41 b8 ?? ?? ?? ?? 48 89 7c 24 30 c7 44 24 20 "
    "?? ?? ?? ?? ff 50 18 48 8d 0d ?? ?? ?? ?? 48 89 05 ?? ?? ?? ?? "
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

std::uintptr_t scalability_float_pair(const Image& image, std::wstring_view name) {
    // The registration saves the float accessor's game and render thread value pair.
    constexpr std::size_t name_displacement = 0x0b;
    constexpr std::size_t value_displacement = 0x4e;
    const auto registration = find_code(image.text, shadow_transition_registration,
                                          [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + name_displacement), name) &&
               image.writable(image.rip_target(rva + value_displacement), sizeof(void*));
    });
    return registration ? image.rip_target(registration + value_displacement) : 0;
}

std::uintptr_t stereo_vtable(const Image& image, const Hooks& hooks) {
    constexpr Pattern target_manager{"33 d2 48 8d 41 08 48 85 c9 48 0f 44 c2 c3"};
    return find_vtable(image, hooks.view_rect, view_rect_slot, [&](std::uintptr_t table) {
        return image.method(table, view_pass_slot) == hooks.view_pass &&
               image.method(table, view_offset_slot) == hooks.view_offset &&
               image.method(table, projection_slot) == hooks.projection &&
               target_manager.matches(image.text.at(image.method(table, render_target_manager_slot))) &&
               image.method(table, separate_render_target_slot) == hooks.separate_render_target &&
               image.method(table, stereo_target_size_slot) == hooks.stereo_target_size &&
               image.method(table, allocate_stereo_textures_slot) == hooks.allocate_stereo_textures;
    });
}

std::uintptr_t frame_lag_value(const Image& image) {
    const auto rva = find_code(image.text, lag_registration, [&](std::uintptr_t candidate) {
        return image.name_at(image.rip_target(candidate + 3), L"r.OneFrameThreadLag") &&
               image.writable(image.rip_target(candidate + 0x3e), sizeof(void*));
    });
    return rva ? image.rip_target(rva + 0x3e) : 0;
}

std::uintptr_t registered_value(const Image& image, std::wstring_view name,
                                const Pattern& registration_pattern, std::size_t object_displacement,
                                const Pattern& accessor_pattern) {
    const auto registration = find_code(image.text, registration_pattern, [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + 3), name);
    });
    if (!registration) return 0;

    // Follow this registration's console object into the accessor call that stores its value pair.
    const auto object = image.rip_target(registration + object_displacement);
    if (!image.writable(object, sizeof(void*))) return 0;
    const auto nearby = image.text.range(registration, 0x110);
    const auto accessor = find_code(nearby, accessor_pattern, [&](std::uintptr_t rva) {
        return image.rip_target(rva + 3) == object &&
               image.writable(image.rip_target(rva + 0x25), sizeof(void*));
    });
    return accessor ? image.rip_target(accessor + 0x25) : 0;
}

std::uintptr_t integer_value(const Image& image, std::wstring_view name) {
    return registered_value(image, name, integer_registration, 0x24, pair_pointer);
}

std::uintptr_t reference_value(const Image& image, const Pattern& pattern, std::size_t name_displacement,
                               std::wstring_view name, std::size_t size = sizeof(LONG)) {
    const auto registration = find_code(image.text, pattern, [&](std::uintptr_t rva) {
        return image.name_at(image.rip_target(rva + name_displacement), name) &&
               image.writable(image.rip_target(rva + 3), size);
    });
    return registration ? image.rip_target(registration + 3) : 0;
}

void resolve_frame_counters(const Image& image, Hooks& hooks) {
    constexpr Pattern increment{
        "4c 8b 3d ?? ?? ?? ?? 49 ff c7 4c 89 3d ?? ?? ?? ?? e8 ?? ?? ?? ?? 84 c0 74 ?? "
        "e8 ?? ?? ?? ?? 33 ff 4c 89 3d ?? ?? ?? ??"};
    constexpr Pattern enqueue{
        "48 8d 05 ?? ?? ?? ?? 4c 89 7d ?? 48 89 45 ?? 48 8d 15 ?? ?? ?? ?? 48 8d 45 ?? "
        "33 ff 48 8d 0d ?? ?? ?? ?? 48 89 44 24 ?? 48 89 7d ?? e8 ?? ?? ?? ??"};
    constexpr Pattern publish{"48 8b 01 48 89 05 ?? ?? ?? ?? c3"};
    const auto tick = find_code(image.text, increment, [&](std::uintptr_t rva) {
        const auto counter = image.rip_target(rva + 3);
        return image.writable(counter, sizeof(std::uint64_t)) && counter == image.rip_target(rva + 13);
    });
    if (!tick) return;

    // The tick captures its incremented value in the named render command.
    // Follow the command's function pointer to its write on the render thread.
    const auto command = find_code(image.text.range(tick + increment.size, 0x120), enqueue, [&](std::uintptr_t rva) {
        const auto callback = image.rip_target(rva + 3);
        return image.name_at(image.rip_target(rva + 18), L"FrameCounter") && publish.matches(image.text.at(callback));
    });
    if (!command) return;
    const auto game = image.rip_target(tick + 3);
    const auto render = image.rip_target(image.rip_target(command + 3) + 6);
    if (render != game && image.writable(render, sizeof(std::uint64_t))) {
        hooks.game_frame_counter = game;
        hooks.render_frame_counter = render;
    }
}

std::size_t method_slot(std::uint32_t displacement) {
    constexpr std::size_t bad_slot = 513;
    return displacement % sizeof(void*) == 0 ? displacement / sizeof(void*) : bad_slot;
}

bool resolve_view_family(const Image& image, SeparateEyeHooks& out, std::uintptr_t& render_families) {
    constexpr Pattern viewport_call{
        "e8 ?? ?? ?? ?? 48 8b 08 40 84 f6 74 ?? 4c 8b 49 ?? 4c 8d 85 ?? ?? ?? ?? 48 8b 5d ?? 48 8b c8 48 8b d3 41 ff d1"};
    constexpr Pattern module_name{"48 8d 15 ?? ?? ?? ?? 48 8d 4c 24 ?? e8 ?? ?? ?? ?? 48 8b 18"};
    constexpr Pattern single_family_wrapper{
        "4c 89 44 24 ?? 48 83 ec ?? c7 44 24 ?? 01 00 00 00 48 8d 44 24 ?? 48 89 44 24 ?? 4c 8d 44 24 ?? "
        "0f 28 44 24 ?? 66 0f 7f 44 24 ?? e8 ?? ?? ?? ?? 48 83 c4 ?? c3"};
    const auto call = find_code(image.text, viewport_call, [&](std::uintptr_t rva) {
        const auto getter = image.rip_target(rva + 1);
        return find_code(image.text.range(getter, 0x90), module_name, [&](std::uintptr_t ref) {
            return image.name_at(image.rip_target(ref + 3), L"Renderer");
        }) != 0;
    });
    if (!call) return false;
    out.begin_family_return = call + viewport_call.size;
    out.begin_family_slot = method_slot(image.text.value<std::uint8_t>(call + 16));
    const auto wrapper = find_code(image.text, single_family_wrapper, [&](std::uintptr_t rva) {
        return find_vtable(image, rva, out.begin_family_slot, [&](std::uintptr_t table) {
            return image.method(table, 0) != 0;
        }) != 0;
    });
    if (!wrapper) return false;
    out.renderer_table = find_vtable(image, wrapper, out.begin_family_slot, [&](std::uintptr_t table) {
        return image.method(table, 0) != 0;
    });
    out.begin_family_method = wrapper;
    render_families = image.rip_target(wrapper + single_family_wrapper.size - 9);

    // The viewport constructs the family on its stack before passing the same
    // address to the renderer. Recover the derived vtable and base constructor.
    constexpr Pattern family_construction{
        "48 8d 8d ?? ?? ?? ?? 83 ce 02 89 b0 ?? ?? ?? ?? e8 ?? ?? ?? ?? 48 8b 8d ?? ?? ?? ?? "
        "48 8d 05 ?? ?? ?? ?? 48 89 85 ?? ?? ?? ??"};
    const auto stack_family = image.text.value<std::int32_t>(call + 20);
    const auto scope_start = image.function_start(call);
    if (!scope_start || scope_start >= call) return false;
    const auto construction = find_code(image.text.range(scope_start, call - scope_start), family_construction,
                                        [&](std::uintptr_t rva) {
        return image.function_start(rva) == scope_start &&
               image.text.value<std::int32_t>(rva + 3) == stack_family &&
               image.text.value<std::int32_t>(rva + family_construction.size - 4) == stack_family;
    });
    if (!construction) return false;
    out.family_table = image.rip_target(construction + 31);
    if (!image.method(out.family_table, 0)) return false;
    const auto constructor = image.rip_target(construction + 17);
    constexpr Pattern family_fields{
        "33 f6 48 89 71 ?? 48 8b da 48 89 71 ?? 48 8b f9 48 89 71 ?? 48 89 71 ?? "
        "48 8b 02 48 89 41 ?? 48 8b 42 08 48 89 41 ?? 48 8b 42 10 48 83 c2 18 48 89 41 ??"};
    const auto fields = find_code(image.text.range(constructor, 0x100), family_fields);
    if (!fields) return false;
    const auto offset = [&](std::size_t byte) { return image.text.value<std::uint8_t>(fields + byte); };
    out.family_views = offset(5);
    out.family_target = offset(30);
    out.family_scene = offset(family_fields.size - 1);
    return out.family_views >= sizeof(void*) && offset(12) == out.family_views + sizeof(void*) &&
           out.family_target > out.family_views && out.family_scene > out.family_target;
}

bool resolve_scene_frame(const Image& image, SeparateEyeHooks& out, std::uintptr_t render_families) {
    constexpr Pattern scene_calls{
        "49 8b 07 49 8b cf ff 90 ?? ?? ?? ?? 49 63 46 08 4c 8d 34 c6 49 3b f6 74 ?? 90 "
        "49 8b 07 49 8b cf 48 8b 1e ff 90 ?? ?? ?? ?? 48 83 c6 08 89 83 ?? ?? ?? ??"};
    const auto calls = find_code(image.text.range(render_families, 0x1800), scene_calls);
    if (!calls) return false;
    const auto increment_slot = method_slot(image.text.value<std::uint32_t>(calls + 8));
    const auto read_slot = method_slot(image.text.value<std::uint32_t>(calls + 37));
    constexpr Pattern advance{
        "8b b9 ?? ?? ?? ?? 48 8b d9 ff c7 48 89 4c 24 ?? 89 b9 ?? ?? ?? ?? 89 7c 24 ?? e8 ?? ?? ?? ?? 84 c0 75 ??"};
    const auto counter_update = find_code(image.text, advance, [&](std::uintptr_t rva) {
        return image.text.value<std::uint32_t>(rva + 2) == image.text.value<std::uint32_t>(rva + 18);
    });
    if (!counter_update) return false;
    const auto increment = image.function_start(counter_update);
    if (!increment) return false;
    out.scene_frame = image.text.value<std::uint32_t>(counter_update + 2);
    constexpr Pattern get_frame{
        "40 53 48 83 ec ?? 48 8b d9 e8 ?? ?? ?? ?? 84 c0 74 ?? 8b 83 ?? ?? ?? ??"};
    out.scene_table = find_vtable(image, increment, increment_slot, [&](std::uintptr_t table) {
        const auto getter = image.method(table, read_slot);
        return get_frame.matches(image.text.at(getter)) &&
               image.text.value<std::uint32_t>(getter + get_frame.size - 4) == out.scene_frame;
    });
    return out.scene_table != 0 && out.scene_frame != 0;
}

bool resolve_player_view(const Image& image, SeparateEyeHooks& out) {
    constexpr Pattern view_constructor{
        "45 33 e4 48 8d 05 ?? ?? ?? ?? 48 89 01 4c 8d b9 ?? ?? ?? ?? 48 8b 82 ?? ?? ?? ?? "
        "48 8b ea 48 89 41 ?? 48 8b d9 48 8b 82 ?? ?? ?? ?? 48 89 41 ??"};
    const auto constructor = find_code(image.text, view_constructor);
    if (!constructor) return false;
    out.view_table = image.rip_target(constructor + 6);
    out.view_family = image.text.value<std::uint8_t>(constructor + 33);
    if (!image.method(out.view_table, 0)) return false;
    const auto scope = image.text.range(constructor, 0x1550);

    constexpr Pattern rect_copies{
        "48 8b 82 ?? ?? ?? ?? 48 89 81 ?? ?? ?? ?? 48 8b 82 ?? ?? ?? ?? 48 89 81 ?? ?? ?? ?? "
        "48 8b 82 ?? ?? ?? ?? 48 89 81 ?? ?? ?? ?? 48 8b 82 ?? ?? ?? ?? 48 89 81 ?? ?? ?? ?? "
        "c7 81 ?? ?? ?? ?? 0a 00 00 00"};
    const auto rects = find_code(scope, rect_copies);
    if (!rects) return false;
    const auto rect_offset = [&](std::size_t byte) { return image.text.value<std::uint32_t>(rects + byte); };
    out.view_constrained = rect_offset(10);
    out.view_unconstrained = rect_offset(38);
    if (rect_offset(24) != out.view_constrained + 8 || rect_offset(52) != out.view_unconstrained + 8 ||
        out.view_unconstrained != out.view_constrained + 16) return false;

    constexpr Pattern choose_primary{
        "48 8b 43 ?? 48 85 c0 0f 84 ?? ?? ?? ?? 8b 40 ?? 48 8b cb 89 83 ?? ?? ?? ?? e8 ?? ?? ?? ?? "
        "84 c0 74 ?? 8b 83 ?? ?? ?? ?? 83 e8 01 89 83 ?? ?? ?? ??"};
    constexpr Pattern is_secondary{"83 b9 ?? ?? ?? ?? 02 0f 94 c0 c3"};
    const auto primary = find_code(scope, choose_primary, [&](std::uintptr_t rva) {
        return image.text.value<std::uint8_t>(rva + 3) == out.view_family &&
               image.text.value<std::uint8_t>(rva + 15) == out.family_views + sizeof(void*) &&
               is_secondary.matches(image.text.at(image.rip_target(rva + 26)));
    });
    if (!primary) return false;
    out.view_pass = image.text.value<std::uint32_t>(image.rip_target(primary + 26) + 2);
    out.view_primary_index = image.text.value<std::uint32_t>(primary + 21);
    constexpr Pattern copy_live_pass{
        "8b 85 ?? ?? ?? ?? 89 83 ?? ?? ?? ?? 8b 85 ?? ?? ?? ?? c7 83 ?? ?? ?? ?? ff ff ff ff"};
    const auto live = find_code(scope, copy_live_pass, [&](std::uintptr_t rva) {
        return image.text.value<std::uint32_t>(rva + 8) == out.view_pass &&
               image.text.value<std::uint32_t>(rva + 20) == out.view_primary_index &&
               image.text.value<std::uint32_t>(rva + 14) == image.text.value<std::uint32_t>(rva + 2) + 4;
    });
    if (!live || out.view_primary_index != out.view_pass + 8) return false;
    const auto init_pass = image.text.value<std::uint32_t>(live + 2);
    constexpr Pattern copy_view_index{"89 83 ?? ?? ?? ?? 66 c7 83 ?? ?? ?? ?? 01 00 44 88 a3"};
    const auto index = find_code(scope, copy_view_index, [&](std::uintptr_t rva) {
        return image.text.value<std::uint32_t>(rva + 2) == out.view_pass + 4;
    });
    if (!index) return false;
    out.view_eye = image.text.value<std::uint32_t>(index + 2);
    constexpr Pattern copy_init_pass{
        "8b 86 ?? ?? ?? ?? 4c 8d b6 ?? ?? ?? ?? 89 83 ?? ?? ?? ?? 8b 86 ?? ?? ?? ?? 89 83 ?? ?? ?? ??"};
    const auto cache = find_code(scope, copy_init_pass, [&](std::uintptr_t rva) {
        return image.text.value<std::uint32_t>(rva + 2) == init_pass &&
               image.text.value<std::uint32_t>(rva + 21) == init_pass + 4 &&
               image.text.value<std::uint32_t>(rva + 27) == image.text.value<std::uint32_t>(rva + 15) + 4;
    });
    if (!cache) return false;
    out.view_init_pass = image.text.value<std::uint32_t>(cache + 15);
    return out.view_init_pass != 0;
}

bool resolve_eye_texture(const Image& image, const Hooks& hooks, SeparateEyeHooks& out) {
    constexpr Pattern create_call{
        "0f 11 45 ?? 48 8b 01 ff 90 ?? ?? ?? ?? 48 8b 44 24 ?? 48 8b 4c 24 ?? 48 89 44 24 ?? 33 c0 "
        "48 89 44 24 ?? 48 85 c9 74 ?? 41 8b c6 f0 0f c1 41 ?? 25 ff ff ff 3f 83 f8 01 75 ?? e8 ?? ?? ?? ??"};
    const auto call = find_code(image.text, create_call);
    if (!call) return false;
    out.create_texture_slot = method_slot(image.text.value<std::uint32_t>(call + 9));
    out.create_texture_return = call + 13;
    out.retire_texture_method = image.rip_target(call + create_call.size - 4);
    out.texture_reference_count = image.text.value<std::uint8_t>(call + 47);
    if (!image.text.region.contains(out.retire_texture_method, 1) || !out.texture_reference_count) return false;
    constexpr Pattern factory{
        "40 53 48 83 ec ?? 41 80 79 ?? 02 48 8b da 49 8b d1 75 ?? e8 ?? ?? ?? ??"};
    constexpr Pattern factory_result{"48 89 03 48 85 c0 74 ?? f0 ff 40 ?? 48 8b c3"};
    out.rhi_table = find_vtable(image, hooks.viewport_backbuffer, viewport_backbuffer_slot, [&](std::uintptr_t table) {
        const auto method = image.method(table, out.create_texture_slot);
        if (!factory.matches(image.text.at(method))) return false;
        const auto result = find_code(image.text.range(method, 0x85), factory_result);
        return result && image.text.value<std::uint8_t>(result + 11) == out.texture_reference_count;
    });
    if (!out.rhi_table) return false;
    out.create_texture_method = image.method(out.rhi_table, out.create_texture_slot);

    // Recover the stack-based descriptor's extent and size from its setup.
    constexpr Pattern descriptor_extent{
        "48 c1 e1 20 48 0b c8 4c 89 4d ?? 48 89 4d ?? 48 8d 05 ?? ?? ?? ?? 48 8b 0d ?? ?? ?? ??"};
    constexpr Pattern descriptor_argument{"4c 8d 4d ?? 44 89 45 ?? 89 55 ?? 48 8d 54 24 ??"};
    constexpr Pattern descriptor_tail{"48 8b 45 ?? 48 89 45 ?? 0f 11 45 ?? 48 8b 01 ff 90"};
    const auto setup = image.text.range(call - 0x100, 0x110);
    const auto extent = find_code(setup, descriptor_extent, [&](std::uintptr_t rva) {
        return image.rip_target(rva + descriptor_extent.size - 4) == hooks.dynamic_rhi;
    });
    const auto argument = find_code(setup, descriptor_argument);
    const auto tail = find_code(setup, descriptor_tail);
    if (!extent || !argument || !tail || extent >= argument || argument >= tail || tail + 8 != call) return false;
    const int start = image.text.value<std::int8_t>(argument + 3);
    const int width = image.text.value<std::int8_t>(extent + 14) - start;
    const int size = image.text.value<std::int8_t>(tail + 7) - start + static_cast<int>(sizeof(void*));
    if (width < 0 || size < width + 2 * static_cast<int>(sizeof(std::uint32_t)) || size > 128) return false;
    out.texture_width = width;
    out.texture_description_size = size;
    return true;
}

std::optional<SeparateEyeHooks> resolve_separate_eye(const Image& image, const Hooks& hooks, const char*& failure) {
    SeparateEyeHooks out;
    std::uintptr_t render_families{};
    failure = "Unreal game and render frame counters";
    if (!hooks.game_frame_counter) return {};
    failure = "viewport renderer and view family";
    if (!resolve_view_family(image, out, render_families)) return {};
    failure = "Unreal scene frame number";
    if (!resolve_scene_frame(image, out, render_families)) return {};
    failure = "player view layout and stereo pass";
    if (!resolve_player_view(image, out)) return {};
    failure = "D3D11 viewport texture allocation";
    if (!resolve_eye_texture(image, hooks, out)) return {};

    // The stand-in render target exposes this interface to Unreal. Confirm the
    // methods it delegates and the viewport slot for the texture reference.
    constexpr Pattern rdg_getter{"48 89 5c 24 ?? 57 48 83 ec ?? 48 8b 01 48 8b da ff 50 10"};
    constexpr Pattern null_uav{"48 c7 02 00 00 00 00 48 8b c2 c3"};
    constexpr Pattern shader_texture{"48 8b 01 48 ff 60 10"};
    constexpr Pattern display_size{"8b 81 ?? ?? ?? ?? 89 02 8b 81 ?? ?? ?? ?? 89 42 04 48 8b c2 c3"};
    out.viewport_table = find_vtable(image, hooks.scene_texture, scene_texture_slot, [&](std::uintptr_t table) {
        return rdg_getter.matches(image.text.at(image.method(table, 1))) &&
               null_uav.matches(image.text.at(image.method(table, 3))) &&
               shader_texture.matches(image.text.at(image.method(table, 4))) &&
               display_size.matches(image.text.at(image.method(table, 5))) &&
               image.method(table, 15) != 0;
    });
    failure = "Unreal viewport render-target interface";
    if (!out.viewport_table) return {};
    failure = nullptr;
    return out;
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
        const auto rva = find_code(image.text, site.pattern);
        if (!rva) {
            result.failure = site.name;
            return result;
        }
        hooks.*site.location = rva + site.add;
    }
    hooks.stereo_vtable = stereo_vtable(image, hooks);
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
    hooks.frame_lag_value = frame_lag_value(image);
    hooks.instanced_stereo_value = integer_value(image, L"vr.InstancedStereo");
    if (!image.writable(hooks.dynamic_rhi, sizeof(void*)) || !hooks.frame_lag_value || !hooks.instanced_stereo_value) {
        result.failure = !hooks.frame_lag_value ? "r.OneFrameThreadLag registration" :
            !hooks.instanced_stereo_value ? "vr.InstancedStereo registration" : "pre-Slate D3D11 RHI reference";
        return result;
    }

    constexpr std::size_t argument_setup = 4;
    const auto call = find_code(image.text, d3d11_present_call, [](auto rva) {
        return (rva + argument_setup) % sizeof(LONG64) == 0;
    });
    if (call) {
        hooks.d3d11_present = call + argument_setup;
    } else if (!running_under_wine()) {
        result.failure = "native D3D11 Present call";
        return result;
    }

    hooks.instance_occlusion_value = integer_value(image, L"r.InstanceCulling.OcclusionCull");
    hooks.hzb_occlusion_storage = reference_value(image, integer_reference, 10, L"r.HZBOcclusion");
    hooks.octree_culling_storage = reference_value(image, bool_reference, 10, L"r.Visibility.FrustumCull.UseOctree", sizeof(char));
    hooks.ao_use_history_storage = reference_value(image, ao_history_reference, 18, L"r.AOUseHistory");
    hooks.ao_history_weight_storage = reference_value(image, float_reference, 18, L"r.AOHistoryWeight");
    hooks.ao_history_distance_storage = reference_value(image, float_reference, 18, L"r.AOHistoryDistanceThreshold");
    hooks.shadow_transition_value = scalability_float_pair(image, L"r.Shadow.CSM.TransitionScale");
    hooks.water_distance_field_shadow_value = registered_value(image, L"r.Water.SingleLayer.DistanceFieldShadow", water_shadow_registration,
                                                               0x27, pair_pointer);
    hooks.translucency_scale_value = registered_value(image, L"r.SeparateTranslucencyScreenPercentage", translucency_scale_registration,
                                                     0x26, float_pair_pointer);
    hooks.translucency_upsample_storage = reference_value(image, translucency_upsample_reference, 10,
                                                         L"r.SeparateTranslucencyUpsampleMode");
    hooks.mirror_distance_value = registered_value(image, L"mh.mirrorDistance",
                                                   mirror_distance_registration, 0x26, float_pair_pointer);
    hooks.shadow_distance_value = scalability_float_pair(image, L"r.Shadow.DistanceScale");
    hooks.reflection_quality_value = registered_value(image, L"r.SSR.Quality",
                                                       reflection_quality_registration, 0x27, pair_pointer);
    resolve_frame_counters(image, hooks);
    hooks.separate_eye = resolve_separate_eye(image, hooks, result.separate_eye_failure);
    result.failure = nullptr;
    return result;
}

} // namespace game
