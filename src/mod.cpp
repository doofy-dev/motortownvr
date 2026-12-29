#include "camera.hpp"
#include "game_build.hpp"
#include "log.hpp"
#include "mirror_window.hpp"
#include "openxr.hpp"
#include "settings.hpp"
#include "stereo_output.hpp"

#ifdef MOTORTOWN_VR_DIAGNOSTICS
#include <d3d11_1.h>
#endif
#include <dxgi1_2.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

#ifdef _MSC_VER
#define CALLER_ADDRESS _ReturnAddress()
#else
#define CALLER_ADDRESS __builtin_return_address(0)
#endif

using Microsoft::WRL::ComPtr;

namespace {

using ViewOffset = void (*)(void*, int, camera::Rotator*, float, camera::Vector*);
using Projection = camera::Matrix* (*)(void*, camera::Matrix*, int);
using ViewRect = void (*)(void*, int, int*, int*, std::uint32_t*, std::uint32_t*);
using ViewPass = int (*)(void*, bool, int);
using Present = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1 = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using SetFullscreenState = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeTarget = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
using ViewportBackbuffer = void* (*)(void*, void**, void*);
using ViewportTexture = void* const* (*)(const void*);
using NativeResource = IUnknown* (*)(void*);
using SetRenderTargets = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                   ID3D11DepthStencilView*);
using Dispatch = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using Draw = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexed = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawInstanced = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawIndexedInstanced = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using CopySubresourceRegion = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                       ID3D11Resource*, UINT, const D3D11_BOX*);
#ifdef MOTORTOWN_VR_DIAGNOSTICS
using CopySubresourceRegion1 = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                        ID3D11Resource*, UINT, const D3D11_BOX*, UINT);
using CopyResource = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
#endif

struct StereoFrame {
    std::uint64_t number{};
    const void* viewport{};
    std::optional<OpenXR::PreparedFrame> prepared;
    std::array<camera::EyeView, 2> eye_views{};
    camera::EyeView culling_view{};
    camera::Vector player_location{};
    camera::Vector tracking_origin{};
    camera::Quaternion tracking_to_world{0, 0, 0, 1};
    float player_meters{};
    unsigned eye_rects{};
    unsigned eye_poses{};
    unsigned rendered_eyes{};
    bool requested{};
    bool views_valid{};
    bool player_pose_set{};
    bool place_ui{};
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    bool trace{};
#endif
};

