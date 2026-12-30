#include "openxr.hpp"
#include "log.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

using Microsoft::WRL::ComPtr;

namespace {

template <class T>
T xr_struct(XrStructureType type) {
    T value{};
    value.type = type;
    return value;
}

bool success(XrResult result, const char* operation) {
    if (XR_SUCCEEDED(result)) return true;
    log_message(operation, result);
    return false;
}

constexpr float ui_distance = 2.2F;
constexpr float ui_width_meters = 2.3F;
constexpr auto ui_image_max_age = std::chrono::nanoseconds(std::chrono::milliseconds(100)).count();

const char* session_state_name(XrSessionState state) {
    switch (state) {
    case XR_SESSION_STATE_IDLE: return "idle";
    case XR_SESSION_STATE_READY: return "ready";
    case XR_SESSION_STATE_SYNCHRONIZED: return "synchronized";
    case XR_SESSION_STATE_VISIBLE: return "visible";
    case XR_SESSION_STATE_FOCUSED: return "focused";
    case XR_SESSION_STATE_STOPPING: return "stopping";
    case XR_SESSION_STATE_LOSS_PENDING: return "loss pending";
    case XR_SESSION_STATE_EXITING: return "exiting";
    default: return "unknown";
    }
}

}

struct OpenXR::FrameWait {
    struct Handle {
        HANDLE value{};
        ~Handle() { if (value) CloseHandle(value); }
    };

    FrameWait(XrSession session, PFN_xrWaitFrame wait) : session(session), wait(wait) {}

    bool start() {
        stop_event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        request_event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ready_event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_event.value || !request_event.value || !ready_event.value) return false;
        worker.value = CreateThread(nullptr, 0, run, this, 0, nullptr);
        return worker.value != nullptr;
    }

    bool request() {
        pending = ResetEvent(ready_event.value) && SetEvent(request_event.value);
        return pending;
    }

    std::optional<XrResult> take(XrFrameState& output) {
        const auto status = WaitForSingleObject(ready_event.value, 60);
        if (status == WAIT_TIMEOUT) return std::nullopt;
        if (status != WAIT_OBJECT_0) return XR_ERROR_RUNTIME_FAILURE;

        pending = false;
        output = state;
        return result;
    }

    void stop() {
        stopping = true;
        SetEvent(stop_event.value);
    }

    bool finished() const { return WaitForSingleObject(worker.value, 0) == WAIT_OBJECT_0; }
    void join() const { WaitForSingleObject(worker.value, INFINITE); }

    // The session owner joins this worker before destroying the session. Handle
    // destruction itself never waits, including during DLL process shutdown.
    static DWORD WINAPI run(void* argument) {
        auto& self = *static_cast<FrameWait*>(argument);
        const HANDLE events[]{self.stop_event.value, self.request_event.value};
        const auto info = xr_struct<XrFrameWaitInfo>(XR_TYPE_FRAME_WAIT_INFO);
        while (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
            self.state = xr_struct<XrFrameState>(XR_TYPE_FRAME_STATE);
            self.result = self.wait(self.session, &info, &self.state);
            SetEvent(self.ready_event.value);
        }
        return 0;
    }

    XrSession session;
    PFN_xrWaitFrame wait;
    Handle stop_event, request_event, ready_event, worker;
    XrFrameState state{};
    XrResult result{XR_SUCCESS};
    bool pending{};
    bool stopping{};
};

OpenXR::OpenXR() = default;
OpenXR::~OpenXR() = default;
OpenXR& OpenXR::operator=(OpenXR&&) = default;

template <class Function>
bool OpenXR::load(const char* name, Function& function) {
    PFN_xrVoidFunction address = nullptr;
    if (!success(get_proc_(instance_, name, &address), name) || !address) return false;
    function = std::bit_cast<Function>(address);
    return true;
}

