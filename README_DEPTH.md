# OpenComposite – depth submission build

A fork of [OpenComposite](https://gitlab.com/znixian/OpenOVR) that gives OpenVR games' depth to the OpenXR runtime
(`XR_KHR_composition_layer_depth`), so depth-aware runtimes and API layers can use it. It was made for
[Alpha Views XR](https://github.com/GmoLargey/Alpha-Views-XR) depth windows in Assetto Corsa, but nothing in it is
specific to that game.

**Status: work in progress.** D3D11 games only for depth capture.

## What it does

- Enables `XR_KHR_composition_layer_depth` when the runtime offers it.
- If the game submits depth itself (`Submit_TextureWithDepth`), that depth is passed on.
- Otherwise (D3D11) it captures the game's depth buffer: the immediate context's draw, bind, clear, copy and resolve
  calls are detoured with [MinHook](https://github.com/TsudaKageyu/minhook) (`OpenOVR/Compositor/dx11depthcapture.cpp`).
  Depth passes are copied before they are cleared, and when the game resolves/copies into a texture it submits as an
  eye, the bound depth buffer is copied and tagged with that eye. Each eye's depth is written into an OpenXR depth
  swapchain and chained onto its projection view as `XrCompositionLayerDepthInfoKHR`.
- Near/far planes come from the game's `GetProjectionMatrix` calls; reversed-Z is detected from the depth clear value.
- If an eye has no new depth for a frame, its previous depth is repeated (up to 30 frames) so consumers don't flicker.

## Settings (`opencomposite.ini`, all optional)

| Key | Default | |
|---|---|---|
| `depthSubmit` | `true` | Send depth to the runtime |
| `depthCapture` | `true` | Capture the game's D3D11 depth buffer when it doesn't submit depth |
| `depthMinDraws` | `20` | Draws a depth pass needs to count as a candidate |
| `depthNear` / `depthFar` | `0` | Override the planes in metres (0 = from the game) |
| `depthReversed` | `-1` | `-1` auto, `0` standard, `1` reversed-Z |
| `depthLog` | `false` | Log the depth pass sequence every 600 frames (frames 300–301 are always logged) |

Log: `%LOCALAPPDATA%\OpenComposite\logs\opencomposite.log`, lines starting `Depth`.

## Building (Windows)

Needs Visual Studio 2022, CMake and the Vulkan SDK.

```powershell
git clone --recurse-submodules -b depth-capture https://github.com/GmoLargey/OpenComposite-Depth.git
cd OpenComposite-Depth
cmd /c mklink /J libs\vulkan "$env:VULKAN_SDK"
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --target OCOVR --parallel
```

Copy `build\bin\Release\vrclient_x64.dll` over the game's `openvr_api.dll` (keep a backup of the original).
