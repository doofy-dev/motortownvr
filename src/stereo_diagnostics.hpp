#pragma once

#include "camera.hpp"
#include "stereo_output.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <utility>

struct StereoFrameInfo {
    StereoResolve resolve;
    std::optional<camera::Vector> camera_meters;
    camera::Quaternion head_rotation{0, 0, 0, 1};
    unsigned eye_rects;
    unsigned eye_poses;
    unsigned eye_projections;
    std::array<unsigned, 2> backbuffer_copies{};
    std::uint64_t game_frame{};
    std::uint64_t render_frame{};
    const void* viewport{};
    const void* resolve_target{};
    const char* scene_status{};
};

class StereoDiagnostics {
public:
    StereoDiagnostics(bool verbose_logging = true, bool stale_right_eye_fallback = false)
        : verbose_logging_(verbose_logging), stale_right_eye_fallback_(stale_right_eye_fallback) {}

    void update(ID3D11DeviceContext* context, ID3D11Texture2D* source, const StereoFrameInfo& frame, bool ready);
    bool take_trace_request() { return std::exchange(trace_requested_, false); }
    bool use_left_for_both_eyes() const { return using_left_for_both_; }

private:
    static constexpr UINT columns = 5;
    static constexpr UINT rows = 3;
    static constexpr UINT patch = 8;
    static constexpr UINT tiles = columns * rows;
    using Color = std::array<int, 3>;

    struct Sample {
        std::uint64_t time;
        std::uint64_t frame;
        StereoFrameInfo info;
        std::array<std::array<Color, tiles>, 2> eyes{};
        std::uint64_t marker_frame{};
    };

    bool queue_sample(ID3D11DeviceContext* context, ID3D11Texture2D* source, const Sample& sample);
    void read_sample(ID3D11DeviceContext* context);
    void compare(const Sample& sample);
    void update_right_eye_fallback(const Sample& sample, bool moving_left);
    void set_left_for_both_eyes(bool enabled);
    void report(const char* event, const Sample& sample) const;
    void report_scene(ID3D11Texture2D* source, const Sample& sample, bool ready);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    UINT source_width_{}, source_height_{};
    std::optional<Sample> pending_;
    std::optional<Sample> previous_;
    const void* fallback_scene_{};
    std::uint64_t fallback_first_frame_{};
    std::uint64_t last_fallback_sample_{};
    std::array<Color, tiles> frozen_right_{};
    unsigned identical_right_samples_{};
    unsigned live_right_samples_{};
    bool verbose_logging_;
    bool stale_right_eye_fallback_;
    bool using_left_for_both_{};
    std::uint64_t frame_{};
    std::uint64_t next_sample_{};
    std::uint64_t next_pixel_report_{};
    std::uint64_t next_scene_report_{};
    std::uint64_t next_reference_report_{};
    std::uint64_t marker_frame_{};
    std::uint64_t next_dark_report_{};
    std::uint64_t next_trace_{};
    std::uint64_t comparison_frame_{};
    const void* last_viewport_{};
    const void* last_scene_{};
    unsigned reference_changes_{};
    unsigned missing_frames_{};
    unsigned missing_resolve_targets_{};
    unsigned mismatched_targets_{};
    unsigned ready_frames_{};
    std::array<unsigned, 2> changed_{};
    std::array<unsigned, 2> dark_{};
    unsigned right_unchanged_{};
    double camera_speed_{};
    double head_turn_{};
    unsigned stale_samples_{};
    unsigned recovery_samples_{};
    bool stale_{};
    bool marker_down_{};
    bool unavailable_logged_{};
    bool trace_requested_{};
};