SIZE OpenXR::prepare(const std::filesystem::path& directory, double render_scale) {
    loader_ = LoadLibraryExW((directory / L"openxr_loader.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader_) {
        log_message("Could not load openxr_loader.dll", GetLastError());
        return {};
    }
    get_proc_ = std::bit_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(loader_, "xrGetInstanceProcAddr"));
    PFN_xrCreateInstance create_instance{};
    if (!get_proc_ || !load("xrCreateInstance", create_instance)) return {};

    auto info = xr_struct<XrInstanceCreateInfo>(XR_TYPE_INSTANCE_CREATE_INFO);
    std::strcpy(info.applicationInfo.applicationName, "Motor Town VR");
    info.applicationInfo.applicationVersion = 1;
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    const char* extensions[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = extensions;
    if (!success(create_instance(&info, &instance_), "xrCreateInstance (D3D11)")) return {};

    PFN_xrGetSystem get_system{};
    PFN_xrGetSystemProperties get_properties{};
    PFN_xrEnumerateViewConfigurationViews enumerate_views{};
    if (!load("xrDestroyInstance", destroy_instance_) || !load("xrGetSystem", get_system) ||
        !load("xrGetSystemProperties", get_properties) || !load("xrEnumerateViewConfigurationViews", enumerate_views)) return {};

    auto system_info = xr_struct<XrSystemGetInfo>(XR_TYPE_SYSTEM_GET_INFO);
    system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!success(get_system(instance_, &system_info, &system_), "xrGetSystem (headset)")) return {};

    auto properties = xr_struct<XrSystemProperties>(XR_TYPE_SYSTEM_PROPERTIES);
    if (!success(get_properties(instance_, system_, &properties), "xrGetSystemProperties")) return {};
    if (verbose_logging_) {
        PFN_xrGetInstanceProperties get_instance_properties{};
        auto runtime = xr_struct<XrInstanceProperties>(XR_TYPE_INSTANCE_PROPERTIES);
        if (load("xrGetInstanceProperties", get_instance_properties) &&
            success(get_instance_properties(instance_, &runtime), "xrGetInstanceProperties")) {
            char details[384]{};
            std::snprintf(details, sizeof(details), "OpenXR runtime %s %u.%u.%u, system %s", runtime.runtimeName,
                          static_cast<unsigned>(XR_VERSION_MAJOR(runtime.runtimeVersion)),
                          static_cast<unsigned>(XR_VERSION_MINOR(runtime.runtimeVersion)),
                          static_cast<unsigned>(XR_VERSION_PATCH(runtime.runtimeVersion)), properties.systemName);
            log_message(details);
        }
    }
    std::array<XrViewConfigurationView, 2> views{};
    views.fill(xr_struct<XrViewConfigurationView>(XR_TYPE_VIEW_CONFIGURATION_VIEW));
    std::uint32_t count = 0;
    constexpr auto stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    if (!success(enumerate_views(instance_, system_, stereo, static_cast<std::uint32_t>(views.size()), &count, views.data()),
                 "xrEnumerateViewConfigurationViews") || count != views.size()) return {};

    // Both eyes share a double-wide D3D11 texture and an OpenXR array swapchain.
    const auto recommended_width = std::max(views[0].recommendedImageRectWidth, views[1].recommendedImageRectWidth);
    const auto recommended_height = std::max(views[0].recommendedImageRectHeight, views[1].recommendedImageRectHeight);
    const auto max_width = std::min({views[0].maxImageRectWidth, views[1].maxImageRectWidth,
                                    properties.graphicsProperties.maxSwapchainImageWidth, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2U});
    const auto max_height = std::min({views[0].maxImageRectHeight, views[1].maxImageRectHeight,
                                     properties.graphicsProperties.maxSwapchainImageHeight, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION + 0U});
    if (!recommended_width || !recommended_height || !max_width || !max_height) return {};
    const double scale = std::min({render_scale, static_cast<double>(max_width) / recommended_width,
                                   static_cast<double>(max_height) / recommended_height});
    const auto width = std::clamp(std::lround(recommended_width * scale), 1L, static_cast<long>(max_width));
    const auto height = std::clamp(std::lround(recommended_height * scale), 1L, static_cast<long>(max_height));
    char details[180];
    std::snprintf(details, sizeof(details), "OpenXR recommends %u x %u per eye. RenderScale %.3g selects %ld x %ld per eye",
                  recommended_width, recommended_height, render_scale, width, height);
    log_message(details);
    return {width * 2, height};
}

