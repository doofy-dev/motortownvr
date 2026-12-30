# Motor Town VR

Motor Town VR is a standalone OpenXR mod for Motor Town: Behind The Wheel. It adds stereoscopic VR and six-degree-of-freedom head tracking while using the game's standard inputs. It was developed against Steam build `27623177`.

The release archive includes the launcher, mod DLL, documented INI, and the 64-bit Khronos OpenXR loader with its notices. Each player supplies their own Steam installation of Motor Town.

## AI disclosure

This mod was developed with AI assistance for writing code, analyzing performance captures, and drafting documentation.

## Install on Windows

The mod has been tested for several hours of VR gameplay under Proton. Native Windows still needs verification.

1. Extract the release archive to a folder you can edit, such as `C:\Games\MotorTownVR`. Keep the launcher, DLL, INI, and OpenXR loader together.
2. Connect your headset and start its PC VR software. Select that software's OpenXR runtime in its settings and make sure it detects the headset. [OpenXR runtime selection](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/specification/loader/runtime.adoc)
3. In Steam, open **Motor Town: Behind The Wheel → Properties → General → Launch Options** and enter the following line. Replace the example path with the location of your launcher and keep `%command%` at the end. [Steam launch options](https://www.pcgamingwiki.com/wiki/Store:Steam#Launch_options)

   ```text
   "C:\Games\MotorTownVR\MotorTownVR.exe" %command%
   ```

4. Click **Play** in Steam.

## Install on Steam with Proton

Extract the release archive to a folder you can edit and keep its files together. Start your headset runtime and add the launcher to Motor Town’s Steam launch options. Replace the example path with the path to your copy. Put any options required by your own OpenXR setup before the launcher.

```text
"/path/to/MotorTownVR/launch.sh" %command%
```

If your extractor drops the executable bit, run `chmod +x launch.sh` inside the extracted folder.

## Playing in VR

Use the desktop window and mouse to load your save, then select the cockpit camera. Face forward and press **F10** to recenter head tracking and position the VR UI panel. Set `WorldUI=0` to use the desktop for menus.

## Settings

Edit `MotorTownVR.ini` next to `MotorTownVR.exe` and restart the game to apply changes. The INI describes each setting and its expected performance impact. `RenderScale=1.0` uses the headset runtime's recommended resolution per eye.

The supplied INI uses `StabilizeAO=2` to reduce steering-wheel ghosting. Ambient occlusion can look noisier with this setting. Use `1` for a shorter AO history or `0` for the game's original setting.

## Troubleshooting

- **Game opens in 2D.** Check `MotorTownVR.log` beside the launcher for a failed compatibility check. A game update may require a newer version of the mod.
- **Headset shows no game.** Confirm the headset is awake and connected and that its runtime is selected for OpenXR.
- **An eye freezes or goes black.** Set `VerboseLogging=1` under `[VR]` in `MotorTownVR.ini` and relaunch. Reproduce the issue and press **F9** while you see it. Save `MotorTownVR.log` before relaunching, then set `VerboseLogging=0` for normal play.
- **The right eye repeatedly freezes.** Try `StaleRightEyeFallback=1` to show the live left view in both eyes until the right eye updates again. When the mod hooks Unreal's Present call, `RestoreD3D11Callbacks=1` refreshes stereo callbacks when D3D11's threading setter returns.
- **Testing the separate eye fix.** Set `SeparateRightEye=1` and `StaleRightEyeFallback=0`. Unreal renders the right-eye view into a separate texture before the mod combines both views. `RenderAhead=1` can run with this fix and uses two right-eye textures for the overlapping frames. The extra render pass can reduce FPS. If the fix is unavailable after a game update, `MotorTownVR.log` identifies which layout check failed. Save an F9 capture if the right eye still freezes.
- **A setting or rendering fix appears inactive.** Enable `VerboseLogging=1` and reproduce the affected scene. The log checks live hooks, desktop and headset UI dimensions, frame pacing, and the Unreal settings the mod applied. Press **F9** to include a fresh settings snapshot.
- **Windows access violation.** Save `MotorTownVR.log` and the Unreal crash report before relaunching. Include when the crash occurred and whether Steam Overlay was enabled.
- **Reporting a problem.** Include `MotorTownVR.log`, the game version, and the OpenXR runtime you use.
- **Reporting a crash on Windows.** Attach both `MotorTownVR.log` from beside the launcher and the crash report folder for the same run. Press **Win + R**, open `%LOCALAPPDATA%\MotorTown\Saved\Crashes`, and attach the newest `UECC-Windows-*` folder, including `UEMinidump.dmp` and `CrashContext.runtime-xml`. Copy `MotorTownVR.log` before relaunching because the next run overwrites it.
- **Return to normal play.** Remove the launcher line from Steam's Launch Options.

## Performance comparison

These tests ran under Proton on an NVIDIA GeForce GTX 1080 Ti. The percentages measure time saved against each capture's baseline. The frame-pacing rows compare separate runs at the same parked spot.

| Setting | Time saved in testing |
|---|---|
| `ShareDirectionalShadows=1` | **0.7%** lower mean GPU frame time in the parked on/off comparison, from 32.06 to 31.85 ms. |
| `HalfResTranslucency=1` | **74.8%** lower median GPU time for the sampled translucency draws and **6.3%** lower median GPU time for the whole scene, from 15.17 to 14.22 ms. The capture compared full, half, then full resolution. |
| `PipelinedFrameWait=1` | **2.5%** shorter mean frame intervals with the engine off and **20.2%** shorter while idling, compared with serial frame wait. The idling interval fell from 29.95 to 23.89 ms. |
| `RenderAhead=1` | **19.1%** shorter mean frame intervals with the engine off and **31.8%** shorter while idling, compared with the pipelined-wait capture. The idling interval fell from 23.89 to 16.29 ms. |

The individual impact of `ReduceShadowOverlap`, `DisableWaterDistanceFieldShadows`, `OctreeCulling`, and `Tuned` remains unquantified.

## Build from source

Use the 64-bit Windows `openxr_loader.dll` from the Motor Town VR release ZIP, or supply your own copy of the Khronos loader. Set `MOTORTOWN_VR_OPENXR_LOADER` to the full path of that DLL.

### Linux

Install CMake 3.20 or newer, Ninja, the x86-64 MinGW-w64 C++ compiler, and the Khronos OpenXR development headers. Run these commands from the source directory.

```bash
cmake -S . -B build-windows -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw64.cmake \
  -DMOTORTOWN_VR_OPENXR_LOADER="/path/to/openxr_loader.dll"
cmake --build build-windows
```

The output goes to `build-windows`. The top-level `launch.sh` uses that directory in a source checkout.

### Windows

Install Visual Studio 2022 with **Desktop development with C++** and CMake 3.21 or newer. Download and extract the Khronos OpenXR SDK and set `OPENXR_HEADERS` to its `include/openxr` directory, which contains `openxr.h`. [Visual Studio CMake setup](https://learn.microsoft.com/cpp/build/cmake-projects-in-visual-studio) · [Khronos OpenXR SDK releases](https://github.com/KhronosGroup/OpenXR-SDK/releases)

From PowerShell in the source directory, run the following commands with your SDK and loader paths.

```powershell
cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64 `
  "-DOPENXR_HEADERS:PATH=C:/SDKs/OpenXR-SDK/include/openxr" `
  "-DMOTORTOWN_VR_OPENXR_LOADER:FILEPATH=C:/SDKs/OpenXR/openxr_loader.dll"
cmake --build build-msvc --config Release
```

The launcher, mod DLL, INI, and loader go to `build-msvc/Release`. Use the launcher from that directory in your Windows Steam launch options. [CMake Visual Studio x64 generator](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2017%202022.html)

The standard build keeps startup and error logs. Builds preserve the INI already beside the launcher, and a fresh build copies the documented template from the source directory.
