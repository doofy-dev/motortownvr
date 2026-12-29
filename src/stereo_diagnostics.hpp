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
    camera::Quaternion head_rotation;
    unsigned eye_rects;
    unsigned eye_poses;
    unsigned eye_projections;
    std::array<unsigned, 2> backbuffer_copies{};
};

class StereoDiagnostics {
public:
    void update(ID3D11DeviceContext* context, ID3D11Texture2D* source, const StereoFrameInfo& frame);
    bool take_trace_request() { return std::exchange(trace_requested_, false); }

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
    void report(const char* event, const Sample& sample) const;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    UINT source_width_{}, source_height_{};
    std::optional<Sample> pending_;
    std::optional<Sample> previous_;
    std::uint64_t frame_{};
    std::uint64_t next_sample_{};
    std::uint64_t marker_frame_{};
    std::uint64_t next_dark_report_{};
    std::uint64_t next_dark_trace_{};
    std::uint64_t comparison_frame_{};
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