bool OpenXR::initialize(IDXGISwapChain* desktop, bool retain_ui_on_missed_draws) {
    retain_ui_on_missed_draws_ = retain_ui_on_missed_draws;
    if (!instance_ || !system_) return false;
    PFN_xrGetD3D11GraphicsRequirementsKHR graphics_requirements{};
    PFN_xrCreateSession create_session{};
    PFN_xrCreateReferenceSpace create_space{};
    PFN_xrEnumerateEnvironmentBlendModes enumerate_blend_modes{};
    if (!load("xrGetD3D11GraphicsRequirementsKHR", graphics_requirements) ||
        !load("xrCreateSession", create_session) || !load("xrDestroySession", destroy_session_) ||
        !load("xrCreateReferenceSpace", create_space) || !load("xrDestroySpace", destroy_space_) ||
        !load("xrEnumerateEnvironmentBlendModes", enumerate_blend_modes) ||
        !load("xrEnumerateSwapchainFormats", enumerate_formats_) ||
        !load("xrCreateSwapchain", create_swapchain_) || !load("xrDestroySwapchain", destroy_swapchain_) ||
        !load("xrEnumerateSwapchainImages", enumerate_images_) || !load("xrPollEvent", poll_event_) ||
        !load("xrBeginSession", begin_session_) || !load("xrEndSession", end_session_) ||
        !load("xrWaitFrame", wait_frame_) || !load("xrBeginFrame", begin_frame_) ||
        !load("xrEndFrame", end_frame_) || !load("xrLocateViews", locate_views_) ||
        !load("xrAcquireSwapchainImage", acquire_image_) || !load("xrWaitSwapchainImage", wait_image_) ||
        !load("xrReleaseSwapchainImage", release_image_)) return false;

    auto requirements = xr_struct<XrGraphicsRequirementsD3D11KHR>(XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR);
    if (!success(graphics_requirements(instance_, system_, &requirements), "xrGetD3D11GraphicsRequirementsKHR")) return false;
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapter_info{};
    if (FAILED(desktop->GetDevice(IID_PPV_ARGS(device_.ReleaseAndGetAddressOf()))) ||
        FAILED(device_.As(&dxgi_device)) || FAILED(dxgi_device->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&adapter_info))) return false;
    if (std::memcmp(&requirements.adapterLuid, &adapter_info.AdapterLuid, sizeof(LUID)) != 0 ||
        device_->GetFeatureLevel() < requirements.minFeatureLevel) {
        log_message("The game D3D11 device does not match the OpenXR runtime requirements");
        return false;
    }
    device_->GetImmediateContext(&context_);
    DXGI_SWAP_CHAIN_DESC desktop_desc{};
    if (SUCCEEDED(desktop->GetDesc(&desktop_desc))) {
        desktop_window_ = desktop_desc.OutputWindow;
    }

    std::uint32_t count = 0;
    constexpr auto stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    if (!success(enumerate_blend_modes(instance_, system_, stereo, 0, &count, nullptr), "xrEnumerateEnvironmentBlendModes") ||
        count == 0) return false;
    std::vector<XrEnvironmentBlendMode> modes(count);
    if (!success(enumerate_blend_modes(instance_, system_, stereo, count, &count, modes.data()), "xrEnumerateEnvironmentBlendModes")) return false;
    if (std::ranges::find(modes, XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == modes.end()) {
        log_message("OpenXR runtime does not offer opaque stereo presentation");
        return false;
    }

    auto binding = xr_struct<XrGraphicsBindingD3D11KHR>(XR_TYPE_GRAPHICS_BINDING_D3D11_KHR);
    binding.device = device_.Get();
    auto session_info = xr_struct<XrSessionCreateInfo>(XR_TYPE_SESSION_CREATE_INFO);
    session_info.next = &binding;
    session_info.systemId = system_;
    if (!success(create_session(instance_, &session_info, &session_), "xrCreateSession")) return false;

    auto space_info = xr_struct<XrReferenceSpaceCreateInfo>(XR_TYPE_REFERENCE_SPACE_CREATE_INFO);
    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space_info.poseInReferenceSpace.orientation.w = 1;
    if (!success(create_space(session_, &space_info, &space_), "xrCreateReferenceSpace")) return false;
    log_message("OpenXR D3D11 session created");
    return true;
}

bool OpenXR::finish_session_stop() {
    if (frame_wait_ && frame_wait_->stopping) {
        if (!frame_wait_->finished()) return false;
        frame_wait_.reset();
    }
    if (end_session_pending_) {
        success(end_session_(session_), "xrEndSession");
        end_session_pending_ = false;
        session_begun_ = false;
    }
    return true;
}

