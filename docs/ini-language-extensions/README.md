# Extended INI Language

Use [fork extensions](#fork-extensions) to find features that require XXMI-Libs-Package-Forked. For a mod that must also run on the original XXMI DLL, start with [upstream XXMI syntax](#upstream-xxmi-syntax) and the [examples](examples/README.md).

This reference compares the fork with [SpectrumQT/XXMI-Libs-Package at `eee4e2af`](https://github.com/SpectrumQT/XXMI-Libs-Package/commit/eee4e2afae0c3b1fd2950572a59e23d6309f7c1d). “Upstream” refers to that revision. Older releases may support fewer features. The comparison covers INI syntax separately from rendering API support.

## Fork extensions

### Commands and runtime parameters

* [`capture_mouse`](commands/README.md#capture_mouse) reserves input regions for mod menus.
* [`store_async`](commands/README.md#store_async) collects completed GPU reads on the D3D11 immediate context. Other contexts use synchronous [`store`](commands/README.md#store).
* [Runtime parameters](parameters/README.md#fork-extensions) report the rendering path and support for game targets, texture copies and sampler slots.

### Resources and materials

* [Explicit materials](materials/README.md) bind textures and apply cutout, emission and color adjustments to a draw.
* [Sampler states](resources/sampler-states.md) bind a sampler to a slot such as `ps-s0` on D3D11 or an additional graphics sampler register on D3D12.
* [RGBA texture fingerprints](filters/fingerprints.md) match channel values and spatial layout using `match_fingerprint` and `match_distance`.
* [Resource queries](resources/resource-metadata.md#fork-extensions) measure fingerprint distance or read game constant buffers with `Uint` and `Float`.
* [D3D12 skinning](resources/README.md#direct3d-12-skinning) associates mesh overrides with `dx12_skin_group` and `dx12_skin_role`.

### Shaders

* [Shader fingerprints](shader-fingerprints/README.md) select original shaders, gate pattern matches and validate whole-shader replacements.
* [DXIL Shader Regex](dxil-shader-regex/README.md) patches D3D12 shaders with `DxilPattern`.
* [SPIR-V Shader Regex](spirv-shader-regex/README.md) patches Vulkan vertex and pixel shaders with `SpirvPattern`.
* [Pixel shader resources](shader-resources/README.md) covers API-specific shader hashes and queries for original game texture formats.

### Media and menus

* [Video textures](resources/video-textures.md) play a video file into a texture with `type = Video`.
* [Sound effects](sound-effects.md) play local MP3 and WAV files from commands or conditions.
* [Web menus](../webview2-mod-ui-authoring.md) bind HTML controls to INI variables and command lists using WebView2 (v1 preview).

## Extended support for existing mods

Existing INI syntax can behave differently in the fork, even on D3D11. These guides cover differences in runtime behavior and support for additional APIs.

* [FIFO pool assignment](pools/indexing.md#assignment) compares slot replacement in both DLLs when expiration is enabled.
* [DX11 shader compatibility](../unified-shader.md) explains automatic translation of supported DX11 patches and access to game render targets.
* [Texture filtering on D3D12 and Vulkan](filters/texture-filtering.md#direct3d-12-and-vulkan) covers asynchronous matching and texture eligibility.
* [Shader callbacks and draw scope](command-lists/shader-draw-scope.md) explains when a replacement draw sees a custom shader on D3D11 and D3D12.
* [Hunting and frame analysis](../frame-analysis.md) uses existing hunting bindings to capture D3D12 and Vulkan draws.

## Upstream XXMI syntax

These features are available in both DLLs on D3D11. A linked reference may also describe fork extensions in a separate section.

* [Commands](commands/README.md#upstream-xxmi-commands) — texture snapshots, restoration and synchronous GPU readback
* [Command lists](command-lists/README.md) — recursion and proxy callbacks
* [Runtime parameters](parameters/README.md#upstream-xxmi-parameters) — frame, draw and dispatch counters, timing and FPS
* [Expressions](expressions/README.md) — operators, literals and functions
* [Variables](variables/README.md) — declarations and read-only variables
* [Resources](resources/README.md#upstream-xxmi-resources) — metadata, buffer regions, resizing and slot ranges
* [Filters](filters/README.md) — dHash matching, format constraints and confidence thresholds
* [Pools](pools/README.md) — indexed storage for resources and variables
* [Input layouts](input-layouts/README.md) — vertex input layout overrides

## Examples

[Browse examples by DLL requirement](examples/README.md) for sample scripts and snippets.
