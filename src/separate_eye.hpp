#pragma once

#include "game_build.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace separate_eye {

// Motor Town Steam build 27623177. Validate the renderer and RHI entry points
// before enabling this path. These layouts are specific to its Unreal build.
inline constexpr std::uintptr_t renderer_table = 0x082c6fe8;
inline constexpr std::size_t begin_family_slot = 8;
inline constexpr std::uintptr_t begin_family_method = 0x030181e0;
inline constexpr std::uintptr_t begin_family_return = 0x040650e4;
inline constexpr std::uintptr_t d3d11_rhi_table = 0x08317d88;
inline constexpr std::size_t create_texture_slot = 0x1a0 / sizeof(void*);
inline constexpr std::uintptr_t create_texture_method = 0x032501b0;
inline constexpr std::uintptr_t create_viewport_texture_return = 0x045a2ec0;
inline constexpr std::uintptr_t retire_texture_method = 0x033ddc40;
inline constexpr std::uintptr_t viewport_table = 0x08918830;
inline constexpr std::uintptr_t family_table = 0x08266790;
inline constexpr std::uintptr_t view_table = 0x082bb570;
inline constexpr std::uintptr_t scene_table = 0x082bbe68;

template <class T>
T& field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::byte*>(object) + offset);
}

inline bool matches_object(void* object, std::uintptr_t base, std::uintptr_t table) {
    return object && field<std::uintptr_t>(object, 0) == base + table;
}

template <std::size_t N>
bool matches_code(std::uintptr_t base, const game::Hooks& hooks, std::uintptr_t rva,
                  const unsigned char (&bytes)[N]) {
    return hooks.code.contains(rva, N) &&
           std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, N) == 0;
}

inline bool verify(std::uintptr_t base, const game::Hooks& hooks) {
    constexpr unsigned char family_call[]{0x41, 0xff, 0xd1, 0xeb, 0x10};
    constexpr unsigned char family_entry[]{0x4c, 0x89, 0x44, 0x24, 0x18, 0x48, 0x83, 0xec, 0x38};
    constexpr unsigned char texture_call[]{0xff, 0x90, 0xa0, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x44, 0x24, 0x70};
    constexpr unsigned char texture_entry[]{0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x41, 0x80, 0x79, 0x32, 0x02};
    constexpr unsigned char frame_increment[]{0x8b, 0xb9, 0x30, 0x47, 0x00, 0x00, 0x48, 0x8b, 0xd9, 0xff, 0xc7,
                                              0x48, 0x89, 0x4c, 0x24, 0x38, 0x89, 0xb9, 0x30, 0x47, 0x00, 0x00};
    constexpr unsigned char view_rects[]{0x48, 0x8b, 0x82, 0x48, 0x01, 0x00, 0x00, 0x48, 0x89, 0x81, 0x48, 0x03,
                                         0x00, 0x00, 0x48, 0x8b, 0x82, 0x50, 0x01, 0x00, 0x00, 0x48, 0x89, 0x81,
                                         0x50, 0x03, 0x00, 0x00, 0x48, 0x8b, 0x82, 0x20, 0x01, 0x00, 0x00,
                                         0x48, 0x89, 0x81, 0x58, 0x03, 0x00, 0x00};
    constexpr unsigned char view_init_pass[]{0x8b, 0x86, 0xb0, 0x01, 0x00, 0x00, 0x4c, 0x8d, 0xb6, 0xf0, 0x01, 0x00,
                                             0x00, 0x89, 0x83, 0xf0, 0x01, 0x00, 0x00};
    constexpr unsigned char primary_view_index[]{0x8b, 0x40, 0x10, 0x48, 0x8b, 0xcb, 0x89, 0x83, 0xe8, 0x15, 0x00, 0x00};
    constexpr unsigned char stereo_primary_test[]{0x8b, 0x81, 0xe0, 0x15, 0x00, 0x00, 0x85, 0xc0, 0x74, 0x08,
                                                  0x83, 0xf8, 0x01, 0x74, 0x03};
    constexpr unsigned char stereo_view_index[]{0x89, 0x83, 0xe4, 0x15, 0x00, 0x00};
    return hooks.game_frame_counter && hooks.render_frame_counter &&
           hooks.read_only.contains(renderer_table, (begin_family_slot + 1) * sizeof(void*)) &&
           hooks.read_only.contains(d3d11_rhi_table, (create_texture_slot + 1) * sizeof(void*)) &&
           hooks.read_only.contains(viewport_table, 16 * sizeof(void*)) &&
           hooks.code.contains(retire_texture_method, 1) &&
           matches_code(base, hooks, begin_family_return - 3, family_call) &&
           matches_code(base, hooks, begin_family_method, family_entry) &&
           matches_code(base, hooks, create_viewport_texture_return - 6, texture_call) &&
           matches_code(base, hooks, create_texture_method, texture_entry) &&
           matches_code(base, hooks, 0x02fcef5c, frame_increment) &&
           matches_code(base, hooks, 0x044d7b1c, view_rects) &&
           matches_code(base, hooks, 0x044d83b7, view_init_pass) &&
           matches_code(base, hooks, 0x044d8a83, primary_view_index) &&
           matches_code(base, hooks, 0x044d7d8a, stereo_view_index) &&
           matches_code(base, hooks, 0x04636150, stereo_primary_test);
}

