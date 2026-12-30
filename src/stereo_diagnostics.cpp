#include <windows.h>
#include <dxgi.h>

#include "log.hpp"
#include "stereo_diagnostics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {

constexpr std::uint64_t sample_interval_ms = 125;
constexpr std::uint64_t report_interval_ms = 1000;
constexpr std::uint64_t max_sample_gap_ms = 4 * sample_interval_ms;

bool supported_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

const char* resolve_name(StereoResolve resolve) {
    switch (resolve) {
    case StereoResolve::left_only: return "only left observed";
    case StereoResolve::native_stereo: return "native stereo";
    case StereoResolve::repaired_right: return "right-eye copy repaired";
    case StereoResolve::routed_right_copy: return "right-eye copy routed";
    case StereoResolve::separate_right: return "separate Unreal right-eye target";
    default: return "unobserved";
    }
}

}

bool StereoDiagnostics::queue_sample(ID3D11DeviceContext* context, ID3D11Texture2D* source, const Sample& sample) {
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    const UINT eye_width = desc.Width / 2;
    if (eye_width < columns * patch || desc.Height < rows * patch || desc.Width % 2 != 0 || desc.ArraySize != 1 ||
        desc.SampleDesc.Count != 1 || !supported_format(desc.Format)) return false;

    if (source_width_ != desc.Width || source_height_ != desc.Height || format_ != desc.Format) previous_.reset();
    if (!staging_ || format_ != desc.Format) {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        const D3D11_TEXTURE2D_DESC staging_desc{2 * columns * patch, rows * patch, 1, 1, desc.Format,
                                               {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, staging_.ReleaseAndGetAddressOf()))) return false;
        format_ = desc.Format;
    }
    source_width_ = desc.Width;
    source_height_ = desc.Height;

    // Sample small patches across each eye. Copying directly into staging also works with
    // backbuffers that can't be bound as shader inputs.
    for (UINT eye = 0; eye < 2; ++eye) {
        for (UINT row = 0; row < rows; ++row) {
            const UINT y = desc.Height * (row + 1) / (rows + 1) - patch / 2;
            for (UINT column = 0; column < columns; ++column) {
                const UINT x = eye * eye_width + eye_width * (2 * column + 1) / (2 * columns) - patch / 2;
                const D3D11_BOX region{x, y, 0, x + patch, y + patch, 1};
                context->CopySubresourceRegion(staging_.Get(), 0, (eye * columns + column) * patch, row * patch, 0,
                                               source, 0, &region);
            }
        }
    }
    pending_ = sample;
    return true;
}

