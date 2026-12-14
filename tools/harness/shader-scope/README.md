# Shader callback scope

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