struct Mod {
    std::mutex mutex;
    std::condition_variable frame_begun;
    std::filesystem::path directory;
    OpenXR xr;
    SceneMirror scene_mirror;
    StereoOutput stereo_output;
    std::atomic<const void*> scene_viewport{};
    ComPtr<ID3D11DeviceContext> game_context;
    ComPtr<ID3D11Texture2D> scene_frame;
    std::uintptr_t game_base{};
    game::Hooks hooks;
    HWND game_window{};
    bool tried_openxr{};
    bool configured_frames{};
    bool tuned{};
    settings::AOHistory ao_history = settings::AOHistory::shortened;
    bool world_ui_enabled{true};
    bool fullscreen_mirror{true};
    bool mirror_requested{};
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    bool stereo_diagnostics_enabled{};
    bool trace_key_down{};
    unsigned trace_frames{};
    unsigned missing_eye_frames{};
#endif
    std::atomic_bool recording_slate{};
    ID3D11DeviceContext* slate_context{};
    bool recenter_key_down{};
    bool origin_set{};
    bool render_ahead_requested{};
    bool render_ahead{};
    bool logged_render_overlap{};
    unsigned matched_frames{};
    DWORD game_thread{};
    DWORD render_thread{};
    bool independent_passes{};
    bool share_directional_shadows{};
    bool reduce_shadow_overlap{};
    bool disable_water_distance_field_shadows{};
    bool octree_culling{};
    bool half_res_translucency{};
    bool logged_eye_pair{};
    bool logged_output_repair{};
    bool logged_scene_mirror{};
    bool logged_mirror_failure{};
    bool logged_context_hook_failure{};
    bool logged_partial_ui{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    StereoFrame serial_frame;
    std::array<StereoFrame, 4> frames;
    StereoFrame* rendering_frame{};
    std::atomic_uint64_t pending_frame{};
    camera::Vector tracking_origin{};
    camera::Quaternion tracking_yaw{0, 0, 0, 1};
    std::atomic_bool saw_stereo{};
    std::atomic_bool game_present_ready{};
};

Mod mod;
std::FILE* log_file{};
ViewOffset original_offset{};
Projection original_projection{};
ViewRect original_rect{};
ViewPass original_pass{};
Present original_present{};
Present1 original_present1{};
SetFullscreenState original_set_fullscreen_state{};
ResizeTarget original_resize_target{};
ViewportBackbuffer original_backbuffer{};
std::atomic<SetRenderTargets> original_set_render_targets{};
std::atomic<Dispatch> original_dispatch{};
std::atomic<Draw> original_draw{};
std::atomic<DrawIndexed> original_draw_indexed{};
std::atomic<DrawInstanced> original_draw_instanced{};
std::atomic<DrawIndexedInstanced> original_draw_indexed_instanced{};
std::atomic<CopySubresourceRegion> original_copy_region{};
#ifdef MOTORTOWN_VR_DIAGNOSTICS
std::atomic<CopySubresourceRegion1> original_copy_region1{};
std::atomic<CopyResource> original_copy_resource{};
#endif
thread_local bool inside_present{};
thread_local bool replaying_slate{};

bool exchange_slot(void** slot, void* replacement);
void refresh_game_draws();

camera::Vector position(const XrView& view) {
    const auto& p = view.pose.position;
    return {-p.z, p.x, p.y};
}

camera::Quaternion orientation(const XrView& view) {
    const auto& q = view.pose.orientation;
    return camera::Quaternion{q.z, -q.x, -q.y, q.w}.normalized();
}

volatile LONG* console_value_pair(std::uintptr_t rva) {
    if (!rva) return nullptr;
    auto* data = *reinterpret_cast<volatile LONG**>(mod.game_base + rva);
    MEMORY_BASIC_INFORMATION memory{};
    if (!data || reinterpret_cast<std::uintptr_t>(data) % alignof(LONG) != 0 ||
        !VirtualQuery(const_cast<LONG*>(data), &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
        memory.Protect != PAGE_READWRITE ||
        reinterpret_cast<std::uintptr_t>(const_cast<LONG*>(data)) + 2 * sizeof(LONG) >
            reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize) return nullptr;
    return data;
}

template <class Value, class Update>
bool configure_value(std::uintptr_t rva, Value minimum, Value maximum, Update update) {
    static_assert(sizeof(Value) == sizeof(LONG));
    auto* data = console_value_pair(rva);
    if (!data) return false;
    const LONG before = InterlockedCompareExchange(data, 0, 0);
    const auto value = std::bit_cast<Value>(before);
    if (!(minimum <= value && value <= maximum) || InterlockedCompareExchange(data + 1, 0, 0) != before) return false;

    const auto replacement = std::bit_cast<LONG>(update(value));
    InterlockedExchange(data, replacement);
    InterlockedExchange(data + 1, replacement);
    return true;
}

bool cap_float_console_reference(std::uintptr_t rva, float limit) {
    auto* storage = reinterpret_cast<volatile LONG*>(mod.game_base + rva);
    const LONG before = InterlockedCompareExchange(storage, 0, 0);
    const float value = std::bit_cast<float>(before);
    if (!std::isfinite(value) || value < 0.0F) return false;
    return value <= limit || InterlockedCompareExchange(storage, std::bit_cast<LONG>(limit), before) == before;
}

void configure_stereo_visibility() {
    auto* instanced = console_value_pair(mod.hooks.instanced_stereo_value);
    mod.independent_passes = instanced && InterlockedCompareExchange(instanced, 0, 0) == 0 &&
        InterlockedCompareExchange(instanced + 1, 0, 0) == 0;
    if (mod.independent_passes) {
        log_message(mod.share_directional_shadows ? "Using Unreal's paired stereo views for directional shadows" :
                                                    "Stereo viewport will render two independent primary passes");
    }

    if (mod.hooks.hzb_occlusion_storage) {
        auto* hzb = reinterpret_cast<volatile LONG*>(mod.game_base + mod.hooks.hzb_occlusion_storage);
        const auto hzb_mode = InterlockedCompareExchange(hzb, 0, 0);
        if (hzb_mode == 1 || hzb_mode == 2) {
            InterlockedExchange(hzb, 0);
            log_message("Using hardware occlusion queries for stereo visibility");
        }
    }
    int previous_instance_occlusion = 0;
    if (configure_value(mod.hooks.instance_occlusion_value, 0, 1, [&](int value) {
            previous_instance_occlusion = value;
            return 0;
        })) {
        log_message(previous_instance_occlusion ? "Per-instance occlusion culling disabled for stereo visibility"
                                                : "Per-instance occlusion culling was already off");
    }
    if (mod.octree_culling) {
        if (mod.hooks.octree_culling_storage) {
            auto* octree = reinterpret_cast<volatile char*>(mod.game_base + mod.hooks.octree_culling_storage);
            const auto previous = _InterlockedCompareExchange8(octree, 1, 0);
            if (previous == 0 || previous == 1) {
                log_message(previous ? "Octree frustum culling was already active" : "Enabled octree frustum culling");
                return;
            }
        }
        log_message("Could not enable octree frustum culling through its verified console registration");
    }
}

void configure_ao_history() {
    if (mod.ao_history == settings::AOHistory::game_default) return;
    if (mod.ao_history == settings::AOHistory::disabled) {
        if (mod.hooks.ao_use_history_storage) {
            auto* storage = reinterpret_cast<volatile LONG*>(mod.game_base + mod.hooks.ao_use_history_storage);
            const LONG history = InterlockedCompareExchange(storage, 0, 1);
            if (history == 0 || history == 1) {
                log_message("Distance-field ambient occlusion history disabled for VR");
                return;
            }
        }
        log_message("Could not disable distance-field ambient occlusion history through its verified registration");
        return;
    }
    if (!mod.hooks.ao_history_weight_storage || !mod.hooks.ao_history_distance_storage) {
        log_message("AO stabilization skipped: could not verify both console registrations");
        return;
    }
    const bool weight = cap_float_console_reference(mod.hooks.ao_history_weight_storage, 0.45F);
    const bool distance = cap_float_console_reference(mod.hooks.ao_history_distance_storage, 12.0F);
    log_message(weight && distance ? "Shortened distance-field ambient occlusion history for VR" :
                                     "Could not apply both ambient occlusion history limits");
}

void configure_shadow_overlap() {
    if (!mod.reduce_shadow_overlap) return;
    float original{};
    if (!configure_value(mod.hooks.shadow_transition_value, 0.0F, 2.0F, [&](float value) {
        original = value;
        return value * 0.5F;
    })) {
        log_message("Could not reduce directional shadow overlap through the verified cascade setting");
        return;
    }

    char message[128]{};
    std::snprintf(message, sizeof(message), "Directional shadow cascade transition scale %.3f -> %.3f",
                  original, original * 0.5F);
    log_message(message);
}

void configure_water_shadows() {
    if (!mod.disable_water_distance_field_shadows) return;
    int previous{};
    if (configure_value(mod.hooks.water_distance_field_shadow_value, 0, 1, [&](int value) {
            previous = value;
            return 0;
        })) {
        log_message(previous ? "Disabled single-layer water distance-field shadows" :
                               "Single-layer water distance-field shadows were already disabled");
    } else {
        log_message("Could not disable single-layer water distance-field shadows through the verified setting");
    }
}

void configure_translucency_resolution() {
    if (!mod.half_res_translucency) return;
    if (!mod.hooks.translucency_scale_value || !mod.hooks.translucency_upsample_storage) {
        log_message("Half-resolution translucency skipped because its console registrations could not be verified");
        return;
    }

    auto* upsample = reinterpret_cast<volatile LONG*>(mod.game_base + mod.hooks.translucency_upsample_storage);
    const LONG mode = InterlockedCompareExchange(upsample, 0, 0);
    float original{}, scale{};
    if ((mode != 0 && mode != 1) ||
        !configure_value(mod.hooks.translucency_scale_value, -1.0F, 1000.0F, [&](float value) {
            original = value;
            scale = value > 0.0F ? std::min(value, 50.0F) : 50.0F;
            return scale;
        })) {
        log_message("Could not set half-resolution translucency through its verified console registrations");
        return;
    }
    if (scale == 50.0F) InterlockedCompareExchange(upsample, 1, 0);

    char message[128]{};
    std::snprintf(message, sizeof(message), "Separate translucency resolution %.1f%% -> %.1f%%", original, scale);
    log_message(message);
}

bool configure_frame_pacing() {
    if (!configure_value(mod.hooks.frame_lag_value, 0, 1, [](int) { return 0; })) {
        log_message("Could not disable the engine's extra frame of render-thread lag");
        return false;
    }
    configure_stereo_visibility();
    configure_ao_history();
    configure_shadow_overlap();
    configure_water_shadows();
    configure_translucency_resolution();
    if (mod.tuned && !mod.hooks.mirror_distance_value) {
        log_message("Optional performance preset skipped: its console registrations are not verified for this build");
    } else if (mod.tuned) {
        if (configure_value(mod.hooks.mirror_distance_value, 0.0F, 100000.0F,
                            [](float value) { return std::min(value, 600.0F); }))
            log_message("Mirror capture distance capped at 6 m");
        else log_message("Could not apply the mirror capture distance cap");
        if (configure_value(mod.hooks.shadow_distance_value, 0.0F, 10.0F,
                            [](float value) { return value * 0.7F; }))
            log_message("Directional shadow distance scaled to 70 percent");
        else log_message("Could not apply the directional shadow distance scale");
        if (configure_value(mod.hooks.reflection_quality_value, 0, 4, [](int) { return 0; }))
            log_message("Screen-space reflections disabled");
        else log_message("Could not disable screen-space reflections");
    }
    return true;
}

#ifdef MOTORTOWN_VR_DIAGNOSTICS
void check_stereo_trace_key() {
    if (!mod.stereo_diagnostics_enabled) return;
    const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (down && !mod.trace_key_down) mod.trace_frames = 2;
    mod.trace_key_down = down;
}
#endif

std::uint64_t frame_counter(std::uintptr_t rva) {
    return rva ? *reinterpret_cast<const volatile std::uint64_t*>(mod.game_base + rva) : 0;
}

StereoFrame* find_frame(std::uint64_t number) {
    if (!number) return nullptr;
    auto& frame = mod.frames[number % mod.frames.size()];
    return frame.number == number ? &frame : nullptr;
}

void capture_player_views(StereoFrame& frame, const std::array<XrView, 2>& views) {
    frame.views_valid = true;
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    check_stereo_trace_key();
#endif
    for (std::size_t eye = 0; eye < frame.eye_views.size(); ++eye) {
        const auto& view = views[eye];
        frame.eye_views[eye] = {{position(view), orientation(view)}, {std::tan(view.fov.angleLeft),
            std::tan(view.fov.angleRight), std::tan(view.fov.angleDown), std::tan(view.fov.angleUp)}};
    }
    frame.culling_view = camera::culling_view(frame.eye_views);

    const bool recenter = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (!mod.origin_set || (recenter && !mod.recenter_key_down)) {
        mod.tracking_origin = (frame.eye_views[0].pose.position + frame.eye_views[1].pose.position) * 0.5;
        const auto yaw = camera::to_rotator(frame.culling_view.pose.rotation).yaw;
        mod.tracking_yaw = camera::from_rotator({0, yaw, 0});
        mod.origin_set = true;
        frame.place_ui = true;
        if (!mod.render_ahead) mod.xr.place_world_ui();
    }
    mod.recenter_key_down = recenter;
    frame.tracking_origin = mod.tracking_origin;
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    if (mod.trace_frames) {
        --mod.trace_frames;
        frame.trace = true;
        if (!mod.render_ahead) mod.stereo_output.start_trace();
        const auto origin_yaw = camera::to_rotator(mod.tracking_yaw).yaw;
        for (std::size_t eye = 0; eye < frame.eye_views.size(); ++eye) {
            const auto offset = frame.eye_views[eye].pose.position - frame.tracking_origin;
            const auto& fov = views[eye].fov;
            char details[256]{};
            std::snprintf(details, sizeof(details), "Stereo view %zu offset %.4f,%.4f,%.4f m, origin yaw %.1f, "
                          "FOV L/R/U/D %.4f %.4f %.4f %.4f rad",
                          eye, offset.x, offset.y, offset.z, origin_yaw,
                          fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown);
            log_message(details);
        }
    }
#endif
}

void prepare_player_frame(StereoFrame& frame, std::unique_lock<std::mutex>& lock) {
    if (frame.requested) return;
    frame.requested = true;
    frame.viewport = mod.scene_viewport.load(std::memory_order_acquire);
    if (!mod.render_ahead) {
        if (const auto* views = mod.xr.begin_frame()) capture_player_views(frame, *views);
        return;
    }

    // Until the render thread begins the preceding frame, OpenXR cannot give
    // us another prediction. Release the mod lock while either stage waits.
    if (!mod.frame_begun.wait_for(lock, std::chrono::milliseconds(60),
                                [] { return !mod.xr.has_prepared_frame(); })) return;
    if (const auto ready = mod.xr.duplicate_frame_wait_handle()) {
        lock.unlock();
        const auto signaled = WaitForSingleObject(ready, 60);
        CloseHandle(ready);
        lock.lock();
        if (signaled != WAIT_OBJECT_0) return;
    }
    frame.prepared = mod.xr.prepare_frame();
    if (!frame.prepared) return;
    if (frame.prepared->pose_valid) capture_player_views(frame, frame.prepared->views);
    mod.pending_frame.store(frame.number, std::memory_order_release);
}

StereoFrame* player_frame(bool visibility = false) {
    if (!mod.render_ahead) return &mod.serial_frame;
    if (visibility && GetCurrentThreadId() == mod.render_thread)
        return find_frame(frame_counter(mod.hooks.render_frame_counter));
    if (GetCurrentThreadId() != mod.game_thread) return nullptr;
    return find_frame(frame_counter(mod.hooks.game_frame_counter));
}

void adjust_view_rect(void* self, int eye, int* x, int* y, std::uint32_t* width, std::uint32_t* height) {
    const auto caller = reinterpret_cast<std::uintptr_t>(CALLER_ADDRESS) - mod.game_base;
    if (caller != mod.hooks.player_rect_return || eye < 0 || eye > 1) {
        original_rect(self, eye, x, y, width, height);
        return;
    }

    std::unique_lock lock(mod.mutex);
    mod.saw_stereo.store(true, std::memory_order_release);
    if (!mod.scene_viewport.load(std::memory_order_acquire)) {
        original_rect(self, eye, x, y, width, height);
        return;
    }
    const auto counter = mod.render_ahead_requested ? frame_counter(mod.hooks.game_frame_counter) : 0;
    StereoFrame* frame = &mod.serial_frame;
    if (mod.render_ahead) {
        frame = nullptr;
        if (counter && GetCurrentThreadId() == mod.game_thread) {
            auto& candidate = mod.frames[counter % mod.frames.size()];
            const bool busy = candidate.prepared.has_value() || mod.rendering_frame == &candidate;
            if (candidate.number == counter || !busy) {
                if (candidate.number != counter) candidate = {};
                candidate.number = counter;
                frame = &candidate;
            }
        }
    } else if (!frame->requested) {
        frame->number = counter;
        mod.game_thread = GetCurrentThreadId();
    }

    if (mod.configured_frames && frame) prepare_player_frame(*frame, lock);
    *width = mod.render_width / 2;
    *height = mod.render_height;
    *x = eye * static_cast<int>(*width);
    *y = 0;
    if (frame) frame->eye_rects |= 1U << eye;
}

int view_pass(void* self, bool stereo, int eye) {
    if (stereo && (eye == 0 || eye == 1)) {
        std::lock_guard lock(mod.mutex);
        if (mod.independent_passes && !mod.share_directional_shadows) return 1; // EStereoscopicPass::eSSP_PRIMARY
    }
    return original_pass(self, stereo, eye);
}

void view_offset(void* self, int eye, camera::Rotator* rotation, float meters, camera::Vector* location) {
    const auto caller = reinterpret_cast<std::uintptr_t>(CALLER_ADDRESS) - mod.game_base;
    const bool player_eye = caller == mod.hooks.player_pose_return && (eye == 0 || eye == 1);
    const bool visibility = caller == mod.hooks.culling_pose_return && eye == -1;
    if (!player_eye && !visibility) {
        original_offset(self, eye, rotation, meters, location);
        return;
    }

    std::lock_guard lock(mod.mutex);
    auto* frame = player_frame(visibility);
    if (frame && player_eye && frame->views_valid && (frame->eye_rects & (1U << eye)) && std::isfinite(meters) && meters > 0) {
        if (!frame->player_pose_set) {
            frame->player_location = *location;
            frame->tracking_to_world = camera::from_rotator(*rotation) * mod.tracking_yaw.inverse();
            frame->player_meters = meters;
            frame->player_pose_set = true;
        }
        frame->eye_poses |= 1U << eye;
    } else if (!frame || !visibility || !frame->player_pose_set) {
        original_offset(self, eye, rotation, meters, location);
        return;
    }

    const auto& pose = visibility ? frame->culling_view.pose : frame->eye_views[static_cast<std::size_t>(eye)].pose;
    *location = frame->player_location + frame->tracking_to_world.rotate(pose.position - frame->tracking_origin) *
                                         frame->player_meters;
    *rotation = camera::to_rotator(frame->tracking_to_world * pose.rotation);
}

camera::Matrix* projection(void* self, camera::Matrix* result, int eye) {
    const auto caller = reinterpret_cast<std::uintptr_t>(CALLER_ADDRESS) - mod.game_base;
    result = original_projection(self, result, eye);
    const bool player_eye = caller == mod.hooks.player_projection_return && (eye == 0 || eye == 1);
    const bool visibility = caller == mod.hooks.culling_projection_return && eye == -1;
    if (!player_eye && !visibility) return result;

    std::lock_guard lock(mod.mutex);
    auto* frame = player_frame(visibility);
    if (!frame) return result;
    if (visibility && frame->player_pose_set) {
        camera::set_frustum(*result, frame->culling_view.frustum);
    } else if (player_eye && (frame->eye_poses & (1U << eye))) {
        if (camera::set_frustum(*result, frame->eye_views[static_cast<std::size_t>(eye)].frustum)) {
            frame->rendered_eyes |= 1U << eye;
        }
    }
    return result;
}

ComPtr<ID3D11Texture2D> native_texture(void* texture) {
    ComPtr<ID3D11Texture2D> out;
    if (!texture) return out;
    auto** methods = *reinterpret_cast<void***>(texture);
    const auto table_rva = reinterpret_cast<std::uintptr_t>(methods) - mod.game_base;
    constexpr unsigned char getter[]{0x48, 0x8b, 0x41, 0x70, 0xc3};
    if (!mod.hooks.read_only.contains(table_rva, (game::texture_native_resource_slot + 1) * sizeof(void*))) return out;
    auto* entry = methods[game::texture_native_resource_slot];
    if (!mod.hooks.code.contains(reinterpret_cast<std::uintptr_t>(entry) - mod.game_base, sizeof(getter)) ||
        std::memcmp(entry, getter, sizeof(getter)) != 0) return out;
    if (auto* resource = std::bit_cast<NativeResource>(entry)(texture)) resource->QueryInterface(IID_PPV_ARGS(&out));
    return out;
}

bool uses_scene_texture(const void* viewport) {
    if (!viewport) return false;
    const auto* table = *static_cast<const std::uintptr_t* const*>(viewport);
    return mod.hooks.read_only.contains(reinterpret_cast<std::uintptr_t>(table) - mod.game_base,
                                         (game::scene_texture_slot + 1) * sizeof(std::uintptr_t)) &&
           table[game::scene_texture_slot] == mod.game_base + mod.hooks.scene_texture;
}

ComPtr<ID3D11Texture2D> scene_texture(const void* viewport = nullptr) {
    if (!viewport) viewport = mod.scene_viewport.load(std::memory_order_acquire);
    if (!uses_scene_texture(viewport)) return {};
    const auto getter = std::bit_cast<ViewportTexture>(mod.game_base + mod.hooks.scene_texture);
    auto scene = native_texture(*getter(viewport));
    if (!scene) return {};
    D3D11_TEXTURE2D_DESC desc{};
    scene->GetDesc(&desc);
    if (desc.Width != mod.render_width || desc.Height != mod.render_height || desc.ArraySize != 1) return {};
    return scene;
}

bool use_separate_stereo_target(void*) { return true; }

void stereo_target_size(void*, const void* viewport, UINT& width, UINT& height) {
    if (!uses_scene_texture(viewport)) return;
    width = mod.render_width;
    height = mod.render_height;
    mod.scene_viewport.store(viewport, std::memory_order_release);
}

// Let FSceneViewport create a regular double-wide texture instead of the emulated HMD texture array.
bool allocate_stereo_textures(void*) { return false; }

void begin_matching_render_frame() {
    if (!mod.render_ahead) return;
    const auto number = frame_counter(mod.hooks.render_frame_counter);
    const auto waiting = mod.pending_frame.load(std::memory_order_acquire);
    if (!waiting || number < waiting) return;
    auto* frame = find_frame(waiting);
    if (mod.rendering_frame && mod.rendering_frame->number != number) {
        mod.xr.end_frame(nullptr, false);
        mod.rendering_frame = nullptr;
        mod.recording_slate.store(false, std::memory_order_release);
        mod.scene_frame.Reset();
        mod.stereo_output.reset_frame(mod.render_width, mod.render_height);
    }

    if (frame && frame->prepared && mod.xr.begin_prepared_frame(*frame->prepared)) {
        if (number == waiting) {
            mod.rendering_frame = frame;
            if (frame->place_ui) mod.xr.place_world_ui();
#ifdef MOTORTOWN_VR_DIAGNOSTICS
            if (frame->trace) mod.stereo_output.start_trace();
#endif
        } else {
            // A loading transition skipped this engine frame. Advance the XR
            // frame sequence with an empty submission.
            mod.xr.end_frame(nullptr, false);
        }
    }
    if (frame) frame->prepared.reset();
    mod.pending_frame.store(0, std::memory_order_release);
    mod.frame_begun.notify_all();
}

void begin_render_work(ID3D11DeviceContext* context) {
    const auto waiting = mod.pending_frame.load(std::memory_order_acquire);
    if (!waiting || context != mod.slate_context || GetCurrentThreadId() != mod.render_thread ||
        frame_counter(mod.hooks.render_frame_counter) < waiting) return;
    std::lock_guard lock(mod.mutex);
    begin_matching_render_frame();
}

StereoFrame* current_render_frame() {
    if (!mod.render_ahead) return &mod.serial_frame;
    if (!mod.rendering_frame || mod.rendering_frame->number != frame_counter(mod.hooks.render_frame_counter))
        return nullptr;
    return mod.rendering_frame;
}

void* slate_backbuffer(void* rhi, void** output, void* viewport) {
    const auto caller = reinterpret_cast<std::uintptr_t>(CALLER_ADDRESS);
    auto* result = original_backbuffer(rhi, output, viewport);
    if (caller != mod.game_base + mod.hooks.slate_backbuffer_return || !output || !*output) return result;

    std::lock_guard lock(mod.mutex);
    if (!mod.slate_context || mod.scene_frame) return result;
    begin_matching_render_frame();
    refresh_game_draws();
    const auto* frame = current_render_frame();
    auto desktop = native_texture(*output);
    if (!desktop) return result;
    mod.scene_frame = scene_texture(mod.render_ahead && frame ? frame->viewport : nullptr);
    if (!mod.scene_frame) return result;

    if (mod.stereo_output.before_slate(mod.slate_context, mod.scene_frame.Get()) && !mod.logged_output_repair) {
        log_message("Recovered the right-eye scene output before Slate");
        mod.logged_output_repair = true;
    }
    const auto mirror_result = mod.scene_mirror.draw(mod.slate_context, mod.scene_frame.Get(), desktop.Get());
    if (FAILED(mirror_result) && !mod.logged_mirror_failure) {
        log_message("Could not draw the separate stereo scene on the desktop", mirror_result);
        mod.logged_mirror_failure = true;
    }
    if (SUCCEEDED(mirror_result) && !mod.logged_scene_mirror) {
        D3D11_TEXTURE2D_DESC desc{};
        desktop->GetDesc(&desc);
        char sizes[128]{};
        std::snprintf(sizes, sizeof(sizes), "Stereo scene %u x %u, native desktop %u x %u",
                      mod.render_width, mod.render_height, desc.Width, desc.Height);
        log_message(sizes);
        mod.logged_scene_mirror = true;
    }
    if (mod.world_ui_enabled && frame && frame->views_valid && frame->rendered_eyes == 3 &&
        mod.xr.capture_ui(desktop.Get(), mod.scene_frame.Get()))
        mod.recording_slate.store(true, std::memory_order_release);
    return result;
}

bool hook_slate_backbuffer() {
    constexpr unsigned char call[]{0xff, 0x90, 0xc8, 0x02, 0x00, 0x00};
    const auto before_return = reinterpret_cast<const void*>(mod.game_base + mod.hooks.slate_backbuffer_return - sizeof(call));
    if (std::memcmp(before_return, call, sizeof(call)) != 0) return false;

    auto* rhi = *reinterpret_cast<void**>(mod.game_base + mod.hooks.dynamic_rhi);
    if (!rhi) return false;
    auto** table = *reinterpret_cast<void***>(rhi);
    if (!mod.hooks.read_only.contains(reinterpret_cast<std::uintptr_t>(table) - mod.game_base,
                                      (game::viewport_backbuffer_slot + 1) * sizeof(void*))) return false;
    auto** slot = table + game::viewport_backbuffer_slot;
    if (reinterpret_cast<std::uintptr_t>(*slot) != mod.game_base + mod.hooks.viewport_backbuffer) return false;
    original_backbuffer = std::bit_cast<ViewportBackbuffer>(*slot);
    return exchange_slot(slot, std::bit_cast<void*>(&slate_backbuffer));
}

template <class Function, class... Arguments>
void draw_scene_and_slate(ID3D11DeviceContext* context, Function draw, UINT count, Arguments... arguments) {
    const bool game_context = context == mod.slate_context && !replaying_slate;
    if (game_context) {
        begin_render_work(context);
#ifdef MOTORTOWN_VR_DIAGNOSTICS
        mod.stereo_output.trace_draw(context, count);
#endif
    }
    const bool repairing_eye = game_context && (count == 3 || count == 6) && mod.stereo_output.before_draw(context);
    draw(context, count, arguments...);
    if (repairing_eye) mod.stereo_output.after_draw(context);
    if (!game_context || !mod.recording_slate.load(std::memory_order_acquire)) return;
    std::lock_guard lock(mod.mutex);
    if (mod.xr.begin_slate_draw(context)) {
        replaying_slate = true;
        draw(context, count, arguments...);
        replaying_slate = false;
        mod.xr.end_slate_draw(context);
    }
}

void STDMETHODCALLTYPE draw(ID3D11DeviceContext* context, UINT count, UINT start) {
    draw_scene_and_slate(context, original_draw.load(), count, start);
}

void STDMETHODCALLTYPE draw_indexed(ID3D11DeviceContext* context, UINT count, UINT start, INT base) {
    draw_scene_and_slate(context, original_draw_indexed.load(), count, start, base);
}

void STDMETHODCALLTYPE draw_instanced(ID3D11DeviceContext* context, UINT count, UINT instances, UINT start, UINT instance) {
    draw_scene_and_slate(context, original_draw_instanced.load(), count, instances, start, instance);
}

void STDMETHODCALLTYPE draw_indexed_instanced(ID3D11DeviceContext* context, UINT count, UINT instances, UINT start,
                                               INT base, UINT instance) {
    draw_scene_and_slate(context, original_draw_indexed_instanced.load(), count, instances, start, base, instance);
}

void STDMETHODCALLTYPE copy_region(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT subresource,
                                  UINT x, UINT y, UINT z, ID3D11Resource* source, UINT source_subresource,
                                  const D3D11_BOX* region) {
    if (context == mod.slate_context && !replaying_slate) {
#ifdef MOTORTOWN_VR_DIAGNOSTICS
        mod.stereo_output.trace_copy("CopySubresourceRegion", destination, subresource, x, y,
                                     source, source_subresource, region);
#endif
        mod.stereo_output.route_copy(destination, subresource, x, y, z, source, source_subresource, region);
    }
    original_copy_region.load()(context, destination, subresource, x, y, z, source, source_subresource, region);
}

#ifdef MOTORTOWN_VR_DIAGNOSTICS
void STDMETHODCALLTYPE copy_region1(ID3D11DeviceContext1* context, ID3D11Resource* destination, UINT subresource,
                                    UINT x, UINT y, UINT z, ID3D11Resource* source, UINT source_subresource,
                                    const D3D11_BOX* region, UINT flags) {
    if (context == mod.slate_context && !replaying_slate) {
        mod.stereo_output.trace_copy("CopySubresourceRegion1", destination, subresource, x, y,
                                     source, source_subresource, region);
    }
    original_copy_region1.load()(context, destination, subresource, x, y, z, source, source_subresource, region, flags);
}

void STDMETHODCALLTYPE copy_resource(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source) {
    if (context == mod.slate_context && !replaying_slate) {
        mod.stereo_output.trace_copy("CopyResource", destination, 0, 0, 0, source, 0, nullptr);
    }
    original_copy_resource.load()(context, destination, source);
}
#endif

void STDMETHODCALLTYPE set_render_targets(ID3D11DeviceContext* context, UINT count,
                                           ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
    begin_render_work(context);
    original_set_render_targets.load()(context, count, targets, depth);
}

void STDMETHODCALLTYPE dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    begin_render_work(context);
    original_dispatch.load()(context, x, y, z);
}

template <class Function>
bool hook_context_method(void** slot, Function wrapper, std::atomic<Function>& original) {
    const auto current = std::atomic_ref<void*>(*slot).load();
    const auto replacement = std::bit_cast<void*>(wrapper);
    if (current == replacement) return true;
    if (!current) return false;

    DWORD protection = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
    original.store(std::bit_cast<Function>(current));
    const bool installed = InterlockedCompareExchangePointer(slot, replacement, current) == current;
    DWORD unused = 0;
    VirtualProtect(slot, sizeof(*slot), protection, &unused);
    return installed;
}

constexpr std::size_t draw_indexed_slot = 12;
constexpr std::size_t draw_slot = 13;
constexpr std::size_t draw_indexed_instanced_slot = 20;
constexpr std::size_t draw_instanced_slot = 21;

bool slate_draw_hooks_installed(ID3D11DeviceContext* context) {
    const auto table = *reinterpret_cast<void***>(context);
    return std::atomic_ref(table[draw_indexed_slot]).load() == std::bit_cast<void*>(&draw_indexed) &&
           std::atomic_ref(table[draw_slot]).load() == std::bit_cast<void*>(&draw) &&
           std::atomic_ref(table[draw_indexed_instanced_slot]).load() == std::bit_cast<void*>(&draw_indexed_instanced) &&
           std::atomic_ref(table[draw_instanced_slot]).load() == std::bit_cast<void*>(&draw_instanced);
}

bool hook_game_draws(ID3D11DeviceContext* context) {
    auto** table = *reinterpret_cast<void***>(context);
    if (!hook_context_method(table + draw_indexed_slot, &draw_indexed, original_draw_indexed) ||
        !hook_context_method(table + draw_slot, &draw, original_draw) ||
        !hook_context_method(table + draw_indexed_instanced_slot, &draw_indexed_instanced, original_draw_indexed_instanced) ||
        !hook_context_method(table + draw_instanced_slot, &draw_instanced, original_draw_instanced) ||
        !hook_context_method(table + 46, &copy_region, original_copy_region)) return false;
    if (mod.render_ahead_requested &&
        (!hook_context_method(table + 33, &set_render_targets, original_set_render_targets) ||
         !hook_context_method(table + 41, &dispatch, original_dispatch))) {
        if (mod.slate_context) return false;
        mod.render_ahead_requested = false;
        log_message("Could not install the render-ahead frame boundaries");
    }
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    if (mod.stereo_diagnostics_enabled) {
        hook_context_method(table + 47, &copy_resource, original_copy_resource);
        ComPtr<ID3D11DeviceContext1> extended;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&extended)))) {
            auto** methods = *reinterpret_cast<void***>(extended.Get());
            hook_context_method(methods + 115, &copy_region1, original_copy_region1);
        }
    }
