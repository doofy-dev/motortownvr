#pragma once

#include "game_build.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace separate_eye {

template <class T>
T& field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::byte*>(object) + offset);
}

inline bool matches_object(void* object, std::uintptr_t base, std::uintptr_t table) {
    return object && field<std::uintptr_t>(object, 0) == base + table;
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
    const game::SeparateEyeHooks& layout;
    Rect& constrained() const { return field<Rect>(object, layout.view_constrained); }
    Rect& unconstrained() const { return field<Rect>(object, layout.view_unconstrained); }
    int& init_pass() const { return field<int>(object, layout.view_init_pass); }
    int& pass() const { return field<int>(object, layout.view_pass); }
    int eye() const { return field<int>(object, layout.view_eye); }
    int& primary_view_index() const { return field<int>(object, layout.view_primary_index); }
    void* family() const { return field<void*>(object, layout.view_family); }

    bool matches(std::uintptr_t base, void* expected_family, int expected_eye, const Rect& rect) const {
        return matches_object(object, base, layout.view_table) && family() == expected_family &&
               eye() == expected_eye && constrained() == rect && unconstrained() == rect &&
               (pass() == 1 || (expected_eye == 1 && pass() == 2));
    }
};

struct Family {
    void* object;
    const game::SeparateEyeHooks& layout;
    void** views() const { return field<void**>(object, layout.family_views); }
    int& count() const { return field<int>(object, layout.family_views + sizeof(void*)); }
    int capacity() const { return field<int>(object, layout.family_views + sizeof(void*) + sizeof(int)); }
    void*& target() const { return field<void*>(object, layout.family_target); }
    void* scene() const { return field<void*>(object, layout.family_scene); }
    std::uint32_t& scene_frame() const { return field<std::uint32_t>(scene(), layout.scene_frame); }

    void submit_eyes(BeginFamily submit, void* renderer, void* canvas, void* right_target) const {
        // Unreal builds each scene renderer synchronously before queuing it.
        // Restore the original views and rectangles for the game HUD.
        auto** eye_views = views();
        const View left{eye_views[0], layout};
        const View right{eye_views[1], layout};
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
    explicit Target(void* texture, const void* viewport, int width, int height);

    void** table;
    void* texture;
    std::array<int, 2> size;
    float gamma;
    int gamut;
    int format;
    bool hdr;
    std::array<void*, 16> methods;
};

inline Target::Target(void* texture, const void* viewport, int width, int height)
    : table(nullptr), texture(texture), size{width, height} {
    const auto* original = *static_cast<void* const* const*>(viewport);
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
