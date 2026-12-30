#include "src/game_build.hpp"
#include "src/settings.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <bit>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

namespace {

struct Handle {
    HANDLE value{};
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::wstring quote(std::wstring_view argument) {
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (wchar_t character : argument) {
        if (character == L'\\') {
            ++slashes;
            continue;
        }
        result.append(character == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        result += character;
        slashes = 0;
    }
    result.append(2 * slashes, L'\\');
    result += L'"';
    return result;
}

std::uintptr_t remote_module(DWORD pid, const wchar_t* name) {
    const Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid)};
    if (snapshot.value == INVALID_HANDLE_VALUE) return 0;

    MODULEENTRY32W module{};
    module.dwSize = sizeof(module);
    for (BOOL have_module = Module32FirstW(snapshot.value, &module); have_module;
         have_module = Module32NextW(snapshot.value, &module)) {
        if (_wcsicmp(module.szModule, name) == 0) return reinterpret_cast<std::uintptr_t>(module.modBaseAddr);
    }
    return 0;
}

bool load_mod(const PROCESS_INFORMATION& process, const wchar_t* dll) {
    const auto load_library = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    HMODULE owner{};
    if (!load_library || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, std::bit_cast<LPCWSTR>(load_library), &owner)) return false;

    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(owner, image, static_cast<DWORD>(std::size(image)));
    if (length == 0 || length == std::size(image)) return false;
    const auto module_name = std::filesystem::path(image).filename();
    std::uintptr_t base = 0;
    for (int attempt = 0; attempt < 400 && !base; ++attempt) {
        if (WaitForSingleObject(process.hProcess, 25) != WAIT_TIMEOUT) return false;
        base = remote_module(process.dwProcessId, module_name.c_str());
    }
    if (!base) return false;

    const auto bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    auto* address = VirtualAllocEx(process.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!address) return false;

    const auto offset = std::bit_cast<std::uintptr_t>(load_library) - reinterpret_cast<std::uintptr_t>(owner);
    const auto remote_load = std::bit_cast<LPTHREAD_START_ROUTINE>(base + offset);
    Handle thread;
    if (WriteProcessMemory(process.hProcess, address, dll, bytes, nullptr)) {
        thread.value = CreateRemoteThread(process.hProcess, nullptr, 0, remote_load, address, 0, nullptr);
    }
    if (!thread.value) {
        VirtualFreeEx(process.hProcess, address, 0, MEM_RELEASE);
        return false;
    }

    // The target may still read this argument if its loader is busy.
    if (WaitForSingleObject(thread.value, 15000) != WAIT_OBJECT_0) return false;
    VirtualFreeEx(process.hProcess, address, 0, MEM_RELEASE);
    return remote_module(process.dwProcessId, L"MotorTownXR.dll") != 0;
}

}

int wmain(int argc, wchar_t** argv) {
    const bool verify = argc == 3 && std::wstring_view(argv[1]) == L"--verify";
    if (argc < 2) {
        std::wcerr << L"Usage: MotorTownVR.exe <MotorTown-Win64-Shipping.exe> [game options]\n";
        return 2;
    }

    const auto target = std::filesystem::path(argv[verify ? 2 : 1]);
    if (!target.is_absolute() || _wcsicmp(target.filename().c_str(), game::executable) != 0 ||
        !std::filesystem::is_regular_file(target)) {
        std::wcerr << L"Pass the full path to MotorTown-Win64-Shipping.exe.\n";
        return 2;
    }
    const auto build = game::resolve(target);
    if (verify) {
        if (build.failure) {
            std::cerr << "Could not verify Motor Town VR compatibility: " << build.failure << '\n';
            return 2;
        }
        std::cout << (build.original_build ? "Motor Town Steam build 27623177 verified.\n" :
                                             "Motor Town stereo signatures verified.\n");
        if (build.hooks.separate_eye) std::cout << "SeparateRightEye renderer and view layout verified.\n";
        else std::cout << "SeparateRightEye unavailable. Could not verify " << build.separate_eye_failure << ".\n";
        return 0;
    }

    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(std::size(image)));
    if (length == 0 || length == std::size(image)) return 3;
    const auto directory = std::filesystem::path(image).parent_path();
    const auto dll = directory / L"MotorTownXR.dll";
    const bool vr = !build.failure;
    auto command = quote(target.native());
    for (int i = 2; i < argc; ++i) {
        command += L' ';
        command += quote(argv[i]);
    }
    if (vr) {
        if (!std::filesystem::is_regular_file(dll) || !std::filesystem::is_regular_file(directory / L"openxr_loader.dll")) {
            std::wcerr << L"Place MotorTownXR.dll and the Win64 OpenXR loader next to the launcher.\n";
            return 3;
        }
        if (!settings::render_scale(directory / L"MotorTownVR.ini")) {
            std::wcerr << L"Set RenderScale in MotorTownVR.ini to a positive number, such as 1.0.\n";
            return 2;
        }
        command += L" -dx11 -emulatestereo -windowed -novsync -norhithread";
    } else {
        std::cerr << "Starting Motor Town without VR. Could not verify: " << build.failure << '\n';
        if (auto* log = _wfopen((directory / L"MotorTownVR.log").c_str(), L"w")) {
            std::fprintf(log, "Starting Motor Town without VR. Could not verify: %s\n", build.failure);
            std::fclose(log);
        }
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const auto working_directory = vr ? directory : target.parent_path();
    if (!CreateProcessW(target.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, working_directory.c_str(), &startup, &process)) {
        std::wcerr << L"Could not start Motor Town (Win32 " << GetLastError() << L").\n";
        return 3;
    }

    const Handle game_process{process.hProcess};
    const Handle game_thread{process.hThread};
    if (vr && !load_mod(process, dll.c_str())) {
        std::wcerr << L"Motor Town started, but MotorTownXR could not attach.\n";
        WaitForSingleObject(game_process.value, INFINITE);
        return 3;
    }

    WaitForSingleObject(game_process.value, INFINITE);
    DWORD status = 3;
    GetExitCodeProcess(game_process.value, &status);
    return static_cast<int>(status);
}