#endif
    return true;
}

void refresh_game_draws() {
    // Native D3D11 can rewrite the immediate context table when OpenXR changes its threading mode.
    if (!mod.hooks.d3d11_present || !mod.slate_context) return;
    if (!hook_game_draws(mod.slate_context) && !mod.logged_context_hook_failure) {
        mod.logged_context_hook_failure = true;
        log_message("Could not restore a native D3D11 context callback");
    }
}

void verify_render_ahead(const StereoFrame& frame, bool complete) {
    if (!mod.render_ahead_requested || mod.render_ahead) return;
    const auto render_counter = frame_counter(mod.hooks.render_frame_counter);
    const auto thread = GetCurrentThreadId();
    if (!complete || !frame.number || frame.number != render_counter || mod.game_thread == thread) {
        mod.matched_frames = 0;
        return;
    }
    if (++mod.matched_frames < 6) return;
    if (!configure_value(mod.hooks.frame_lag_value, 0, 1, [](int) { return 1; })) {
        mod.render_ahead_requested = false;
        log_message("Could not enable the verified one-frame Unreal render queue");
        return;
    }

    mod.render_thread = thread;
    mod.render_ahead = true;
    mod.xr.enable_pipelined_frame_wait();
    log_message("One-frame Unreal render ahead active");
}

