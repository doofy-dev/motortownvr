#include "mirror_window.hpp"
#include "log.hpp"

#include <atomic>
#include <bit>

namespace {

constexpr LONG_PTR window_frame = WS_OVERLAPPEDWINDOW;
constexpr LONG_PTR extended_frame = WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME;

std::atomic<HWND> active_window{};
WNDPROC original_proc{};
UINT setup_message{};
RECT monitor_bounds{};

void fit_to_monitor(HWND window) {
    MONITORINFO display{};
    display.cbSize = sizeof(display);
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &display)) return;
    monitor_bounds = display.rcMonitor;
    const auto style = GetWindowLongPtrW(window, GWL_STYLE);
    const auto extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
    SetWindowLongPtrW(window, GWL_STYLE, (style & ~window_frame) | WS_POPUP);
    SetWindowLongPtrW(window, GWL_EXSTYLE, extended & ~extended_frame);
    if (SetWindowPos(window, HWND_TOP, monitor_bounds.left, monitor_bounds.top,
                     monitor_bounds.right - monitor_bounds.left, monitor_bounds.bottom - monitor_bounds.top,
                     SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
        active_window.store(window, std::memory_order_release);
        log_message("Borderless mirror fitted to the desktop");
    } else {
        log_message("Could not fit the desktop mirror fullscreen", GetLastError());
        SetWindowLongPtrW(window, GWL_STYLE, style);
        SetWindowLongPtrW(window, GWL_EXSTYLE, extended);
    }
}

LRESULT CALLBACK mirror_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == setup_message) {
        fit_to_monitor(window);
        return 0;
    }
    if (window == active_window.load(std::memory_order_acquire)) {
        if (message == WM_WINDOWPOSCHANGING && !IsIconic(window)) {
            auto& position = *reinterpret_cast<WINDOWPOS*>(lparam);
            position.x = monitor_bounds.left;
            position.y = monitor_bounds.top;
            position.cx = monitor_bounds.right - monitor_bounds.left;
            position.cy = monitor_bounds.bottom - monitor_bounds.top;
        } else if (message == WM_STYLECHANGING) {
            auto& style = *reinterpret_cast<STYLESTRUCT*>(lparam);
            if (static_cast<int>(wparam) == GWL_STYLE) style.styleNew = (style.styleNew & ~window_frame) | WS_POPUP;
            if (static_cast<int>(wparam) == GWL_EXSTYLE) style.styleNew &= ~extended_frame;
        } else if (message == WM_NCDESTROY) {
            active_window.store(nullptr, std::memory_order_release);
        }
    }
    return CallWindowProcW(original_proc, window, message, wparam, lparam);
}

}

HWND fullscreen_mirror_window() {
    return active_window.load(std::memory_order_acquire);
}

bool start_fullscreen_mirror(HWND window) {
    if (!window || original_proc) return false;
    setup_message = RegisterWindowMessageW(L"MotorTownVR.FitFullscreenMirror");
    if (!setup_message) return false;
    original_proc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
    if (!original_proc || !SetWindowLongPtrW(window, GWLP_WNDPROC, std::bit_cast<LONG_PTR>(&mirror_proc))) return false;
    return PostMessageW(window, setup_message, 0, 0) != FALSE;
}
