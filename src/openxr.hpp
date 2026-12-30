#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_NO_PROTOTYPES
#include <openxr.h>
#include <openxr_platform.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "stereo_blit.hpp"
#include "stereo_diagnostics.hpp"
#include "world_ui.hpp"

class OpenXR {
public:
    struct PreparedFrame {
        std::uint64_t serial{};
        XrFrameState state{};
        XrResult wait_result{};
        std::array<XrView, 2> views{};
        bool pose_valid{};
    };

    OpenXR();
    ~OpenXR();
    SIZE prepare(const std::filesystem::path& directory, double render_scale);
    bool initialize(IDXGISwapChain* desktop, bool retain_ui_on_missed_draws);
    void poll_events();
    const std::array<XrView, 2>* begin_frame();
    void enable_pipelined_frame_wait() { pipelined_frame_wait_ = true; }
    bool has_prepared_frame() const { return prepared_serial_ != 0; }
    HANDLE duplicate_frame_wait_handle() const;
    std::optional<PreparedFrame> prepare_frame();
    bool begin_prepared_frame(const PreparedFrame& prepared);
    bool capture_ui(ID3D11Texture2D* desktop, ID3D11Texture2D* scene);
    bool begin_slate_draw(ID3D11DeviceContext* context) { return ui_.begin_slate_draw(context); }
    void end_slate_draw(ID3D11DeviceContext* context) { ui_.end_slate_draw(context); }
    void discard_slate_draws() { ui_.discard_draws(); }
    void configure_stereo_monitoring(bool verbose_logging, bool stale_right_eye_fallback) {
        verbose_logging_ = verbose_logging;
        if (verbose_logging || stale_right_eye_fallback)
            stereo_diagnostics_.emplace(verbose_logging, stale_right_eye_fallback);
    }
    bool take_stereo_trace_request() { return stereo_diagnostics_ && stereo_diagnostics_->take_trace_request(); }
    void place_world_ui();
    void end_frame(ID3D11Texture2D* scene, bool rendered_both_eyes, const StereoFrameInfo* rendering = nullptr);
    void close();

private:
    struct FrameWait;
    struct RuntimeChecks {
        std::uint64_t next_report{};
        unsigned serial_waits{};
        unsigned background_waits{};
        unsigned background_not_ready{};
        unsigned wait_timeouts{};
        unsigned render_suppressed{};
        unsigned invalid_views{};
        unsigned scene_frames{};
        unsigned empty_frames{};
        unsigned new_panels{};
        unsigned reused_panels{};
        unsigned discarded_captures{};
        unsigned replayed_draws{};
        unsigned skipped_backgrounds{};
        unsigned state_failures{};
        WorldUi::CaptureDiagnostics last_capture;
    };
    OpenXR& operator=(OpenXR&&);

    template <class Function>
    bool load(const char* name, Function& function);
    std::optional<XrResult> wait_for_frame(XrFrameState& frame);
    bool begin_runtime_frame(XrResult waited);
    bool locate_frame_views(const XrFrameState& frame, std::array<XrView, 2>& views);
    void prefetch_frame();
    bool finish_session_stop();
    bool create_swapchain(const D3D11_TEXTURE2D_DESC& scene);
    bool copy_eyes(ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& description, bool use_left_for_both);
    bool create_ui_swapchain();
    bool copy_world_ui();
    void report_runtime_checks(bool present, bool present_ui, bool reused_ui);

    HMODULE loader_{};
    XrInstance instance_{};
    XrSession session_{};
    XrSpace space_{};
    XrSwapchain swapchain_{};
    XrSwapchain ui_swapchain_{};
    XrSystemId system_{};
    XrFrameState frame_{};
    std::unique_ptr<FrameWait> frame_wait_;
    std::uint64_t next_serial_{};
    std::uint64_t prepared_serial_{};
    std::array<XrView, 2> views_{};
    std::vector<XrSwapchainImageD3D11KHR> images_;
    std::optional<StereoBlit> blit_;
    std::optional<StereoDiagnostics> stereo_diagnostics_;
    std::uint64_t next_eye_log_{};
    RuntimeChecks runtime_checks_;
    WorldUi ui_;
    XrPosef ui_pose_{};
    std::uint32_t ui_width_{};
    std::uint32_t ui_height_{};
    bool ui_placed_{};
    bool ui_failed_{};
    bool ui_submitted_{};
    bool retain_ui_on_missed_draws_{};
    std::optional<XrTime> ui_image_time_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    HWND desktop_window_{};
    std::uint32_t desktop_width_{};
    std::uint32_t desktop_height_{};
    DXGI_FORMAT ui_desktop_format_{};
    DXGI_FORMAT scene_format_{};
    bool running_{};
    bool session_begun_{};
    bool end_session_pending_{};
    bool pipelined_frame_wait_{};
    bool in_frame_{};
    bool pose_valid_{};
    bool verbose_logging_{};
    bool submitted_{};
    bool warned_size_{};
    XrEnvironmentBlendMode blend_mode_{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};

    PFN_xrGetInstanceProcAddr get_proc_{};
    PFN_xrDestroyInstance destroy_instance_{};
    PFN_xrDestroySession destroy_session_{};
    PFN_xrCreateSwapchain create_swapchain_{};
    PFN_xrDestroySwapchain destroy_swapchain_{};
    PFN_xrEnumerateSwapchainFormats enumerate_formats_{};
    PFN_xrEnumerateSwapchainImages enumerate_images_{};
    PFN_xrDestroySpace destroy_space_{};
    PFN_xrPollEvent poll_event_{};
    PFN_xrBeginSession begin_session_{};
    PFN_xrEndSession end_session_{};
    PFN_xrWaitFrame wait_frame_{};
    PFN_xrBeginFrame begin_frame_{};
    PFN_xrEndFrame end_frame_{};
    PFN_xrLocateViews locate_views_{};
    PFN_xrAcquireSwapchainImage acquire_image_{};
    PFN_xrWaitSwapchainImage wait_image_{};
    PFN_xrReleaseSwapchainImage release_image_{};
};