void request_fullscreen_mirror() {
    mod.mirror_requested = true;
    if (!start_fullscreen_mirror(mod.game_window)) log_message("Could not schedule the fullscreen desktop mirror");
}

void present_openxr(IDXGISwapChain* chain, UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) || !mod.saw_stereo.load(std::memory_order_acquire)) return;

    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(chain->GetDesc(&description)) || !description.OutputWindow) return;
    std::lock_guard lock(mod.mutex);
    if (!mod.game_window) {
        DWORD pid = 0;
        GetWindowThreadProcessId(description.OutputWindow, &pid);
        if (pid != GetCurrentProcessId() || description.BufferDesc.Width < 640) return;
        mod.game_window = description.OutputWindow;
        if (mod.fullscreen_mirror && !mod.hooks.d3d11_present) request_fullscreen_mirror();
    }
    if (description.OutputWindow != mod.game_window) return;
    const bool captured_slate = mod.recording_slate.exchange(false, std::memory_order_acq_rel);
    if (captured_slate && mod.hooks.d3d11_present && !slate_draw_hooks_installed(mod.slate_context)) {
        // A native context update can remove the callbacks midway through Slate replay.
        // Keep the capture open so OpenXR can reuse the previous complete panel image.
        mod.xr.discard_slate_draws();
        if (!mod.logged_partial_ui) {
            log_message("Discarding partial headset UI captures after D3D11 replaces a draw callback");
            mod.logged_partial_ui = true;
        }
    }
    if (!mod.tried_openxr) {
        mod.tried_openxr = true;
        try {
            ComPtr<ID3D11Device> device;
            if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&device))) && SUCCEEDED(mod.scene_mirror.initialize(device.Get()))) {
                device->GetImmediateContext(&mod.game_context);
                if (hook_slate_backbuffer() && hook_game_draws(mod.game_context.Get())) {
                    mod.slate_context = mod.game_context.Get();
                    mod.configured_frames = mod.xr.initialize(chain, mod.hooks.d3d11_present != 0) && configure_frame_pacing();
                    if (mod.configured_frames && mod.world_ui_enabled)
                        log_message("Slate draws routed to a separate headset UI target");
                } else {
                    log_message("Could not verify or install the D3D11 stereo output callbacks");
                }
            } else {
                log_message("Could not initialize the desktop scene mirror");
            }
        } catch (const std::exception& error) {
            log_message(error.what());
            mod.configured_frames = false;
        }
        if (!mod.configured_frames) mod.xr.close();
    } else {
        begin_matching_render_frame();
        const auto* frame = current_render_frame();
        const bool complete = mod.configured_frames && frame &&
            frame->eye_rects == 3 && frame->eye_poses == 3 && frame->rendered_eyes == 3;
        if (frame && frame->views_valid && complete) {
#ifdef MOTORTOWN_VR_DIAGNOSTICS
            mod.missing_eye_frames = 0;
#endif
            if (!mod.logged_eye_pair) {
                char sizes[128]{};
                std::snprintf(sizes, sizeof(sizes), "Both main viewport eyes configured at %u x %u with a shared tracked camera",
                              mod.render_width / 2, mod.render_height);
                log_message(sizes);
                mod.logged_eye_pair = true;
            }
#ifdef MOTORTOWN_VR_DIAGNOSTICS
        } else if (mod.stereo_diagnostics_enabled && frame && frame->views_valid && mod.missing_eye_frames < 90 &&
                   ++mod.missing_eye_frames == 90) {
            char missing[128]{};
            std::snprintf(missing, sizeof(missing), "Incomplete stereo eye configuration (rectangles %u, poses %u, projections %u)",
                          frame->eye_rects, frame->eye_poses, frame->rendered_eyes);
            log_message(missing);
#endif
        }

        if (mod.render_ahead && complete && !mod.logged_render_overlap &&
            frame_counter(mod.hooks.game_frame_counter) > frame->number) {
            log_message("Verified overlapping game and render frames with both stereo views");
            mod.logged_render_overlap = true;
        }
        const auto scene = frame ? mod.scene_frame.Get() : nullptr;
#ifdef MOTORTOWN_VR_DIAGNOSTICS
        if (mod.stereo_diagnostics_enabled) {
            StereoFrameInfo rendering{mod.stereo_output.resolve(), {}, {}, 0, 0, 0, mod.stereo_output.backbuffer_copies()};
            if (frame) {
                if (frame->player_pose_set) rendering.camera_meters = frame->player_location * (1.0 / frame->player_meters);
                rendering.head_rotation = frame->culling_view.pose.rotation;
                rendering.eye_rects = frame->eye_rects;
                rendering.eye_poses = frame->eye_poses;
                rendering.eye_projections = frame->rendered_eyes;
            }
            check_stereo_trace_key();
            mod.xr.end_frame(scene, complete, &rendering);
            if (mod.xr.take_stereo_trace_request()) mod.trace_frames = 2;
        } else
#endif
        {
            mod.xr.end_frame(scene, complete);
        }
        if (frame) verify_render_ahead(*frame, complete);
    }
    mod.serial_frame = {};
    mod.rendering_frame = nullptr;
    mod.scene_frame.Reset();
    mod.stereo_output.reset_frame(mod.render_width, mod.render_height);
    mod.xr.poll_events();
    refresh_game_draws();
    const auto waiting = mod.pending_frame.load(std::memory_order_acquire);
    if (waiting && !mod.xr.has_prepared_frame()) {
        if (auto* canceled = find_frame(waiting)) canceled->prepared.reset();
        mod.pending_frame.store(0, std::memory_order_release);
        mod.frame_begun.notify_all();
    }
}

