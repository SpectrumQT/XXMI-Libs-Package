# Shader callback scope

## Material rendering

Build this harness and the D3D12 and Vulkan harnesses in their default
locations. Use a fresh output directory. The material check needs the
DLL dependencies under `Dependencies` and a Vulkan device for `vk`.

```bat
python -B tools\harness\shader-scope\check_material.py --exe tools\harness\shader-scope\bin\harness.exe --dll x64\Release\d3d11.dll --output C:\temp\material-results
```

Use `--api dx11 dxbc dxil vk` with any subset to limit the run. This compares
captured pixels or checksums against direct bindings, a skipped draw and the
original scene. It checks automatic slot selection, restoration, conditional
resource selection, cutout thresholds, emission, alpha, tint, HSV, blend modes,
output selection, unavailable UVs and occupied effect slots. A custom
profile maps an additional resource, pass and slot query. The package
profile case resolves a pass guard through a nested call. Separate cases
keep unrelated numeric comparisons intact and reject an invalid generated
emission material before rewriting its guard. The Vulkan layout rejection
case uses an alternate helper without a fallback condition. The direct
output fixture compares the inferred slot with an explicit binding.
The DXIL case also declares target 3 before target 0 to check both the
sample query and emission routing. D3D11 checks numeric pass aliases,
automatic slots with IniParams disabled and role registration after
invalid sections. It reuses a populated shader cache after switching
between two dynamic sample selectors with the same candidate range.
Arithmetic outputs and disabled automatic selection must retain the
original image. On D3D12 and Vulkan the same pipeline switches from
cutout to emission between draws.
On all four paths, a separate case overwrites the emission view with a
blue texture before drawing and compares the result with the original
scene. Masked color checks compare a hue
rotation against a physically substituted texture, including when the
rotation targets a replaced sample. They also cover red-channel masking,
independent cleanup, missing samples and D3D12 sample selection.
On D3D11, DXIL and Vulkan, a ShaderRegex group inserts an unused lookup
to check that the hue rotation still targets the game's original sample.
Shared layout checks cover nested shader queries,
computed slots, duplicate and missing destinations, active slot lookup,
property changes and separate texture and effect commands. Conditional and
cross-file selection checks verify missing optional inputs, selection
before mutually exclusive calls, and the reset after a nested command
list consumes its caller's selection.
The conditional FXMap case checks that a missing mask preserves emission.
The conditional Run case selects a glow map and brightness before a branch
and checks that the second branch consumes both.
D3D11 also checks that a nested Run consumes the caller's glow map once
and that Clear restores textures on EFMI while retaining them on WWMI.
Direct helper calls reuse the selected texture
twice. The Vulkan helper also leaves textures outside set 1 unchanged
when its automatic selection is used on a D3D shader.

The D3D11 material test reads both 16×16 RGBA attachments after the same
draw and checks the brightness curve and alpha separately. It also checks
bloom when legacy texture, array and buffer declarations reserve t87–t89,
t126 and t127. The D3D12 and Vulkan cases compile a two-output shader and
route either emission or bloom to the visible attachment for comparison
with a single-output reference.
The missing-output case checks that an unsupported emission layout leaves
the independent cutout active. Rebuild the Vulkan fixtures to generate
`ps_mrt.spv`, `ps_signal.spv`, `ps_bias.spv`, `ps_direct.spv` and `ps_branch.spv`. The branch
fixture writes to the same color output from two branches and checks
emission across the image. The bias fixture compares
repeated biased samples, an explicit LOD lookup after the discard and a
material pass guard with a direct texture binding. The D3D11 shadow fixture
checks the shadow pass against the supplied EFMI profile and compares
the discard mask with a direct binding. A skipped draw checks the EFMI pass
condition after selecting a glow map. A second EFMI
fixture checks the diffuse slot after two discards with earlier mask samples
and a later detail texture. The WWMI
eye fixture checks that repeated mask samples select the iris texture
through the shared profile's pass query. Split sample
cases use two biased reads and an explicit LOD read of the same texture.
They compare a partial override, a two-map discard and restoration with
direct bindings. The D3D11 case inserts a legacy sample before the game's
lookups to check that the two overrides retain their original indices.
Two further D3D11 cases target a sample with an immediate texel offset
and a sample that writes directly to a color output when another material
declares emission blending.
The Vulkan case samples a 2D array between the biased reads to check
that only non-array 2D reads count toward either sample index. The final
lookup uses the reflected sample count. D3D11 and Vulkan also check that
an unrelated emission material leaves the selected bloom output intact.
The mixed fixture addresses the same texture by absolute and bias index.
The special map replaces only the final explicit LOD sample.
A disabled supplement leaves the base map intact. The D3D11 branch
fixture checks that the two mask samples between output writes change
while the preceding read of the same slot keeps the base color.
An optimized variant writes the first sample directly to the auxiliary
output before the two mask samples.
Shared emission tests read actual constant
buffers, including a dynamic Vulkan offset and a delayed D3D11 read after
unbinding the buffer. They compare captured RGB, brightness-only sync,
maximum blending, reset, a missing producer and expiration after capture.