void OpenXR::poll_events() {
    if (!session_ || in_frame_) return;
    if (!running_) {
        prepared_serial_ = 0;
        if (frame_wait_ && !frame_wait_->stopping) frame_wait_->stop();
    }
    if (!finish_session_stop()) return;

    auto event = xr_struct<XrEventDataBuffer>(XR_TYPE_EVENT_DATA_BUFFER);
    while (poll_event_(instance_, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (verbose_logging_ && change.session == session_) {
                char message[96]{};
                std::snprintf(message, sizeof(message), "OpenXR session state %s", session_state_name(change.state));
                log_message(message);
            }
            if (change.session == session_ && change.state == XR_SESSION_STATE_READY) {
                ui_image_time_.reset();
                auto info = xr_struct<XrSessionBeginInfo>(XR_TYPE_SESSION_BEGIN_INFO);
                info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                session_begun_ = running_ = success(begin_session_(session_, &info), "xrBeginSession");
            } else if (change.session == session_ && change.state == XR_SESSION_STATE_STOPPING) {
                running_ = false;
                prepared_serial_ = 0;
                end_session_pending_ = session_begun_;
                if (frame_wait_) frame_wait_->stop();
                if (!finish_session_stop()) return;
            } else if (change.session == session_ && (change.state == XR_SESSION_STATE_EXITING ||
                       change.state == XR_SESSION_STATE_LOSS_PENDING)) {
                running_ = false;
                prepared_serial_ = 0;
                if (frame_wait_) frame_wait_->stop();
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            if (verbose_logging_) log_message("OpenXR instance loss pending");
            running_ = false;
            prepared_serial_ = 0;
            if (frame_wait_) frame_wait_->stop();
        }
        event = xr_struct<XrEventDataBuffer>(XR_TYPE_EVENT_DATA_BUFFER);
    }
}

HANDLE OpenXR::duplicate_frame_wait_handle() const {
    HANDLE ready{};
    if (frame_wait_ && frame_wait_->pending) {
        const auto process = GetCurrentProcess();
        DuplicateHandle(process, frame_wait_->ready_event.value, process, &ready, SYNCHRONIZE, FALSE, 0);
    }
    return ready;
}

std::optional<XrResult> OpenXR::wait_for_frame(XrFrameState& frame) {
    if (frame_wait_ && frame_wait_->pending) {
        if (verbose_logging_) {
            ++runtime_checks_.background_waits;
            if (WaitForSingleObject(frame_wait_->ready_event.value, 0) != WAIT_OBJECT_0)
                ++runtime_checks_.background_not_ready;
        }
        const auto result = frame_wait_->take(frame);
        if (verbose_logging_ && !result) ++runtime_checks_.wait_timeouts;
        return result;
    }
    if (verbose_logging_) ++runtime_checks_.serial_waits;
    frame = xr_struct<XrFrameState>(XR_TYPE_FRAME_STATE);
    const auto wait = xr_struct<XrFrameWaitInfo>(XR_TYPE_FRAME_WAIT_INFO);
    return wait_frame_(session_, &wait, &frame);
}

void OpenXR::prefetch_frame() {
    if (!pipelined_frame_wait_) return;
    if (!frame_wait_) {
        std::unique_ptr<FrameWait> worker(new (std::nothrow) FrameWait(session_, wait_frame_));
        if (!worker || !worker->start()) {
            pipelined_frame_wait_ = false;
            log_message("Could not start the background OpenXR frame wait", worker ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY);
            return;
        }
        frame_wait_ = std::move(worker);
        log_message("Pipelined OpenXR frame wait active");
    }
    if (!frame_wait_->request()) {
        pipelined_frame_wait_ = false;
        log_message("Could not request the next OpenXR frame in the background", GetLastError());
        frame_wait_->stop();
    }
}

bool OpenXR::begin_runtime_frame(XrResult waited) {
    const auto begin = xr_struct<XrFrameBeginInfo>(XR_TYPE_FRAME_BEGIN_INFO);
    const auto begun = begin_frame_(session_, &begin);
    if (!success(begun, "xrBeginFrame")) {
        running_ = false;
        return false;
    }
    in_frame_ = true;
    pose_valid_ = false;
    // Only the wait for frame N+1 overlaps frame N. Poses and submission
    // continue to use frame N's prediction on the existing frame path.
    if (waited != XR_SESSION_LOSS_PENDING && begun != XR_SESSION_LOSS_PENDING) prefetch_frame();
    return true;
}

bool OpenXR::locate_frame_views(const XrFrameState& frame, std::array<XrView, 2>& views) {
    if (!frame.shouldRender) {
        if (verbose_logging_) ++runtime_checks_.render_suppressed;
        return false;
    }
    auto locate = xr_struct<XrViewLocateInfo>(XR_TYPE_VIEW_LOCATE_INFO);
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = frame.predictedDisplayTime;
    locate.space = space_;
    auto state = xr_struct<XrViewState>(XR_TYPE_VIEW_STATE);
    views.fill(xr_struct<XrView>(XR_TYPE_VIEW));
    std::uint32_t count = 0;
    constexpr auto valid = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    const bool ready = success(locate_views_(session_, &locate, &state, 2, &count, views.data()), "xrLocateViews") &&
                       count == views.size() && (state.viewStateFlags & valid) == valid;
    if (verbose_logging_ && !ready) ++runtime_checks_.invalid_views;
    return ready;
}

const std::array<XrView, 2>* OpenXR::begin_frame() {
    if (!running_ || in_frame_ || prepared_serial_) return nullptr;
    const auto waited = wait_for_frame(frame_);
    if (!waited) return nullptr;
    if (!success(*waited, "xrWaitFrame")) {
        running_ = false;
        return nullptr;
    }
    if (!begin_runtime_frame(*waited)) return nullptr;
    pose_valid_ = locate_frame_views(frame_, views_);
    return pose_valid_ ? &views_ : nullptr;
}

std::optional<OpenXR::PreparedFrame> OpenXR::prepare_frame() {
    if (!running_ || prepared_serial_) return std::nullopt;
    PreparedFrame prepared;
    const auto waited = wait_for_frame(prepared.state);
    if (!waited) return std::nullopt;
    if (!success(*waited, "xrWaitFrame")) {
        running_ = false;
        return std::nullopt;
    }
    prepared.serial = prepared_serial_ = ++next_serial_;
    prepared.wait_result = *waited;
    prepared.pose_valid = locate_frame_views(prepared.state, prepared.views);
    return prepared;
}

bool OpenXR::begin_prepared_frame(const PreparedFrame& prepared) {
    if (!running_ || in_frame_ || !prepared.serial || prepared.serial != prepared_serial_) return false;
    prepared_serial_ = 0;
    frame_ = prepared.state;
    if (!begin_runtime_frame(prepared.wait_result)) return false;
    views_ = prepared.views;
    pose_valid_ = prepared.pose_valid;
    return true;
}

bool OpenXR::capture_ui(ID3D11Texture2D* desktop, ID3D11Texture2D* scene) {
    if (!in_frame_ || !pose_valid_ || ui_failed_) return false;
    if (ui_.has_capture()) return true;
    D3D11_TEXTURE2D_DESC description{};
    desktop->GetDesc(&description);
    if (description.Width != desktop_width_ || description.Height != desktop_height_ || description.Format != ui_desktop_format_) {
        ui_ = {};
        if (verbose_logging_) {
            ui_.enable_verbose_logging();
            char details[144]{};
            std::snprintf(details, sizeof(details), "Slate backbuffer changed from %ux%u DXGI %u to %ux%u DXGI %u",
                          desktop_width_, desktop_height_, static_cast<unsigned>(ui_desktop_format_),
                          description.Width, description.Height, static_cast<unsigned>(description.Format));
            log_message(details);
        }
        if (ui_swapchain_) destroy_swapchain_(ui_swapchain_);
        ui_swapchain_ = {};
        ui_image_time_.reset();
        desktop_width_ = description.Width;
        desktop_height_ = description.Height;
        ui_desktop_format_ = description.Format;
    }

    const auto result = ui_.capture(device_.Get(), context_.Get(), desktop, scene);
    if (FAILED(result)) {
        log_message("Could not prepare the native desktop UI target", result);
        ui_failed_ = true;
    }
    return SUCCEEDED(result);
}

void OpenXR::place_world_ui() {
    if (!pose_valid_) return;
    const auto& left = views_[0].pose;
    const auto& right = views_[1].pose;
    const auto& orientation = left.orientation;
    const auto forward_x = -2.0F * (orientation.x * orientation.z + orientation.w * orientation.y);
    const auto forward_z = 2.0F * (orientation.x * orientation.x + orientation.y * orientation.y) - 1.0F;
    const auto heading = std::atan2(-forward_x, -forward_z);
    ui_pose_.orientation = {0, std::sin(heading * 0.5F), 0, std::cos(heading * 0.5F)};
    ui_pose_.position = {(left.position.x + right.position.x) * 0.5F - std::sin(heading) * ui_distance,
                         (left.position.y + right.position.y) * 0.5F - 0.10F,
                         (left.position.z + right.position.z) * 0.5F - std::cos(heading) * ui_distance};
    ui_placed_ = true;
    if (verbose_logging_) {
        char details[144]{};
        std::snprintf(details, sizeof(details), "World-space UI anchor set to (%.3f, %.3f, %.3f) m in tracking space",
                      ui_pose_.position.x, ui_pose_.position.y, ui_pose_.position.z);
        log_message(details);
    }
}

bool OpenXR::create_ui_swapchain() {
    std::uint32_t count = 0;
    if (!success(enumerate_formats_(session_, 0, &count, nullptr), "xrEnumerateSwapchainFormats (UI)")) return false;
    std::vector<std::int64_t> formats(count);
    if (!success(enumerate_formats_(session_, count, &count, formats.data()), "xrEnumerateSwapchainFormats (UI)")) return false;

    constexpr DXGI_FORMAT candidates[]{DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                       DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       DXGI_FORMAT_B8G8R8A8_UNORM};
    const auto selected = std::ranges::find_if(candidates, [&formats](DXGI_FORMAT format) {
        return std::ranges::find(formats, format) != formats.end();
    });
    if (selected == std::end(candidates)) {
        log_message("No alpha-capable OpenXR swapchain format for the world-space UI");
        return false;
    }

    auto info = xr_struct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = *selected;
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = std::min(desktop_width_, 2048U);
    info.height = std::max(1U, desktop_height_ * info.width / desktop_width_);
    if (!success(create_swapchain_(session_, &info, &ui_swapchain_), "xrCreateSwapchain (UI)")) return false;

    if (!success(enumerate_images_(ui_swapchain_, 0, &count, nullptr), "xrEnumerateSwapchainImages (UI)") || count == 0) return false;
    std::vector<XrSwapchainImageD3D11KHR> images(count, xr_struct<XrSwapchainImageD3D11KHR>(XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR));
    if (!success(enumerate_images_(ui_swapchain_, count, &count,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())), "xrEnumerateSwapchainImages (UI)")) return false;

    const auto result = ui_.initialize_panel(device_.Get(), info.width, info.height);
    if (FAILED(result)) {
        log_message("Could not initialize the world-space UI shader", result);
        return false;
    }
    for (const auto& image : images) {
        const auto view_result = ui_.add_target(image.texture, *selected);
        if (FAILED(view_result)) {
            log_message("Could not create an OpenXR UI render target", view_result);
            return false;
        }
    }
    ui_width_ = info.width;
    ui_height_ = info.height;
    return true;
}

