#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace game {

inline constexpr wchar_t executable[] = L"MotorTown-Win64-Shipping.exe";
inline constexpr std::size_t view_pass_slot = 5;
inline constexpr std::size_t view_rect_slot = 8;
inline constexpr std::size_t view_offset_slot = 11;
inline constexpr std::size_t projection_slot = 12;
inline constexpr std::size_t render_target_manager_slot = 15;
inline constexpr std::size_t separate_render_target_slot = 20;
inline constexpr std::size_t stereo_target_size_slot = 22;
inline constexpr std::size_t allocate_stereo_textures_slot = 28;
inline constexpr std::size_t scene_texture_slot = 2;
inline constexpr std::size_t viewport_backbuffer_slot = 0x2c8 / sizeof(void*);
inline constexpr std::size_t texture_native_resource_slot = 4;

struct Region {
    std::uint32_t rva{};
    std::uint32_t size{};

    bool contains(std::uintptr_t address, std::size_t bytes) const {
        return address >= rva && address - rva <= size && bytes <= size - (address - rva);
    }
};

struct SeparateEyeHooks {
    std::uintptr_t renderer_table{};
    std::uintptr_t begin_family_method{};
    std::uintptr_t begin_family_return{};
    std::size_t begin_family_slot{};
    std::uintptr_t rhi_table{};
    std::uintptr_t create_texture_method{};
    std::uintptr_t create_texture_return{};
    std::size_t create_texture_slot{};
    std::uintptr_t retire_texture_method{};
    std::uintptr_t viewport_table{};
    std::uintptr_t family_table{};
    std::uintptr_t view_table{};
    std::uintptr_t scene_table{};
    std::uint32_t family_views{};
    std::uint32_t family_target{};
    std::uint32_t family_scene{};
    std::uint32_t scene_frame{};
    std::uint32_t view_family{};
    std::uint32_t view_constrained{};
    std::uint32_t view_unconstrained{};
    std::uint32_t view_pass{};
    std::uint32_t view_init_pass{};
    std::uint32_t view_eye{};
    std::uint32_t view_primary_index{};
    std::uint32_t texture_description_size{};
    std::uint32_t texture_width{};
    std::uint32_t texture_reference_count{};
};

struct Hooks {
    Region code;
    Region read_only;
    std::uintptr_t stereo_vtable{};
    std::uintptr_t view_pass{};
    std::uintptr_t view_rect{};
    std::uintptr_t view_offset{};
    std::uintptr_t projection{};
    std::uintptr_t separate_render_target{};
    std::uintptr_t stereo_target_size{};
    std::uintptr_t allocate_stereo_textures{};
    std::uintptr_t scene_texture{};
    std::uintptr_t player_rect_return{};
    std::uintptr_t player_pose_return{};
    std::uintptr_t player_projection_return{};
    std::uintptr_t culling_pose_return{};
    std::uintptr_t culling_projection_return{};
    std::uintptr_t slate_backbuffer_return{};
    std::uintptr_t slate_use_stereo_target{};
    std::uintptr_t viewport_backbuffer{};
    std::uintptr_t dynamic_rhi{};
    std::uintptr_t d3d11_present{};
    std::uintptr_t game_frame_counter{};
    std::uintptr_t render_frame_counter{};
    std::uintptr_t frame_lag_value{};
    std::uintptr_t instanced_stereo_value{};
    std::uintptr_t instance_occlusion_value{};
    std::uintptr_t hzb_occlusion_storage{};
    std::uintptr_t octree_culling_storage{};
    std::uintptr_t ao_use_history_storage{};
    std::uintptr_t ao_history_weight_storage{};
    std::uintptr_t ao_history_distance_storage{};
    std::uintptr_t mirror_distance_value{};
    std::uintptr_t shadow_distance_value{};
    std::uintptr_t shadow_transition_value{};
    std::uintptr_t water_distance_field_shadow_value{};
    std::uintptr_t translucency_scale_value{};
    std::uintptr_t translucency_upsample_storage{};
    std::uintptr_t reflection_quality_value{};
    std::optional<SeparateEyeHooks> separate_eye;
};

struct Build {
    Hooks hooks;
    std::uint32_t stamp{};
    std::uint32_t image_size{};
    bool original_build{};
    const char* failure{};
    const char* separate_eye_failure{};
};

bool running_under_wine();
Build resolve(const std::filesystem::path& path);

}