HRESULT STDMETHODCALLTYPE present_from_game(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!mod.game_present_ready.load(std::memory_order_acquire)) return chain->Present(sync, flags);
    static std::atomic_flag reached{};
    if (!reached.test(std::memory_order_relaxed) && !reached.test_and_set(std::memory_order_relaxed)) {
        log_message("First native D3D11 Present callback reached");
    }
    present_openxr(chain, flags);
    const auto result = chain->Present(sync, flags);
    // Let Unreal present a complete desktop scene before asking its window to resize.
    if (result == S_OK && !(flags & DXGI_PRESENT_TEST) && mod.logged_scene_mirror &&
        mod.fullscreen_mirror && !mod.mirror_requested) request_fullscreen_mirror();
    return result;
}

HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (inside_present) return original_present(chain, sync, flags);
    inside_present = true;
    present_openxr(chain, flags);
    const auto result = original_present(chain, sync, flags);
    inside_present = false;
    return result;
}

HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
    if (inside_present) return original_present1(chain, sync, flags, parameters);
    inside_present = true;
    present_openxr(chain, flags);
    const auto result = original_present1(chain, sync, flags, parameters);
    inside_present = false;
    return result;
}

bool is_mirror_swapchain(IDXGISwapChain* chain) {
    const auto window = fullscreen_mirror_window();
    DXGI_SWAP_CHAIN_DESC description{};
    return window && SUCCEEDED(chain->GetDesc(&description)) && description.OutputWindow == window;
}