void StereoDiagnostics::read_sample(ID3D11DeviceContext* context) {
    if (!pending_) return;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const auto result = context->Map(staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
    if (FAILED(result)) {
        if (!unavailable_logged_) log_message("Stereo diagnostic sample readback failed", result);
        unavailable_logged_ = true;
        pending_.reset();
        previous_.reset();
        return;
    }

    const bool ten_bit = format_ == DXGI_FORMAT_R10G10B10A2_UNORM;
    const auto* data = static_cast<const unsigned char*>(mapped.pData);
    for (UINT eye = 0; eye < 2; ++eye) {
        for (UINT tile = 0; tile < tiles; ++tile) {
            auto& average = pending_->eyes[eye][tile];
            const UINT x = (eye * columns + tile % columns) * patch;
            const UINT y = (tile / columns) * patch;
            for (UINT row = 0; row < patch; ++row) {
                const auto* pixels = data + (y + row) * mapped.RowPitch + x * sizeof(std::uint32_t);
                for (UINT column = 0; column < patch; ++column) {
                    std::uint32_t pixel;
                    std::memcpy(&pixel, pixels + column * sizeof(pixel), sizeof(pixel));
                    for (UINT channel = 0; channel < average.size(); ++channel) {
                        const UINT shift = ten_bit ? (2 + 10 * channel) : 8 * channel;
                        average[channel] += static_cast<int>((pixel >> shift) & 255U);
                    }
                }
            }
            for (auto& channel : average) channel /= patch * patch;
        }
    }
    context->Unmap(staging_.Get(), 0);
    dark_ = {};
    for (UINT eye = 0; eye < 2; ++eye) {
        dark_[eye] = static_cast<unsigned>(std::ranges::count_if(pending_->eyes[eye], [](const auto& color) {
            return std::ranges::max(color) <= 3;
        }));
    }
    compare(*pending_);
    if (verbose_logging_ && pending_->time >= next_pixel_report_) {
        report("Stereo eye sample", *pending_);
        next_pixel_report_ = pending_->time + report_interval_ms;
    }
    if (pending_->marker_frame) {
        char event[96]{};
        std::snprintf(event, sizeof(event), "F9 stereo pixel sample (marker frame %llu)",
                      static_cast<unsigned long long>(pending_->marker_frame));
        report(event, *pending_);
    }
    if (verbose_logging_ && dark_[0] + 5 <= tiles && dark_[1] == tiles && pending_->time >= next_dark_report_) {
        report("Possible black right eye", *pending_);
        next_dark_report_ = pending_->time + report_interval_ms;
        if (pending_->time >= next_trace_) {
            trace_requested_ = true;
            next_trace_ = pending_->time + 5000;
        }
    }
    previous_ = *pending_;
    pending_.reset();
}

void StereoDiagnostics::compare(const Sample& sample) {
    if (!previous_ || sample.time <= previous_->time || sample.time - previous_->time > max_sample_gap_ms) {
        comparison_frame_ = 0;
        changed_ = {};
        right_unchanged_ = 0;
        camera_speed_ = head_turn_ = 0;
        stale_samples_ = recovery_samples_ = 0;
        stale_ = false;
        identical_right_samples_ = live_right_samples_ = 0;
        return;
    }
    changed_ = {};
    right_unchanged_ = 0;
    for (UINT eye = 0; eye < 2; ++eye) {
        for (UINT tile = 0; tile < tiles; ++tile) {
            int delta = 0;
            for (UINT channel = 0; channel < sample.eyes[eye][tile].size(); ++channel) {
                delta += std::abs(sample.eyes[eye][tile][channel] - previous_->eyes[eye][tile][channel]);
            }
            if (delta >= 15) ++changed_[eye];
            if (eye == 1 && delta <= 5) ++right_unchanged_;
        }
    }
    comparison_frame_ = sample.frame;
    camera_speed_ = 0;
    head_turn_ = 0;
    if (sample.info.camera_meters && previous_->info.camera_meters) {
        const auto displacement = *sample.info.camera_meters - *previous_->info.camera_meters;
        camera_speed_ = std::hypot(displacement.x, displacement.y, displacement.z) * 1000 / (sample.time - previous_->time);
        const auto dot = std::abs(sample.info.head_rotation.dot(previous_->info.head_rotation));
        head_turn_ = 2 * std::acos(std::min(dot, 1.0)) / camera::degrees_to_radians;
    }

    const bool moving_left = (camera_speed_ >= 0.8 || head_turn_ >= 1.0) && changed_[0] >= 5;
    if (stale_right_eye_fallback_ && fallback_scene_ && previous_->frame >= fallback_first_frame_)
        update_right_eye_fallback(sample, moving_left);
    if (!verbose_logging_) return;

    // A single frozen patch or a brief disagreement can come from normal occlusion. Require
    // sustained asymmetry across several regions while the camera is moving.
    const bool suspect = moving_left && changed_[1] <= 3 && right_unchanged_ >= 9;
    if (!stale_) {
        stale_samples_ = suspect ? stale_samples_ + 1 : 0;
        if (stale_samples_ == 3) {
            stale_ = true;
            recovery_samples_ = 0;
            report("Possible stale right eye", sample);
            if (sample.time >= next_trace_) {
                trace_requested_ = true;
                next_trace_ = sample.time + 5000;
            }
        }
    } else {
        recovery_samples_ = changed_[1] >= 5 ? recovery_samples_ + 1 : 0;
        if (recovery_samples_ == 2) {
            stale_ = false;
            stale_samples_ = 0;
            report("Right-eye output is updating again", sample);
        }
    }
}

void StereoDiagnostics::set_left_for_both_eyes(bool enabled) {
    if (using_left_for_both_ == enabled) return;
    using_left_for_both_ = enabled;
    identical_right_samples_ = live_right_samples_ = 0;
    log_message(enabled ? "Right-eye image frozen. Temporarily submitting the live left view to both eyes" :
                          "Ended the temporary left-view fallback");
}

void StereoDiagnostics::update_right_eye_fallback(const Sample& sample, bool moving_left) {
    last_fallback_sample_ = sample.time;
    if (!using_left_for_both_) {
        const bool frozen = moving_left && sample.eyes[1] == previous_->eyes[1];
        identical_right_samples_ = frozen ? identical_right_samples_ + 1 : 0;
        if (identical_right_samples_ == 4) {
            frozen_right_ = sample.eyes[1];
            set_left_for_both_eyes(true);
        }
        return;
    }

    unsigned changed = 0;
    for (UINT tile = 0; tile < tiles; ++tile) {
        int delta = 0;
        for (std::size_t channel = 0; channel < frozen_right_[tile].size(); ++channel)
            delta += std::abs(sample.eyes[1][tile][channel] - frozen_right_[tile][channel]);
        if (delta >= 15) ++changed;
    }
    live_right_samples_ = changed >= 3 ? live_right_samples_ + 1 : 0;
    if (live_right_samples_ == 2) set_left_for_both_eyes(false);
}

void StereoDiagnostics::report(const char* event, const Sample& sample) const {
    char details[768]{};
    char location[100]{};
    if (sample.info.camera_meters) {
        const auto& position = *sample.info.camera_meters;
        std::snprintf(location, sizeof(location), ", world camera (%.1f, %.1f, %.1f) m",
                      position.x, position.y, position.z);
    }
    const auto head = camera::to_rotator(sample.info.head_rotation);
    std::array<std::uint32_t, 2> checksums{2166136261U, 2166136261U};
    for (UINT eye = 0; eye < 2; ++eye) {
        for (const auto& patch : sample.eyes[eye]) {
            for (const auto channel : patch) {
                checksums[eye] = (checksums[eye] ^ static_cast<std::uint32_t>(channel)) * 16777619U;
            }
        }
    }
    std::snprintf(details, sizeof(details),
                  "[%llu ms] %s at frame %llu (render %llu, resolve %s, masks rect/pose/projection %u/%u/%u, "
                  "eye copies L %u R %u, sampled RGB checksums L %08x R %08x). "
                  "Last pixel comparison frame %llu: changed patches L %u/%u R %u/%u, unchanged R %u/%u, "
                  "near-black patches L %u/%u R %u/%u, camera %.1f m/s, head turn %.1f degrees, "
                  "head yaw %.1f pitch %.1f%s",
                  static_cast<unsigned long long>(sample.time), event, static_cast<unsigned long long>(sample.frame),
                  static_cast<unsigned long long>(sample.info.render_frame), resolve_name(sample.info.resolve),
                  sample.info.eye_rects, sample.info.eye_poses, sample.info.eye_projections,
                  sample.info.backbuffer_copies[0], sample.info.backbuffer_copies[1], checksums[0], checksums[1],
                  static_cast<unsigned long long>(comparison_frame_), changed_[0], tiles, changed_[1], tiles,
                  right_unchanged_, tiles, dark_[0], tiles, dark_[1], tiles, camera_speed_, head_turn_,
                  head.yaw, head.pitch, location);
    log_message(details);
}

void StereoDiagnostics::report_scene(ID3D11Texture2D* source, const Sample& sample, bool ready) {
    const auto& info = sample.info;
    const bool lost = !source || !info.viewport;
    const bool was_lost = !last_scene_ || !last_viewport_;
    if (source != last_scene_ || info.viewport != last_viewport_) ++reference_changes_;
    last_scene_ = source;
    last_viewport_ = info.viewport;
    if (lost) ++missing_frames_;
    if (ready && !info.resolve_target) ++missing_resolve_targets_;
    if (info.resolve_target && info.resolve_target != source) ++mismatched_targets_;
    if (ready) ++ready_frames_;

    const bool transition = lost != was_lost && sample.time >= next_reference_report_;
    if (!transition && sample.time < next_scene_report_) return;
    D3D11_TEXTURE2D_DESC desc{};
    if (source) source->GetDesc(&desc);
    char message[512]{};
    std::snprintf(message, sizeof(message),
                  "[%llu ms] Scene %s (%s, game frame %llu, render frame %llu) viewport %p, resolve target %p, Slate scene %p "
                  "%ux%u DXGI %u, eye masks %u/%u/%u. Since last report: reference changes %u, missing frames %u, "
                  "missing resolve targets %u, resolve target mismatches %u, frames ready for OpenXR %u",
                  static_cast<unsigned long long>(sample.time), lost ? "reference missing" : "reference available",
                  info.scene_status ? info.scene_status : "no scene status",
                  static_cast<unsigned long long>(info.game_frame), static_cast<unsigned long long>(info.render_frame),
                  info.viewport, info.resolve_target, static_cast<void*>(source), desc.Width, desc.Height,
                  static_cast<unsigned>(desc.Format), info.eye_rects, info.eye_poses, info.eye_projections,
                  reference_changes_, missing_frames_, missing_resolve_targets_, mismatched_targets_, ready_frames_);
    log_message(message);
    next_scene_report_ = sample.time + report_interval_ms;
    next_reference_report_ = sample.time + 250;
    reference_changes_ = missing_frames_ = missing_resolve_targets_ = mismatched_targets_ = ready_frames_ = 0;
}

void StereoDiagnostics::update(ID3D11DeviceContext* context, ID3D11Texture2D* source, const StereoFrameInfo& frame, bool ready) {
    const auto now = GetTickCount64();
    Sample sample{now, ++frame_, frame};
    if (stale_right_eye_fallback_) {
        const auto* active_scene = ready ? source : nullptr;
        if (fallback_scene_ != active_scene || (using_left_for_both_ && now - last_fallback_sample_ > max_sample_gap_ms)) {
            set_left_for_both_eyes(false);
            identical_right_samples_ = live_right_samples_ = 0;
            fallback_first_frame_ = sample.frame;
            fallback_scene_ = active_scene;
        }
    }
    const bool marker = verbose_logging_ && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (marker && !marker_down_) {
        char message[128]{};
        std::snprintf(message, sizeof(message), "[%llu ms] F9 stereo glitch marker at frame %llu (render %llu)",
                      static_cast<unsigned long long>(now), static_cast<unsigned long long>(sample.frame),
                      static_cast<unsigned long long>(frame.render_frame));
        log_message(message);
        marker_frame_ = sample.frame;
        next_scene_report_ = 0;
    }
    marker_down_ = marker;
    if (verbose_logging_) report_scene(source, sample, ready);
    if (!context) return;
    read_sample(context);

    if (marker_frame_ && sample.frame - marker_frame_ > 6) marker_frame_ = 0;
    if (source && (verbose_logging_ || ready) && !pending_ && (marker_frame_ || now >= next_sample_)) {
        sample.marker_frame = marker_frame_;
        if (queue_sample(context, source, sample)) {
            marker_frame_ = 0;
            next_sample_ = now + sample_interval_ms;
        } else {
            if (!unavailable_logged_) log_message("Stereo diagnostic could not sample this backbuffer");
            unavailable_logged_ = true;
            next_sample_ = now + 1000;
        }
    }
}