bool OpenXR::copy_world_ui() {
    if (!ui_swapchain_ && !create_ui_swapchain()) return false;
    if (!ui_placed_) place_world_ui();

    const auto acquire = xr_struct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    auto wait = xr_struct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    const auto release = xr_struct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    wait.timeout = XR_INFINITE_DURATION;
    std::uint32_t index = 0;
    if (!success(acquire_image_(ui_swapchain_, &acquire, &index), "xrAcquireSwapchainImage (UI)") ||
        !success(wait_image_(ui_swapchain_, &wait), "xrWaitSwapchainImage (UI)")) return false;

    const auto rendered = ui_.draw(context_.Get(), index, desktop_window_);
    if (FAILED(rendered)) log_message("Could not draw the world-space UI panel", rendered);
    return success(release_image_(ui_swapchain_, &release), "xrReleaseSwapchainImage (UI)") && SUCCEEDED(rendered);
}

bool OpenXR::create_swapchain(const D3D11_TEXTURE2D_DESC& scene) {
    std::uint32_t count = 0;
    if (!success(enumerate_formats_(session_, 0, &count, nullptr), "xrEnumerateSwapchainFormats")) return false;
    std::vector<std::int64_t> formats(count);
    if (!success(enumerate_formats_(session_, count, &count, formats.data()), "xrEnumerateSwapchainFormats")) return false;

    const auto format = select_stereo_format(scene.Format, formats);
    if (format.target == DXGI_FORMAT_UNKNOWN) {
        log_message("No supported OpenXR swapchain format for the stereo scene", scene.Format);
        return false;
    }

    auto info = xr_struct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    if (!format.convert) info.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    info.format = format.target;
    info.sampleCount = 1;
    info.width = scene.Width / 2;
    info.height = scene.Height;
    info.faceCount = 1;
    info.arraySize = 2;
    info.mipCount = 1;
    if (!success(create_swapchain_(session_, &info, &swapchain_), "xrCreateSwapchain")) return false;

    if (!success(enumerate_images_(swapchain_, 0, &count, nullptr), "xrEnumerateSwapchainImages") || count == 0) return false;
    images_.assign(count, xr_struct<XrSwapchainImageD3D11KHR>(XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR));
    if (!success(enumerate_images_(swapchain_, count, &count,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data())), "xrEnumerateSwapchainImages")) return false;

    if (format.convert) {
        blit_.emplace();
        const auto result = blit_->initialize(device_.Get(), scene);
        if (FAILED(result)) {
            log_message("Could not initialize the OpenXR stereo format converter", result);
            return false;
        }
        for (const auto& image : images_) {
            const auto view_result = blit_->add_target(image.texture, format.target);
            if (FAILED(view_result)) {
                log_message("Could not create an OpenXR stereo conversion target", view_result);
                return false;
            }
        }
    }

    width_ = info.width;
    height_ = info.height;
    scene_format_ = scene.Format;
    char details[144]{};
    std::snprintf(details, sizeof(details), "OpenXR swapchain %u x %u per eye (DXGI %u to %u, %s)",
                  width_, height_, static_cast<unsigned>(scene.Format), static_cast<unsigned>(format.target),
                  format.convert ? "GPU conversion" : "direct copy");
    log_message(details);
    return true;
}