HRESULT STDMETHODCALLTYPE set_fullscreen_state(IDXGISwapChain* chain, BOOL fullscreen, IDXGIOutput* output) {
    if (fullscreen && is_mirror_swapchain(chain)) {
        return original_set_fullscreen_state(chain, FALSE, nullptr);
    }
    return original_set_fullscreen_state(chain, fullscreen, output);
}

HRESULT STDMETHODCALLTYPE resize_target(IDXGISwapChain* chain, const DXGI_MODE_DESC* mode) {
    // The mirror's window remains fitted to the display when the game applies a video mode.
    if (mode && is_mirror_swapchain(chain)) return S_OK;
    return original_resize_target(chain, mode);
}

bool exchange_slot(void** slot, void* replacement) {
    DWORD protection = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
    InterlockedExchangePointer(slot, replacement);
    DWORD unused = 0;
    VirtualProtect(slot, sizeof(*slot), protection, &unused);
    return true;
}

bool route_slate_to_desktop(std::uintptr_t base) {
    auto* test = reinterpret_cast<unsigned char*>(base + mod.hooks.slate_use_stereo_target);
    constexpr unsigned char expected[]{0x84, 0xc0, 0x88, 0x44, 0x24, 0x38, 0x48, 0x8b, 0xfe, 0x49, 0x8b, 0xcd,
                                       0x48, 0x0f, 0x45, 0xfb};
    if (std::memcmp(test, expected, sizeof(expected)) != 0) return false;
    DWORD protection = 0;
    if (!VirtualProtect(test, 1, PAGE_EXECUTE_READWRITE, &protection)) return false;
    // Turn the Slate-only TEST AL, AL into XOR AL, AL so it selects the window backbuffer.
    *test = 0x32;
    FlushInstructionCache(GetCurrentProcess(), test, 2);
    DWORD unused = 0;
    VirtualProtect(test, 1, protection, &unused);
    return true;
}