using CreateTexture = void* (*)(void*, void**, void*, const void*);
using BeginFamily = void (*)(void*, void*, void*);

struct Rect {
    int left;
    int top;
    int right;
    int bottom;
    bool operator==(const Rect&) const = default;
};

struct View {
    void* object;
    Rect& constrained() const { return field<Rect>(object, 0x348); }
    Rect& unconstrained() const { return field<Rect>(object, 0x358); }
    int& init_pass() const { return field<int>(object, 0x1f0); }
    int& pass() const { return field<int>(object, 0x15e0); }
    int eye() const { return field<int>(object, 0x15e4); }
    int& primary_view_index() const { return field<int>(object, 0x15e8); }
    void* family() const { return field<void*>(object, 8); }

    bool matches(std::uintptr_t base, void* expected_family, int expected_eye, const Rect& rect) const {
        return matches_object(object, base, view_table) && family() == expected_family &&
               eye() == expected_eye && constrained() == rect && unconstrained() == rect &&
               (pass() == 1 || (expected_eye == 1 && pass() == 2));
    }
};

struct Family {
    void* object;
    void** views() const { return field<void**>(object, 8); }
    int& count() const { return field<int>(object, 0x10); }
    int capacity() const { return field<int>(object, 0x14); }
    void*& target() const { return field<void*>(object, 0x30); }
    void* scene() const { return field<void*>(object, 0x40); }
    std::uint32_t& scene_frame() const { return field<std::uint32_t>(scene(), 0x4730); }

    void submit_eyes(BeginFamily submit, void* renderer, void* canvas, void* right_target) const {
        // Unreal builds each scene renderer synchronously before queuing it.
        // Restore the original views and rectangles for the game HUD.
        auto** eye_views = views();
        const View left{eye_views[0]};
        const View right{eye_views[1]};
        const auto left_rect = left.constrained();
        const auto left_unconstrained = left.unconstrained();
        const auto original_rect = right.constrained();
        const auto original_unconstrained = right.unconstrained();
        const int right_pass = right.pass();
        const int right_init_pass = right.init_pass();
        const int right_primary_index = right.primary_view_index();
        void* const original_target = target();
        const auto previous_frame = scene_frame();
        count() = 1;
        submit(renderer, canvas, object);

        eye_views[0] = right.object;
        eye_views[1] = left.object;
        target() = right_target;
        right.constrained() = left_rect;
        right.unconstrained() = left_unconstrained;
        // Shadow setup tests the live stereo pass. The sole view is primary
        // and occupies slot zero in this submission's view family.
        right.pass() = 1; // EStereoscopicPass::eSSP_PRIMARY
        right.init_pass() = right.pass();
        right.primary_view_index() = 0;
        // Both views should use the same scene frame for temporal history.
        if (scene_frame() == previous_frame + 1U) --scene_frame();
        submit(renderer, canvas, object);

        eye_views[0] = left.object;
        eye_views[1] = right.object;
        target() = original_target;
        count() = 2;
        right.constrained() = original_rect;
        right.unconstrained() = original_unconstrained;
        right.pass() = right_pass;
        right.init_pass() = right_init_pass;
        right.primary_view_index() = right_primary_index;
    }
};

// The renderer borrows this FRenderTarget for its queued right-eye work.
// Its texture and display parameters stay valid for the life of the mod.
struct Target {
    explicit Target(std::uintptr_t base, void* texture, const void* viewport, int width, int height);

    void** table;
    void* texture;
    std::array<int, 2> size;
    float gamma;
    int gamut;
    int format;
    bool hdr;
    std::array<void*, 16> methods;
};

inline Target::Target(std::uintptr_t base, void* texture, const void* viewport, int width, int height)
    : table(nullptr), texture(texture), size{width, height} {
    const auto* original = reinterpret_cast<void* const*>(base + viewport_table);
    std::memcpy(methods.data(), original, sizeof(methods));
    gamma = std::bit_cast<float (*)(const void*)>(original[6])(viewport);
    gamut = std::bit_cast<int (*)(const void*)>(original[7])(viewport);
    format = std::bit_cast<int (*)(const void*)>(original[8])(viewport);
    hdr = std::bit_cast<bool (*)(const void*)>(original[9])(viewport);

    // RDG registration, shader resource lookup, and readback use virtual texture/size getters.
    methods[0] = std::bit_cast<void*>(+[](Target* self, unsigned) { return self; });
    methods[2] = std::bit_cast<void*>(+[](const Target* self) { return &self->texture; });
    methods[5] = std::bit_cast<void*>(+[](const Target* self, std::array<int, 2>* out) {
        *out = self->size;
        return out;
    });
    methods[6] = std::bit_cast<void*>(+[](const Target* self) { return self->gamma; });
    methods[7] = std::bit_cast<void*>(+[](const Target* self) { return self->gamut; });
    methods[8] = std::bit_cast<void*>(+[](const Target* self) { return self->format; });
    methods[9] = std::bit_cast<void*>(+[](const Target* self) { return self->hdr; });
    methods[10] = std::bit_cast<void*>(+[](Target*) {});
    methods[11] = std::bit_cast<void*>(+[](const Target*) { return false; });
    methods[15] = std::bit_cast<void*>(+[](const Target*, unsigned* out, const void*) {
        *out = 1; // D3D11 uses a single GPU node.
        return out;
    });
    table = methods.data();
}

} // namespace separate_eye