bool OpenXR::copy_eyes(ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& description, bool use_left_for_both) {
    if (description.Width < 2 || description.Width % 2 != 0 || description.SampleDesc.Count != 1) return false;
    if (swapchain_ && (width_ != description.Width / 2 || height_ != description.Height ||
                       scene_format_ != description.Format)) {
        if (!warned_size_) log_message("The stereo scene texture changed size or format");
        warned_size_ = true;
        return false;
    }
    if (!swapchain_ && !create_swapchain(description)) {
        running_ = false;
        return false;
    }

    const auto acquire = xr_struct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    auto wait = xr_struct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    const auto release = xr_struct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    wait.timeout = XR_INFINITE_DURATION;
    std::uint32_t index = 0;
    if (!success(acquire_image_(swapchain_, &acquire, &index), "xrAcquireSwapchainImage") ||
        !success(wait_image_(swapchain_, &wait), "xrWaitSwapchainImage")) {
        running_ = false;
        return false;
    }
    bool copied = index < images_.size() && images_[index].texture;
    if (copied && blit_) {
        const auto result = blit_->draw(context_.Get(), source, index, use_left_for_both);
        if (FAILED(result)) {
            log_message("OpenXR stereo format conversion failed", result);
            running_ = false;
            copied = false;
        }
    } else if (copied) {
        for (UINT eye = 0; eye < 2; ++eye) {
            const UINT x = use_left_for_both ? 0 : eye * width_;
            const D3D11_BOX region{x, 0, 0, x + width_, height_, 1};
            context_->CopySubresourceRegion(images_[index].texture, D3D11CalcSubresource(0, eye, 1),
                                            0, 0, 0, source, 0, &region);
        }
    }
    if (copied && verbose_logging_) {
        const auto now = GetTickCount64();
        if (now >= next_eye_log_) {
            auto* image = images_[index].texture;
            D3D11_TEXTURE2D_DESC target{};
            image->GetDesc(&target);
            char details[384]{};
            std::snprintf(details, sizeof(details),
                          "[%llu ms] OpenXR eye copy from scene %p (L x=0, R x=%u, %ux%u per eye, DXGI %u) "
                          "to image %u texture %p (L slice 0, R slice 1, %ux%u, %u slices, DXGI %u) via %s",
                          static_cast<unsigned long long>(now), static_cast<void*>(source), use_left_for_both ? 0U : width_, width_, height_,
                          static_cast<unsigned>(description.Format), index, static_cast<void*>(image), target.Width,
                          target.Height, target.ArraySize, static_cast<unsigned>(target.Format), blit_ ? "GPU conversion" : "direct copy");
            log_message(details);
            next_eye_log_ = now + 1000;
        }
    }
    return success(release_image_(swapchain_, &release), "xrReleaseSwapchainImage") && copied;
}