Native cases use explicit INIs like those in the
[RabbitFX migration guide](../../../docs/ini-language-extensions/materials/rabbitfx-migration.md).
Compatibility cases leave the original INIs in place and compare directly
with the same rendered references. They cover immediate and shared texture
selection, unknown provider preservation, repeated direct helpers, slot
reads after restoration, optional effect maps, WWMI brightness reset, and
the supplied WWMI eye and EFMI shadow layouts with a stale provider setting.
All four paths compare local RabbitFX slots and layouts against rendered
references, including partial texture selections in direct and shared calls
and invalid slot expressions in a second namespace. Vulkan also checks that
an unmatched local layout leaves explicit `SetTexturesVulkan` calls active.
D3D11 also checks omitted policies, registries and layouts, conflicting Core
namespaces, an INI-defined provider fingerprint and a custom role with a
second format candidate. The timing runs explicitly
disable automatic compatibility so the legacy reference remains independent.

For a Vulkan timing comparison, add
`--api vk --benchmark-vulkan "C:\reference\RabbitFX.ini"` with the EFMI
Vulkan adapter that implements `SetTextures`. The harness copies the adapter
and compares it to a native material that replaces one diffuse map.

For D3D12 use `--api dxil --benchmark-dxil "C:\reference\RabbitFX.ini"`
with the WWMI DX12 adapter. This calls its `SetTexturesDX12` directly.
On this synthetic shader the helper routes the lightmap to both RGBA slots.
The native material references a shared layout that checks the
output count and texture dimensions before routing one lightmap to both
slots. This excludes the game's pass filter and multi-format rules.

Each run uses 200 draws per frame over 150 frames, including 30 warmup frames.
Five pairs alternate which implementation starts first. The benchmark
requires equal picture checksums that differ from the unmodified draw.
The reported CPU times cover recording and submission. This scene cannot
measure game FPS or the cost of emission on a game's pixel shader.

## Callback ordering

This hidden-window D3D11/D3D12 WARP harness checks command-list ordering and
`CustomShader` scope without a game, extracted shaders, textures, or meshes.
It does not implement automatic shader replacement.

Build from PowerShell or cmd, using the same MSVC setup as the other harnesses:

```bat
tools\harness\shader-scope\build.bat C:\temp\scope-build
```

Then run with a DLL and its DXC dependencies, into a **new** output directory:

```bat
python tools\harness\shader-scope\check.py --exe C:\temp\scope-build\harness.exe --dll C:\test-libs\d3d11.dll --dependencies C:\test-libs --output C:\temp\scope-results
```

The check copies the DLL/dependencies into isolated test folders. It does not
change the supplied DLL, installed importer, or global configuration. The
output directory must not already exist. It needs Python 3.12+, VS 2026 18.12 or later with MSVC 14.52 or later,
Windows SDK 10.0.26100.0, and working D3D11/D3D12 WARP runtimes. No physical input is sent.

The original red triangle uses indices 3..5. A mesh override submits a red
triangle from indices 0..2 of its replacement buffer; indices 3..5 of that
buffer are deliberately degenerate. A green shader makes scope visible:

| Case | Expected 16x16 result |
|---|---|
| `native` | 256 red, without loading the DLL |
| `plain` | 256 red, DLL loaded, no overrides |
| `mesh` | 256 red, replacement mesh |
| `late` | 256 red; the later PS callback cannot affect the earlier mesh draw |
| `scoped` | 256 green; the replacement draw executes inside `CustomShader` |
| `scoped_off` | 256 red; the conditional scoped branch is disabled |
| `offscreen` | 256 green; a draw inside the mesh callback writes a mod render target that the following game-pipeline draw samples |
| `offscreen_depth` | 256 green; a draw with `ps = null` writes a mod depth target that the following game-pipeline draw samples |

In `late`, `draw = from_caller` submits the parent parameters (first index 3)
with the currently bound replacement buffer, not a replay of its earlier
first-index-0 draw. It cannot turn that red draw green. The test explicitly
checks this result; it is **not** a failing test for a DX12-only regression.
Both APIs must agree. The D3D11 debug log and D3D12 draw notes must contain
exactly one replacement draw followed by one parent-range replay. Reversed,
missing, or repeated draws fail even when the final pixels remain red.
The ordered draws are also retained in `results.json`.
`scoped` verifies the shader itself works and there is
no extra parent-range redraw. DX12 draw notes and per-case logs are retained.

`dx12/cb` checks `cs-cb0->Uint(...)` and `->Float(...)` on five D3D12
dispatches whose cb0 is laid out like WWMI's shape key loader. The fifth
dispatch takes its cb0 from a default-heap buffer, which cannot be read. Its
`Mods/core.ini` holds a patched copy of the batch selection in WWMI's
`ShapeKeys.ini` that reads the game batch from cb0. The case also checks a read past the declared
buffer size, a read while the ini has its own buffer bound, and the read after
`cs-cb0 = null`. The result is 256 red when every value matches. It is 256
green with a DLL that drops the `->Uint` lines: every batch then falls back to
`THREAD_GROUP_COUNT_Y`. `dx11/cb` draws the red triangle only if
`vs-cb0->Uint(0)` and `vs-cb0->Float(0)` return `-1` under D3D11. Run both
cases alone with `--cb-only`.

This is a narrow direct indexed-draw contract test. It does not cover
bundles, indirect or mesh draws, multi-queue recording, arbitrary state
overrides, capture hotkeys, config hot-reload, or any real game's rendering.

Run the draw-order checker tests without a DLL or graphics runtime:

```bat
python -m unittest discover -s tools/harness/shader-scope -p test_check.py
```

The shim regression probe uses the matching DLL and PDB from a local Release
build. It checks buffer copies, depth and stencil bindings, disjoint texture
subresources, structured buffer strides in stripped DXIL, and foreign queue
retirement. The resize probes check back-buffer wrappers, per-buffer queue
selection, and propagation of device removal. They use the release runtime
because the debug layer can terminate the process during an explicit queue
resize.

```bat
python tools\harness\shader-scope\check_shim.py --exe C:\temp\scope-build\harness.exe --dll x64\Release\d3d11.dll --dxc "%WindowsSdkVerBinPath%x64\dxc.exe" --output C:\temp\shim-results
```

## Compare callback order

Capture the same scene with `log_level = debug` in each backend. Pass the two logs and the fully qualified section name as printed in the log, without brackets.

```bat
python tools\harness\shader-scope\compare_callbacks.py dx11.log vulkan.log "TextureOverride\Example\Component" --occurrence 1
```

The comparison includes the surrounding commands and evaluated values. It pairs occurrences in log order, so use a scene with reproducible draw order. Use `--phase post` for post commands. Exit codes are 0 for equal traces, 1 for a difference and 2 for missing data or invalid arguments.

## Shader hunting

With the x64 Release DLL built, run the D3D12 and Vulkan harnesses on a GPU
that supports both APIs. The Vulkan build uses the Vulkan SDK. The check
selects and marks shaders in temporary directories without sending key events
or writing to the clipboard. It verifies the bytecode and readable text,
preserves edits on a second mark and checks that a missing binary is restored
alongside an edited replacement. On Vulkan it enables hunting by reloading
the configuration after the game has destroyed the compute shader module.

```bat
tools\harness\dx12\build.bat
tools\harness\vk\build.bat
python tools\harness\shader-scope\check_mark.py
```