bool hook_stereo(std::uintptr_t base) {
    auto** table = reinterpret_cast<void**>(base + mod.hooks.stereo_vtable);
    struct Hook { std::size_t slot; std::uintptr_t rva; void* replacement; };
    const Hook hooks[]{
        {game::view_pass_slot, mod.hooks.view_pass, std::bit_cast<void*>(&view_pass)},
        {game::view_rect_slot, mod.hooks.view_rect, std::bit_cast<void*>(&adjust_view_rect)},
        {game::view_offset_slot, mod.hooks.view_offset, std::bit_cast<void*>(&view_offset)},
        {game::projection_slot, mod.hooks.projection, std::bit_cast<void*>(&projection)},
        {game::separate_render_target_slot, mod.hooks.separate_render_target, std::bit_cast<void*>(&use_separate_stereo_target)},
        {game::stereo_target_size_slot, mod.hooks.stereo_target_size, std::bit_cast<void*>(&stereo_target_size)},
        {game::allocate_stereo_textures_slot, mod.hooks.allocate_stereo_textures, std::bit_cast<void*>(&allocate_stereo_textures)},
    };
    for (const auto& hook : hooks) {
        if (reinterpret_cast<std::uintptr_t>(table[hook.slot]) != base + hook.rva) return false;
    }
    original_pass = std::bit_cast<ViewPass>(table[game::view_pass_slot]);
    original_rect = std::bit_cast<ViewRect>(table[game::view_rect_slot]);
    original_offset = std::bit_cast<ViewOffset>(table[game::view_offset_slot]);
    original_projection = std::bit_cast<Projection>(table[game::projection_slot]);
    std::size_t installed = 0;
    for (; installed < std::size(hooks); ++installed) {
        const auto& hook = hooks[installed];
        if (!exchange_slot(table + hook.slot, hook.replacement)) break;
    }
    if (installed == std::size(hooks) && route_slate_to_desktop(base)) return true;
    while (installed > 0) {
        const auto& previous = hooks[--installed];
        exchange_slot(table + previous.slot, reinterpret_cast<void*>(base + previous.rva));
    }
    return false;
}

void* allocate_present_relay(std::uintptr_t patch_address, std::size_t size) {
    using Allocate = PVOID (WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    const auto allocate = std::bit_cast<Allocate>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
    if (!allocate) return nullptr;

    // A direct x64 call can reach only within a signed 32-bit displacement.
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto mask = static_cast<std::uintptr_t>(system.dwAllocationGranularity) - 1;
    constexpr std::uintptr_t reach = 0x7fff0000;
    const auto low = (patch_address > reach ? patch_address - reach : 0) + mask;
    const auto high = std::min(patch_address + reach, reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress));
    MEM_ADDRESS_REQUIREMENTS bounds{
        reinterpret_cast<void*>(std::max(low & ~mask, reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress))),
        reinterpret_cast<void*>((high & ~mask) - 1), 0};
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &bounds;
    return allocate(nullptr, nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &parameter, 1);
}

bool hook_game_present(std::uintptr_t base) {
    constexpr std::array<unsigned char, 12> original{
        0x44, 0x8b, 0xc7, 0x8b, 0x55, 0x97, 0x48, 0x8b, 0x01, 0xff, 0x50, 0x40};
    const auto rva = mod.hooks.d3d11_present;
    if (!mod.hooks.code.contains(rva, original.size()) || rva % sizeof(LONG64)) return false;
    const auto address = base + rva;
    auto* patch = reinterpret_cast<unsigned char*>(address);
    if (std::memcmp(patch, original.data(), original.size()) != 0) return false;

    // Replay the game's two argument loads, then tail-jump to the C++ wrapper.
    // The wrapper returns to the game's jump over the old COM dispatch.
    unsigned char relay_code[]{0x44, 0x8b, 0xc7, 0x8b, 0x55, 0x97,
                               0xff, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const auto wrapper = std::bit_cast<std::uintptr_t>(&present_from_game);
    std::memcpy(relay_code + 12, &wrapper, sizeof(wrapper));
    auto* relay = allocate_present_relay(address, sizeof(relay_code));
    if (!relay) return false;

    const auto displacement = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(relay)) -
                              static_cast<std::int64_t>(address + 5);
    DWORD protection = 0;
    std::memcpy(relay, relay_code, sizeof(relay_code));
    if (!std::in_range<std::int32_t>(displacement) ||
        !VirtualProtect(relay, sizeof(relay_code), PAGE_EXECUTE_READ, &protection) ||
        !FlushInstructionCache(GetCurrentProcess(), relay, sizeof(relay_code)) ||
        !VirtualProtect(patch, sizeof(LONG64), PAGE_EXECUTE_READWRITE, &protection)) {
        VirtualFree(relay, 0, MEM_RELEASE);
        return false;
    }

    // Publish an aligned call rel32, jmp short, and NOP in one write.
    std::array<unsigned char, sizeof(LONG64)> replacement{0xe8, 0, 0, 0, 0, 0xeb, 0x05, 0x90};
    const auto relative = static_cast<std::int32_t>(displacement);
    std::memcpy(replacement.data() + 1, &relative, sizeof(relative));
    LONG64 expected{};
    std::memcpy(&expected, original.data(), sizeof(expected));
    const bool installed = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(patch),
        std::bit_cast<LONG64>(replacement), expected) == expected;
    if (installed) FlushInstructionCache(GetCurrentProcess(), patch, replacement.size());
    DWORD unused = 0;
    VirtualProtect(patch, replacement.size(), protection, &unused);
    if (!installed) VirtualFree(relay, 0, MEM_RELEASE);
    return installed;
}