void OpenXR::report_runtime_checks(bool present, bool present_ui, bool reused_ui) {
    auto& checks = runtime_checks_;
    if (present) ++checks.scene_frames;
    else ++checks.empty_frames;
    if (reused_ui) ++checks.reused_panels;
    else if (present_ui) ++checks.new_panels;

    if (ui_.has_capture()) {
        const auto& capture = ui_.diagnostics();
        checks.last_capture = capture;
        checks.replayed_draws += capture.replayed;
        checks.skipped_backgrounds += capture.background_skipped;
        checks.state_failures += capture.state_failures;
        if (capture.discarded) ++checks.discarded_captures;
    }
    const auto now = GetTickCount64();
    if (now < checks.next_report) return;
    char details[384]{};
    std::snprintf(details, sizeof(details),
                  "OpenXR pacing: pipelined wait requested %d, worker pending %d, serial waits %u background waits %u "
                  "initially unready %u timed out %u, shouldRender false %u invalid views %u, scene frames %u without scene %u",
                  pipelined_frame_wait_, frame_wait_ && frame_wait_->pending, checks.serial_waits, checks.background_waits,
                  checks.background_not_ready, checks.wait_timeouts, checks.render_suppressed, checks.invalid_views,
                  checks.scene_frames, checks.empty_frames);
    log_message(details);
    std::snprintf(details, sizeof(details),
                  "World-space UI: desktop %ux%u panel %ux%u, fresh %u reused %u discarded %u, replayed draws %u "
                  "excluded scene-background draws %u state failures %u, last cursor %s (%ld,%ld)",
                  desktop_width_, desktop_height_, ui_width_, ui_height_, checks.new_panels, checks.reused_panels,
                  checks.discarded_captures, checks.replayed_draws, checks.skipped_backgrounds, checks.state_failures,
                  checks.last_capture.cursor, checks.last_capture.cursor_position.x, checks.last_capture.cursor_position.y);
    log_message(details);
    checks = {};
    checks.next_report = now + 2000;
}

