# XXMI-Libs-Package (Forked)

An actively maintained fork of [SpectrumQT/XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package) (itself a fork of [bo3b/3Dmigoto](https://github.com/bo3b/3Dmigoto/)), providing the modded `d3d11.dll` runtime used by Nahida Desktop and compatible XXMI setups.

This fork builds on upstream XXMI DLL with experimental DirectX 12 and Vulkan modding paths, extended INI scripting features (such as video textures, sampler states, and DXIL/SPIR-V `ShaderRegex`), hot-path performance optimizations, a reworked hooking layer, and an optional IPC channel for desktop integration.

## Installation

**Nahida Desktop is optional.** You can use this fork with [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher) and keep your existing mods and game settings.

* **XXMI Launcher users** — Follow the [manual installation guide](docs/INSTALLATION.md) to choose files from the [latest release](https://github.com/myparsleycat/XXMI-Libs-Package-Forked/releases/latest), verify the loaded DLL, or restore the original runtime.
* **Nahida Desktop users** — Install and update the runtime through Nahida Desktop.
* **DX11 mod dependencies** — Keep original RabbitFX and KatFX installations. Follow the [DX12 and Vulkan migration steps](docs/INSTALLATION.md#dx11-mods-on-dx12-and-vulkan) when upgrading from NativeMaterials.
* **Launcher developers** — See [Runtime Dependencies](docs/runtime-dependencies.md) for automated installation.

## What's New in This Fork

### Web menus for mods

The [v1 preview](docs/webview2-mod-ui-preview-v1.md) uses WebView2 and DirectComposition to display local HTML and CSS menus. Mod authors can [bind controls to INI variables and CommandLists](docs/webview2-mod-ui-authoring.md) or start with the [Wardrobe example](testdata/webui/Wardrobe). Menus are enabled by default. WebView2 starts only when a mod opens a menu. See the [validation results](docs/webview2-mod-ui-validation.md) for performance and game testing limits.

### Rendering & Multi-API Support
* **Experimental DirectX 12 and Vulkan support**: Enabled by default via `[Rendering] extended_rendering = 1` in [`Dependencies/d3dx.ini`](Dependencies/d3dx.ini). The rendering API is detected automatically while D3D11 games retain their native path (set `extended_rendering = 0` and restart the game for D3D11-only mode). Vulkan defaults to the native backend. Only the D3D12 backend requires the driver to present through a D3D12 swap chain.
* **DXIL & SPIR-V `ShaderRegex`**: Patch Direct3D 12 DXIL shaders via [`DxilPattern`](docs/ini-language-extensions/dxil-shader-regex/README.md) and Vulkan SPIR-V vertex/pixel shaders via [`SpirvPattern`](docs/ini-language-extensions/spirv-shader-regex/README.md) (with on-disk caching via `vk_cache_patched_shaders`).
* **Cross-API texture dHash filtering**: Perceptual texture hash matching works across D3D11, D3D12, and Vulkan ([Texture Filtering](docs/ini-language-extensions/filters/texture-filtering.md)).
* **Frame Generation & Smooth Motion compatibility**: Improved handling for frame-generated presents, NVIDIA Smooth Motion, and optional multithreaded D3D11 device creation (`force_multithreaded_device`).
* **D3D12/Vulkan memory & diagnostics**: Optional idle mod VRAM eviction (`dx12_evict_idle`), deferred and GPU-accelerated upload hashing (`dx12_defer_upload_hash`), hash dumps (`dx12_dump_hashes`, `vk_dump_hashes`), and DRED/stall minidump reporting (`dx12_dred`, `dx12_stall_dump_seconds`).

### Extended INI Language

The [INI reference](docs/ini-language-extensions/README.md) separates fork extensions from upstream syntax. [Examples by DLL requirement](docs/ini-language-extensions/examples/README.md) identify which scripts also work with upstream XXMI.

* [Mouse capture](docs/ini-language-extensions/commands/README.md#capture_mouse) reserves buttons, movement and wheel input for a mod menu.
* [Asynchronous readback](docs/ini-language-extensions/commands/README.md#store_async) lets scripts collect completed GPU reads on the D3D11 immediate context.
* [Explicit materials](docs/ini-language-extensions/materials/README.md) control textures, emission, cutout and color per draw. [DX11 shader compatibility](docs/unified-shader.md) translates supported existing patches for D3D12 and Vulkan.
* [Texture fingerprints](docs/ini-language-extensions/filters/fingerprints.md) compare RGBA values. [Shader fingerprints](docs/ini-language-extensions/shader-fingerprints/README.md) select shaders across updates.
* [Video textures](docs/ini-language-extensions/resources/video-textures.md) and [sound effects](docs/ini-language-extensions/sound-effects.md) play local media from a mod.
* [Sampler states](docs/ini-language-extensions/resources/sampler-states.md) configure sampler slots on D3D11 and additional graphics sampler registers on D3D12.

### Performance & Runtime Improvements
* **SafetyHook function hooks**: Graphics, cursor and window hooks use SafetyHook. The runtime handles shared hook targets and keeps forwarded exports available while their hooks are installed. Hook diagnostics use `d3d11_log.txt`.
* **Faster startup and reloads**: Optional background `ShaderRegex` analysis/compilation (`shader_regex_background`), in-memory caching of `ShaderRegex` results and unchanged custom shaders across `F10` reloads, shared GPU allocations for identical read-only `[Resource]` files (`share_duplicate_resources`), and OS file-cache prefetching (`prefetch_resource_files`).
* **Hot-path overhead reductions**: Batched command-list constant assignments and `checktextureoverride` lookups, per-draw override/miss caching, and reduced per-call overhead across D3D11, D3D12, and Vulkan paths.
* **Background persistence**: Non-blocking atomic `d3dx_user.ini` autosaves and configurable `persistent_variable_key` (`namespace` vs. `path`) for namespace-overriding mods.

### Nahida Desktop Integration
* **Desktop channel (`[Desktop] channel = 1`)**: Optional local named-pipe server (`\\.\pipe\nahida-migoto-<pid>`) for live INI variable read/write and D3D11 overlay compositing. See [Desktop Channel Protocol](docs/desktop-channel.md).

## Inherited from Upstream XXMI / 3DMigoto

The [upstream INI reference](docs/ini-language-extensions/README.md#upstream-xxmi-syntax) covers shared features including pools, dHash texture filters, proxy command lists and dynamic slot indexing. This fork also retains the following upstream changes to 3DMigoto.

* Stripped stereoscopic (3D) features and legacy solution projects.
* UTF-8 support for file paths and namespaces.
* Configurable buffer resizing ("vertex limit raise") and GPU-to-INI transfer via `store` (backward-compatible with GIMI).
* Periodic auto-saving of persistent mod variables to `d3dx_user.ini`.
* Remote DLL loading support (loader `.exe` may reside in a separate directory).

## Compatibility Notes

* **Operating system**: Targets **Windows 10 or later**.
* **Removed `hook=` option**: Legacy `hook=` configurations are no longer supported.
* **Experimental APIs**: DirectX 12 and Vulkan paths are under active development and carry API-specific caveats documented in [`Dependencies/d3dx.ini`](Dependencies/d3dx.ini) and the relevant docs below.

## Releases & Runtime Dependencies

Releases are versioned independently of upstream from `v2.0.0`. Earlier `v*-nhd.*` releases followed the upstream version they were built on and shipped only `d3d11.dll` and its sidecars.

Each release publishes `d3d11.dll`, the injector `3dmloader.dll`, `d3dcompiler_47.dll`, `d3dx.ini`, [`runtime-dependencies.json`](Dependencies/runtime-dependencies.json), and optional sidecar DLLs that `d3d11.dll` loads on demand from its own directory:

| Library | Used for |
| --- | --- |
| `dxcompiler.dll` | Compiling mod HLSL shaders to DXIL for D3D12 or SPIR-V for native Vulkan |
| `dxil.dll` | Signing DXIL shaders for D3D12 |
| `SPIRV-Tools-shared.dll` | Disassembling, assembling, and validating SPIR-V shaders for Vulkan `ShaderRegex` |

If an optional library is absent, only its corresponding feature is disabled and noted in the log. Release assets are published with GitHub build provenance attestations. See [Runtime Dependencies](docs/runtime-dependencies.md) for launcher integration and release packaging details.

## Building & Testing

### Requirements
* **Visual Studio 2026 18.12 or later** with **MSVC 14.52 or later** (C++23)
* **Windows SDK 10.0.26100.0**
* **CMake 3.28 or later** and Git for building the pinned SafetyHook and Zydis dependencies. The first build downloads their sources.
* **Visual Studio LLVM component (Clang 22 or later)** — required only for the `x64` Zip Release build of `InjectorLib`

### Build
Build the solution with MSBuild from a Visual Studio Developer prompt:

```powershell
msbuild StereovisionHacks.sln '-target:DirectX11:Rebuild;InjectorLib:Rebuild' -maxCpuCount -property:Configuration=Release -property:Platform=x64 -verbosity:minimal
```

Or use the helper script from Git Bash:

```bash
bash tools/harness/common/build_dll.sh
```

The first build restores the pinned dependencies. See [Building XXMI DLL](docs/BUILDING.md) for the build configurations and dependency setup.

### Testing
Regression tests, synthetic D3D11/D3D12/Vulkan harnesses, CPU benchmarks, and desktop-channel checks live under `tools/harness/`. See [Test Harnesses](tools/harness/README.md) for prerequisites and usage.

## Documentation

| Document | Description |
| --- | --- |
| [Installation](docs/INSTALLATION.md) | Manual installation with XXMI Launcher, updates, troubleshooting, and rollback |
| [Extended INI Language](docs/ini-language-extensions/README.md) | Fork extensions, API-specific behavior and shared XXMI syntax |
| [Hunting and Frame Analysis](docs/frame-analysis.md) | Capture and inspect D3D12 and Vulkan draws |
| [DirectX 12 Ray Tracing](docs/dx12-ray-tracing.md) | Supported WWMI and ZZMI draws and reflections |
| [Runtime Dependencies](docs/runtime-dependencies.md) | Sidecar DLL manifest schema, launcher installation rules, and release asset packaging |
| [Desktop Channel Protocol](docs/desktop-channel.md) | Named-pipe IPC protocol v1 for Nahida Desktop (INI variables and D3D11 overlay) |
| [Test Harnesses](tools/harness/README.md) | Standalone D3D11, D3D12, Vulkan, video, sampler, cache, and CPU regression harnesses |

## Credits & License

This project is licensed under the **GNU General Public License v3.0** — see [LICENSE.GPL.txt](LICENSE.GPL.txt) and [COPYING.txt](COPYING.txt) for details and third-party notices.

### Upstream & Special Thanks
* [SpectrumQT](https://github.com/SpectrumQT) and the [AGMG Community](https://discord.gg/agmg) — for [XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package) and the XXMI ecosystem.
* Chiri, [Bo3b](https://github.com/bo3b), [DarkStarSword](https://github.com/DarkStarSword) — for the monumental work behind the original [3Dmigoto](https://github.com/bo3b/3Dmigoto/).
* [SilentNightSound](https://github.com/SilentNightSound) — for pioneering AGMG D3D modding and introducing foundational GIMI DLL features.
* [SinsOfSeven](https://github.com/SinsOfSeven) — for input on architecture decisions and original source analysis.
* [Nurarihyon](https://github.com/NurarihyonMaou), [Scyll](https://gamebanana.com/members/2644630) — for contributions and optimization insights.
* [Leotorrez](https://github.com/leotorrez) & [Gustav0](https://github.com/Seris0/Gustav0) — for extensive testing and tireless listening to community feedback.