bool hook_dxgi(HINSTANCE module) {
    const wchar_t window_class[] = L"MotorTownVR.D3D11Probe";
    WNDCLASSW type{};
    type.hInstance = module;
    type.lpszClassName = window_class;
    type.lpfnWndProc = DefWindowProcW;
    if (!RegisterClassW(&type)) return false;
    const auto window = CreateWindowExW(0, window_class, L"", WS_POPUP, 0, 0, 64, 64,
                                         nullptr, nullptr, module, nullptr);
    if (!window) {
        UnregisterClassW(window_class, module);
        return false;
    }

    ComPtr<ID3D11Device> device;
    ComPtr<IDXGISwapChain> chain;
    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferDesc.Width = 64;
    description.BufferDesc.Height = 64;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.OutputWindow = window;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    HRESULT result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &description, &chain, &device, nullptr, nullptr);
    if (FAILED(result)) {
        description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            nullptr, 0, D3D11_SDK_VERSION, &description, chain.ReleaseAndGetAddressOf(),
            device.ReleaseAndGetAddressOf(), nullptr, nullptr);
    }

    bool hooked = false;
    if (SUCCEEDED(result)) {
        auto** table = *reinterpret_cast<void***>(chain.Get());
        original_present = std::bit_cast<Present>(table[8]);
        hooked = exchange_slot(&table[8], std::bit_cast<void*>(&present));

        if (hooked && mod.fullscreen_mirror) {
            original_set_fullscreen_state = std::bit_cast<SetFullscreenState>(table[10]);
            original_resize_target = std::bit_cast<ResizeTarget>(table[14]);
            const bool fullscreen_hooked = exchange_slot(&table[10], std::bit_cast<void*>(&set_fullscreen_state));
            const bool target_hooked = exchange_slot(&table[14], std::bit_cast<void*>(&resize_target));
            if (!fullscreen_hooked || !target_hooked) log_message("Could not keep DXGI display mode changes on the desktop mirror");

        }

        ComPtr<IDXGISwapChain1> chain1;
        if (hooked && SUCCEEDED(chain.As(&chain1))) {
            auto** table1 = *reinterpret_cast<void***>(chain1.Get());
            original_present1 = std::bit_cast<Present1>(table1[22]);
            exchange_slot(&table1[22], std::bit_cast<void*>(&present1));
        }
    } else {
        log_message("D3D11 swapchain probe failed", result);
    }

    chain.Reset();
    device.Reset();
    DestroyWindow(window);
    UnregisterClassW(window_class, module);
    return hooked;
}

DWORD WINAPI initialize(void* module) {
    const auto image = GetModuleHandleW(nullptr);
    const auto base = reinterpret_cast<std::uintptr_t>(image);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    wchar_t game_name[32768]{};
    const DWORD game_length = GetModuleFileNameW(image, game_name, static_cast<DWORD>(std::size(game_name)));
    if (game_length == 0 || game_length == std::size(game_name) ||
        _wcsicmp(std::filesystem::path(game_name).filename().c_str(), game::executable) != 0) return 1;

    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(static_cast<HMODULE>(module), path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length == std::size(path)) return 1;
    mod.directory = std::filesystem::path(path).parent_path();
    mod.game_base = base;
    const auto ini = mod.directory / L"MotorTownVR.ini";
    mod.tuned = settings::enabled(ini, L"Tuned", L"MOTORTOWN_VR_TUNED", false);
    mod.ao_history = settings::ao_history(ini);
    mod.world_ui_enabled = settings::enabled(ini, L"WorldUI", L"MOTORTOWN_VR_WORLD_UI", true);
    mod.fullscreen_mirror = settings::enabled(ini, L"FullscreenMirror", L"MOTORTOWN_VR_FULLSCREEN", true);
#ifdef MOTORTOWN_VR_DIAGNOSTICS
    mod.stereo_diagnostics_enabled = settings::enabled(ini, L"StereoDiagnostics", L"MOTORTOWN_VR_STEREO_DIAGNOSTICS", false);
    if (mod.stereo_diagnostics_enabled) mod.xr.enable_stereo_diagnostics();
#endif
    if (settings::enabled(ini, L"PipelinedFrameWait", L"MOTORTOWN_VR_PIPELINED_FRAME_WAIT", false))
        mod.xr.enable_pipelined_frame_wait();
    log_file = _wfopen((mod.directory / L"MotorTownVR.log").c_str(), L"w");
    const auto scale = settings::render_scale(ini);
    if (!scale) {
        log_message("Invalid RenderScale in MotorTownVR.ini");
        return 1;
    }
    mod.share_directional_shadows = settings::enabled(ini, L"ShareDirectionalShadows",
                                                     L"MOTORTOWN_VR_SHARE_DIRECTIONAL_SHADOWS", false);
    mod.reduce_shadow_overlap = GetPrivateProfileIntW(L"VR", L"ReduceShadowOverlap", 0, ini.c_str()) == 1;
    mod.disable_water_distance_field_shadows =
        GetPrivateProfileIntW(L"VR", L"DisableWaterDistanceFieldShadows", 0, ini.c_str()) == 1;
    mod.octree_culling = GetPrivateProfileIntW(L"VR", L"OctreeCulling", 0, ini.c_str()) == 1;
    mod.half_res_translucency = GetPrivateProfileIntW(L"VR", L"HalfResTranslucency", 0, ini.c_str()) == 1;

    game::Build build;
    try {
        build = game::resolve(game_name);
    } catch (const std::exception& error) {
        log_message(error.what());
        return 1;
    }
    if (build.failure) {
        log_message("Could not verify the Motor Town executable");
        log_message(build.failure);
        return 1;
    }
    if (nt->FileHeader.TimeDateStamp != build.stamp || nt->OptionalHeader.SizeOfImage != build.image_size) {
        log_message("The loaded executable differs from the verified Motor Town image");
        return 1;
    }
    mod.hooks = build.hooks;
    if (settings::enabled(ini, L"RenderAhead", L"MOTORTOWN_VR_RENDER_AHEAD", false)) {
        mod.render_ahead_requested = mod.hooks.game_frame_counter && mod.hooks.render_frame_counter;
        if (!mod.render_ahead_requested)
            log_message("Render ahead is unavailable for this executable's frame counter layout");
    }
    const auto size = mod.xr.prepare(mod.directory, *scale);
    if (!size.cx) {
        log_message("Could not determine the headset render resolution");
        mod.xr.close();
        return 1;
    }
    mod.render_width = static_cast<UINT>(size.cx);
    mod.render_height = static_cast<UINT>(size.cy);
    const bool wine = game::running_under_wine();
    if (!(wine ? hook_dxgi(static_cast<HINSTANCE>(module)) : hook_game_present(base))) {
        log_message("Could not attach the D3D11 presentation callbacks");
        mod.xr.close();
        return 1;
    }
    if (!hook_stereo(base)) {
        log_message("The loaded stereo vtable differs from the verified Motor Town image");
        mod.xr.close();
        return 1;
    }
    log_message(build.original_build ? "Verified Motor Town stereo hooks for Steam build 27623177" :
                                       "Verified Motor Town stereo hooks by signature");
    log_message("Motor Town native stereo and D3D11 callbacks installed");
    if (!wine) {
        log_message("Using Motor Town's D3D11 Present call for OpenXR submission");
        mod.game_present_ready.store(true, std::memory_order_release);
    }
    return 0;
}

}

void log_message(const char* message, long result) {
    if (log_file) {
        if (result) std::fprintf(log_file, "%s (%ld, 0x%08lx)\n", message, result, static_cast<unsigned long>(result));
        else std::fprintf(log_file, "%s\n", message);
        std::fflush(log_file);
    }
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        if (const auto worker = CreateThread(nullptr, 0, initialize, module, 0, nullptr)) CloseHandle(worker);
    }
    return TRUE;
}