void OpenXR::end_frame(ID3D11Texture2D* scene, bool rendered_both_eyes, const StereoFrameInfo* rendering) {
    const bool ready = in_frame_ && scene && rendered_both_eyes && pose_valid_;
    if (stereo_diagnostics_ && rendering) stereo_diagnostics_->update(context_.Get(), scene, *rendering, ready);
    if (!in_frame_) {
        if (verbose_logging_ && rendering) report_runtime_checks(false, false, false);
        return;
    }
    bool present = false;
    bool present_ui = false;
    bool reused_ui = false;
    const bool use_left_for_both = ready && stereo_diagnostics_ && stereo_diagnostics_->use_left_for_both_eyes();
    if (ready) {
        D3D11_TEXTURE2D_DESC description{};
        scene->GetDesc(&description);
        present = copy_eyes(scene, description, use_left_for_both);
        if (present && !ui_failed_) {
            if (ui_.has_draws()) {
                present_ui = copy_world_ui();
                ui_failed_ = !present_ui;
                if (present_ui && retain_ui_on_missed_draws_) ui_image_time_ = frame_.predictedDisplayTime;
            } else if (ui_.has_capture() && ui_image_time_ && frame_.predictedDisplayTime >= *ui_image_time_ &&
                       frame_.predictedDisplayTime - *ui_image_time_ <= ui_image_max_age) {
                // OpenXR uses the last released image from a submitted swapchain.
                present_ui = true;
                reused_ui = true;
                static bool logged_reuse = false;
                if (!logged_reuse) {
                    log_message("Reusing the last OpenXR UI image through missed Slate draws");
                    logged_reuse = true;
                }
            }
        }
    }
    if (verbose_logging_ && rendering) report_runtime_checks(present, present_ui, reused_ui);
    ui_.reset_capture();
    std::array<XrCompositionLayerProjectionView, 2> projection_views{};
    for (std::uint32_t eye = 0; eye < projection_views.size(); ++eye) {
        auto& view = projection_views[eye];
        const auto& source_view = views_[use_left_for_both ? 0 : eye];
        view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        view.pose = source_view.pose;
        view.fov = source_view.fov;
        view.subImage.swapchain = swapchain_;
        view.subImage.imageRect.extent = {static_cast<std::int32_t>(width_), static_cast<std::int32_t>(height_)};
        view.subImage.imageArrayIndex = eye;
    }
    auto layer = xr_struct<XrCompositionLayerProjection>(XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    layer.space = space_;
    layer.viewCount = static_cast<std::uint32_t>(projection_views.size());
    layer.views = projection_views.data();
    auto quad = xr_struct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = space_;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = ui_swapchain_;
    quad.subImage.imageRect.extent = {static_cast<std::int32_t>(ui_width_), static_cast<std::int32_t>(ui_height_)};
    quad.pose = ui_pose_;
    if (present_ui) quad.size = {ui_width_meters, ui_width_meters * static_cast<float>(ui_height_) / static_cast<float>(ui_width_)};
    const XrCompositionLayerBaseHeader* layers[] = {
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad),
    };

    auto end = xr_struct<XrFrameEndInfo>(XR_TYPE_FRAME_END_INFO);
    end.displayTime = frame_.predictedDisplayTime;
    end.environmentBlendMode = blend_mode_;
    end.layerCount = present ? (present_ui ? 2 : 1) : 0;
    end.layers = present ? layers : nullptr;
    const bool ended = success(end_frame_(session_, &end), "xrEndFrame");
    in_frame_ = false;
    pose_valid_ = false;
    if (present && ended && !submitted_) {
        log_message("First native stereo frame submitted to OpenXR");
        submitted_ = true;
    }
    if (present && present_ui && ended && !ui_submitted_) {
        log_message("First world-space UI panel submitted to OpenXR");
        ui_submitted_ = true;
    }
    if (!ended) {
        if (present_ui) {
            ui_failed_ = true;
            log_message("World-space UI disabled after the runtime rejected a two-layer frame");
        } else {
            running_ = false;
        }
    }
}

void OpenXR::close() {
    if (frame_wait_) {
        frame_wait_->stop();
        frame_wait_->join();
        frame_wait_.reset();
    }
    blit_.reset();
    ui_ = {};
    if (ui_swapchain_ && destroy_swapchain_) destroy_swapchain_(ui_swapchain_);
    if (swapchain_ && destroy_swapchain_) destroy_swapchain_(swapchain_);
    if (space_ && destroy_space_) destroy_space_(space_);
    if (session_ && destroy_session_) destroy_session_(session_);
    if (instance_ && destroy_instance_) destroy_instance_(instance_);
    context_.Reset();
    device_.Reset();
    if (loader_) FreeLibrary(loader_);
    *this = OpenXR{};
}
