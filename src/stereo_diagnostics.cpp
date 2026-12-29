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
    if (pending_->marker_frame) {
        char event[96]{};
        std::snprintf(event, sizeof(event), "F9 stereo pixel sample (marker frame %llu)",
                      static_cast<unsigned long long>(pending_->marker_frame));
        report(event, *pending_);
    }
    if (dark_[0] + 5 <= tiles && dark_[1] == tiles && pending_->time >= next_dark_report_) {
        report("Possible black right eye", *pending_);
        next_dark_report_ = pending_->time + 1000;
        if (pending_->time >= next_dark_trace_) {
            trace_requested_ = true;
            next_dark_trace_ = pending_->time + 5000;
        }
    }
    previous_ = *pending_;
    pending_.reset();
}

void StereoDiagnostics::compare(const Sample& sample) {
    if (!previous_ || sample.time <= previous_->time || sample.time - previous_->time > 4 * sample_interval_ms) {
        comparison_frame_ = 0;
        changed_ = {};
        right_unchanged_ = 0;
        camera_speed_ = head_turn_ = 0;
        stale_samples_ = recovery_samples_ = 0;
        stale_ = false;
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

    // A single frozen patch or a brief disagreement can come from normal occlusion. Require
    // sustained asymmetry across several regions while the camera is moving.
    const bool suspect = (camera_speed_ >= 0.8 || head_turn_ >= 1.0) &&
                         changed_[0] >= 5 && changed_[1] <= 3 && right_unchanged_ >= 9;
    if (!stale_) {
        stale_samples_ = suspect ? stale_samples_ + 1 : 0;
        if (stale_samples_ == 3) {
            stale_ = true;
            recovery_samples_ = 0;
            report("Possible stale right eye", sample);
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

void StereoDiagnostics::report(const char* event, const Sample& sample) const {
    char details[620]{};
    char location[100]{};
    if (sample.info.camera_meters) {
        const auto& position = *sample.info.camera_meters;
        std::snprintf(location, sizeof(location), ", world camera (%.1f, %.1f, %.1f) m",
                      position.x, position.y, position.z);
    }
    const auto head = camera::to_rotator(sample.info.head_rotation);
    std::snprintf(details, sizeof(details),
                  "%s at frame %llu (resolve %s, masks rect/pose/projection %u/%u/%u, eye copies L %u R %u). "
                  "Last pixel comparison frame %llu: changed patches L %u/%u R %u/%u, unchanged R %u/%u, "
                  "near-black patches L %u/%u R %u/%u, camera %.1f m/s, head turn %.1f degrees, "
                  "head yaw %.1f pitch %.1f%s",
                  event, static_cast<unsigned long long>(sample.frame), resolve_name(sample.info.resolve),
                  sample.info.eye_rects, sample.info.eye_poses, sample.info.eye_projections,
                  sample.info.backbuffer_copies[0], sample.info.backbuffer_copies[1],
                  static_cast<unsigned long long>(comparison_frame_), changed_[0], tiles, changed_[1], tiles,
                  right_unchanged_, tiles, dark_[0], tiles, dark_[1], tiles, camera_speed_, head_turn_,
                  head.yaw, head.pitch, location);
    log_message(details);
}

void StereoDiagnostics::update(ID3D11DeviceContext* context, ID3D11Texture2D* source, const StereoFrameInfo& frame) {
    const auto now = GetTickCount64();
    Sample sample{now, ++frame_, frame};
    const bool marker = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    read_sample(context);
    if (marker && !marker_down_) {
        report("F9 stereo glitch marker", sample);
        marker_frame_ = sample.frame;
    }
    marker_down_ = marker;

    if (marker_frame_ && sample.frame - marker_frame_ > 6) marker_frame_ = 0;
    if (source && !pending_ && (marker_frame_ || now >= next_sample_)) {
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
