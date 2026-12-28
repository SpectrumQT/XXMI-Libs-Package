# Shader callback scope

## Material rendering

Build this harness and the D3D12 and Vulkan harnesses in their default
locations. Use a fresh output directory. The material check needs the
DLL dependencies under `Dependencies` and a Vulkan device for `vk`.
For `dxil` and `vk`, build the x64 Release `cmd_Decompiler` project
or supply `--assembler PATH`. The harness assembles DXBC fixtures
with fixed temporary register layouts that an HLSL compiler may change.

```bat
python -B tools\harness\shader-scope\check_material.py --exe tools\harness\shader-scope\bin\harness.exe --dll x64\Release\d3d11.dll --output C:\temp\material-results
```

Use `--api dx11 dxbc dxil vk` with any subset to limit the run. This compares
captured pixels or checksums against direct bindings, a skipped draw and the
original scene. It checks automatic slot selection, restoration, conditional
resource selection, cutout thresholds, emission, alpha, tint, HSV, blend modes,
output selection, unavailable UVs and occupied effect slots. The direct
output fixture compares the inferred slot with an explicit binding.
The DXIL case also declares target 3 before target 0 to check both the
sample query and emission routing. D3D11 checks numeric pass aliases,
automatic slots with IniParams disabled and role registration after
invalid sections. It reuses a populated shader cache after switching
between two dynamic sample selectors with the same candidate range.
Arithmetic outputs and disabled automatic selection must retain the
original image. On D3D12 and Vulkan the same pipeline switches from
cutout to emission between draws.
The Vulkan projection cases feed a legacy replacement a calculated scale
and a sampler. They compare its pixels with a direct texture binding and
check that an unresolved register restores the original output store.
The inference cases use the game's sampler. DXIL encodes a normalized
vector in a secondary RGB output and Vulkan projects a normal onto two
axes. A second candidate must leave the original pixels intact on both
backends. In the unique case a provider uses its shader filter index and
pre-draw command list to bind the sampled texture. The tint case reads a value
saved by a post-draw command on the previous draw. Both cases compare images
across two launches in the same cache directory.

The sample projection cases resample a gradient using the original UV and
gate the replacement on the original sample alpha. A shader that multiplies
all channels by 0.25 catches use of the final alpha in place of the sample
alpha. A shader blending several lookups must retain its unpatched output.

The conditional replacement cases compare a translated lookup against direct
binding before a 0.25 color multiplier, both with a mapping and with only
the legacy provider. The automatic cases reject the wrong input register
and a pattern tied to a synthetic temporary number. Cold and warm launches
must produce the same pixels. A second shader contains two biased
lookups and one explicit LOD lookup of the same texture. Only the explicit
LOD lookup may change. An unbound alternate view, a change to the UV operand
or an ambiguous bias match must preserve the original pixels.

The `modulated_update` cases edit a captured sample before the game's
0.25 multiplier. A disabled flag or a fixed temporary must preserve
the original color. The order case swaps red and green before cycling
the channels. Either edit alone produces green, both in DX11 insertion
order produce blue, and reversing that order produces red. The exclusive
case checks a pattern that no longer matches after the first insertion.
The conflict case rejects a third provider that treats a texture slot as
a typed buffer. The alias case edits the sample supplied by a native
material. These comparisons also run with a warm cache.

The `pair_update` cases use the same arithmetic
before a two-texture blend. Matching both lookups must leave the blend
unchanged. The `direct_update_gradient` case samples an additional
texture with the captured coordinates and sampler. Both the blend and
gradient comparisons repeat with a warm shader cache.

The `pair_repeat` cases use two biased reads with one texture and sampler,
first with ZY and then with XY from the same input. The checks compare a
channel edit on the first read, a substitution on the second, both operations
together and an ordered two-slot replacement against direct bindings.
A pattern accepting either coordinate pair must preserve the original image.

The `pair_scaled` cases combine a conditional coordinate choice with XY
scaled by a uniform Z component. They compare an ordered substitution
and a separate edit of the scaled lookup against direct bindings. A rule
requiring the Y component must leave both reads unchanged.

The `guard_` cases compare a shader containing a discard and a scalar
minimum with solid red, solid green and a skipped draw. They exercise
the two conditions independently and together. The threshold selector
requires a constant offset, an ordered comparison and a Boolean AND.
A mismatched reference or an implicit previous destination must preserve
the original pixels. The checks repeat after a second launch.

The `limits_` cases compare two scalar minima from different uniform
rows. The shader lists the higher row first and the rule checks a lane
of the first row in FXC order. Independent flags and integer counters select the replacement
for each result. Updating both produces red. Updating only one discards
the pixel. Disabled flags and an unbound row in the second update must
both leave the original green output intact.

The `predicate_` cases render a shader with two consecutive conditional
discards. A static uniform comparison identifies the first. Red passes
when the corresponding flag is set. Magenta still triggers the second
discard. A cleared flag, a different uniform lane or a bare discard
selector must reproduce the skipped draw.

The `combined_` cases use a single rule to replace a scalar limit and
gate a second calculation that can discard the pixel. With a red texture,
a complete replacement yields red, an isolated discard edit yields green
and an isolated limit edit leaves the pixel discarded. A magenta texture
keeps the original green result visible when the flag is cleared or the
discard calculation has the wrong bound. A mismatched first comparison
and a replacement that drops the intervening test must remain inactive.

The `unit_` cases capture a direction from a shared length calculation.
The result must use the correct vector components and matrix orientation.
Changing the minimum squared length or referencing a row outside the
basis must leave the original color unchanged.

The `matrix_` cases capture a transformed normal or repeat the transform
in the replacement. The shader reads the matrix inside a conditional
branch. Its local loads cannot be reused at the merged color output.
The cases exercise mask UVs, cube dimensions and mip counts.
An unnormalized vector, a different row or an unrelated buffer read must
preserve green. A nested branch reads an undefined temporary component.
Only pixels taking that branch must keep the incoming green color.

The `view_` cases pair a camera-relative initializer with a color
selector. Both a packed position and three separate W inputs must
produce red. Reusing the same position for length and direction must
also work. Conflicting positions, an absent initializer, an unmatched
output, a wrong axis or nonconsecutive rows must preserve green.

The `prior_` cases run the D3D11 and native harnesses in one cache
directory. Two D3D11 shaders retain different inputs when the same
limit is skipped. Both must produce red with their respective inputs.
A missing record, a changed replacement, conflicting D3D11 observations
or a cleared flag must preserve green. The conflict case removes the
profile snapshot and reconstructs it from both warm entries, reversing
the order, repeating a shader and synchronizing two writer processes.
Every reconstruction must equal the cold snapshot byte for byte.

The DXIL tint case removes the translation provider before late pipeline
registration. It restores the file while the harness is paused, reloads
with hunting 0 and 2, and compares descriptor and stream creation with
an unchanged geometry shader. A separate run drops and recreates the
pipelines before recording draws to check registration after discovery.

`build.bat` also runs `recovery.exe`. It exercises retry deadlines across
the 32-bit frame boundary, equal-deadline ordering, cancellation, inactive
pipelines, competition between compiler and driver work, explicit reload
and device loss.

The `modulated_chain_` cases use three distinct direct bindings as
references. They check a later pattern that wraps a successful automatic
or mapped replacement. Binding only the second view must still select it.
A missing first match must leave the original sample intact. An invalid
second UV or an unbound second view must preserve the first replacement.
The reverse cases put the consumer before the producer in namespace
order, including a chain of three groups. The middle group binds its view
in a callback. Both launches must reproduce the direct binding reference.

The `modulated_vertex` cases compare a DX11 register insertion against a
native vertex position offset. The cold and warm runs must match the
native result. A mapping to the wrong lane and two competing providers
must both leave the geometry unchanged.

The `modulated_translate` cases render a position that depends on both the
local and translated Y values. With the rule enabled, the result must match
the native position offset on both launches. Disabling the rule or selecting
a different buffer row must preserve the original position.

The chain and parallel cases average two positions. In the chain, the
second transform consumes the first result. Editing only the second
position would produce half the expected displacement. The parallel case
uses independent positions and must remain unchanged. A selector requiring
an immediate return must also leave the repeated sequence unchanged.

The `modulated_dot` cases read a uniform row before a conditional branch
and update a transformed position after the merge. The position must match
the native offset on cold and warm launches. Reversing the XYZ inputs to
the next dot product or requesting an unavailable row must preserve the
original geometry. In `modulated_dot_shared` the original DXIL shader and
the translated update read different components of the configured IniParams
texture. Both offsets must contribute to the final position.

The `modulated_product` cases seed the shader cache through DX11. Packed
XYZ and split Z layouts must match a reference displacement with different
contributions from Z. Missing, conflicting or mismatched observations and
a split Z read that contributes to Y must leave the image unchanged.
Conditional products use the selected coordinates on both native backends.
The DXIL indexed cases distinguish a Y-only edit that preserves the
fourth dot product from a YZ edit that moves its row reads out of range.

The `modulated_rotate` cases compare a conditional XY rotation with native
position edits. They cover a swizzled vector write reading the configured
IniParams slot without a local declaration and two registers listed in
reverse order with an explicit constant buffer input. A different IniParams
slot, a disabled rotation, a missing marker or a duplicate component must
preserve the original geometry.

The `modulated_alias` cases bind a native fabric material through a
computed texture slot. A dependent pattern must select its own view on
cold and warm launches. A different condition component or an unbound
view must keep the native result. Overwriting the physical view or
clearing the material must deactivate the alias. A direct replacement
must still match when it also sees the original sample in a projected
branch. The callback cases select the replacement from a conditional
command list using the projected group's filter. An explicit draw must
run the paired post command before the caller clears the material. The
following draw must see the original texture and no projected filter.

The `translated_cube` and `translated_array` cases put green on the +Z
face or layer 1 and red everywhere else. They exercise explicit and
implicit LOD sampling on DXIL and Vulkan, including a second launch.
`translated_dead` verifies that a discarded sample using occupied slots
and an unused raw UAV declaration leave the color insertion usable.

`translated_buffer` selects the green element of a float4 buffer with a
converted, swizzled index. `modulated_vertex_buffer` binds a float4 position
offset and a scalar color multiplier at the same register number in different
stages. Its output must match the constant vertex offset on cold and warm runs.

The `translated_raw` cases read a swizzled vector from a byte offset
using literal and computed addresses. A misaligned literal and an atomic
operation must preserve the original color. On DXIL and Vulkan the first draw of
`translated_raw_write` stores the green vector in a separate range and
keeps the original output. Only the second draw reads that range back
for color. `translated_raw_preserve` leaves the write branch inactive.
`translated_raw_clear` clears the buffer between draws and shows green
only when both the initial red and stored green components read as zero.

`direct_flow_raw` passes a component from a raw load through a shared
projection that also uses a typed buffer at t127. It checks the resulting
bits before selecting the green texture.

`direct_projected_write` and `direct_projected_read` use the same
conditional replacement with two input mappings. The first captures
the sampled red value, swaps its first two lanes and stores it. The
second draw reads the stored green value. The other mapping selects a
read-only branch that swaps the lanes of the initial red buffer on load.
Both must match `direct_reference` on the first and second launches.

The `direct_flow` cases compare a shared projection with a direct green
texture binding on DXIL and Vulkan. A producer scales the sampled alpha,
a second group copies it to blue and an overlay tests that value. The
producer's filter selects the binding through a callback. A consumer
that reads only red must leave that callback inactive. A write to an
undefined UV lane must roll back the preceding alpha edit in the same
group. A pattern requiring the original return must still match on its
own. The resource cases multiply a texture's green channel by an
IniParams value and test the result against 0.25. They cover a declared
sampler, an inherited game sampler, an unused result and an overwritten
sample whose bindings overlap the game's slots.

The `direct_flow_branch` cases query the size of one texture and read
color from another. A nested condition yields 0.25 when the first
texture is bound. The fallback produces 0.5 when it is absent. Reading
only an unchanged lane must leave the producer filter inactive. An
unterminated update between the producer and consumer must preserve the
previous result.

The `direct_flow_type` cases pass an unsigned texture width and a copied
comparison mask between providers. A third provider reads a mixed branch
result as integer bits when the texture is bound and as a float when it
is absent. Both results must select the green reference. All `direct_flow`
cases run twice with caching enabled.

The `outputs_` cases use a shader with two float4 outputs. The first
rule reads one output and writes both without a callback. A missing
output must preserve the original image. The capture cases exchange RGB
through private temporaries after a vector normalization. Changing a
captured source must reject the entire edit. Vulkan also checks the
second color attachment directly. The packed cases distinguish the
direction stored in RGB from another normalized vector used in lighting.
The conflict cases preserve the original image when the output does
not identify one direction. The DXIL fixture switches encodings across
a branch and checks both unused in-range and out-of-range uniform rows.

The `ir_chain` cases on DXIL and Vulkan read a texture into alpha,
test that alpha in a separate discard-only group and select green in
a third group if alpha still equals 0.25. The two discard conditions
must match the skipped draw and the green reference respectively.
Replacing the middle group with a read from an unavailable input must
preserve both surrounding edits. Each case checks cold and warm launches.

The UV cases use a gradient texture to distinguish displaced coordinates
from the direct input. The reference binds the gradient at the original
slot. Automatic replacement must match that reference on both launches.
An unbound alternate view, a pattern with the wrong offset sign or a
replacement that changes the coordinate must preserve the original image.

The normal map cases compare a red-times-alpha decode with direct
texture substitution. They check fallback with an unbound view and
reject the same calculation using blue in place of alpha.

The paired lookup cases weight the samples by 25% and 75% so that a
swapped binding changes the image. They compare automatic replacement
against direct binding of both textures and of the first texture alone
when the second replacement is unbound. A UV change in the second
rewrite must preserve the entire original image.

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
The pair fixture combines two lookups with weights of 0.25 and 0.75.
The blend cases edit the sum or read both original samples in the edit.
An incorrect weight or a fixed destination register must preserve the
unmodified image.
The missing-output case checks that an unsupported emission layout leaves
the independent cutout active. Rebuild the Vulkan fixtures to generate
`ps_mrt.spv`, `ps_signal.spv`, `ps_bias.spv`, `ps_direct.spv`, `ps_pair.spv`,
`ps_dynamic.spv`, `ps_repeat.spv`, `ps_scaled.spv`, `ps_guard.spv`, `ps_predicate.spv`,
`ps_combined.spv`, `ps_prior.spv`, `ps_matrix.spv`, `ps_unnormalized.spv`,
`ps_unit.spv`, `ps_outputs.spv`, `ps_view.spv`, `ps_view_packed.spv`,
`ps_view_ambiguous.spv`, `vs_view.spv`, `ps_limits.spv`, `ps_offset.spv`, `ps_dither.spv`, `ps_decode.spv`,
`ps_decode_blue.spv`, `ps_uv.spv` and `ps_branch.spv`.
The dynamic fixture uses independent XY or ZW choices and a shared
bias from two uniform rows. It checks both texture substitutions and
an edit reading the bias. A wrong row, a requirement for a shared
condition or a replacement that changes the bias must preserve the
original image. The branch
fixture writes to the same color output from two branches and checks
emission across the image. The bias fixture compares
repeated biased samples, an explicit LOD lookup after the discard and a
material pass guard with a direct texture binding. The D3D11 shadow fixture
compares the discard mask with a direct binding. The clipped and eye
fixtures use local layouts to select samples after discards and repeated
mask lookups. A skipped draw checks the pass after selecting a glow map.
Split sample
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

The paired sample tests translate a guarded two-texture replacement.
The harness compares rendered images with direct overrides, including
an unbound second texture, an inactive switch, alpha rejection and
conditional color. Altering a UV or testing the dimensions of a different
texture must leave both samples intact. The second launch uses the same
cache and must produce the same pixels.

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
`vs-cb0->Uint(0)` and `vs-cb0->Float(0)` return `-1` under D3D11.

`dx12/slices` uses three adjacent 64-byte typed views in a 192-byte
buffer. The mod accumulates 701 and 703 into the second range and 702
into the third. Each expanded stream needs 96 bytes. A native dispatch
writes the first range. The left half must draw red using both expanded
streams. A four-byte copy inside the third range invalidates that output
before the right draw, leaving the right half black. `dx12/indirect`
uses a dispatch-only command signature for the disjoint write to the
first range and the overlapping write to the third range. It must
produce the same two halves. Run the four constant-buffer cases with
`--cb-only`.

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

## Shader fingerprint reference cases

Build the x64 Release solution and the CPU DX11 harness first. The CI
entry point below takes a fresh output directory. It runs feature and
token checks, captures and replays originals, generates Family selectors
and verifies callbacks, patch gates, reloading and replacement pixels on WARP.

```bat
tools\harness\cpu\dx11\build.bat
tools\harness\shader-scope\check_fingerprints.bat C:\temp\fingerprint-check
```

The Windows SDK DXC may lack SPIR-V code generation. CI reads the
precompiled modules in `testdata/shader-fingerprints`. To regenerate them,
run the source build below and copy the resulting `*.spirv` files to that
directory. The checked fixtures use DXC 1.9.0.5512 and, for the SSBO and UBO
cases, `glslangValidator` from Vulkan SDK 1.4.363.0.
A local Vulkan rendering check also requires the Vulkan harness in its
default build directory and a SPIR-V capable DXC on PATH.

```bat
python -B tools\harness\shader-scope\check_fingerprint_vk.py C:\temp\fingerprint-check\features.exe C:\temp\fingerprint-check\cases
```

See the [INI guide](../../../docs/ini-language-extensions/shader-fingerprints/README.md)
and [measurement notes](fingerprint-measurements.md).

### Build all inputs from source

Build the x64 Release DLL and the scope harness. Run with FXC from the Windows
SDK and a DXC with SPIR-V support (for example from the Vulkan SDK) on PATH.
Use a new output directory for each run.

```bat
python -B tools\harness\shader-scope\fingerprint_cases.py --exe tools\harness\shader-scope\bin\harness.exe --dll x64\Release\d3d11.dll --output C:\temp\shader-cases
tools\harness\shader-scope\check_features.bat C:\temp\shader-cases
```

The corpus contains DXBC, DXIL and SPIR-V versions of the same HLSL entry
points. The CPU check links the same library as the DLL and checks interfaces,
resource ranges, stripped binaries, truncation and SPIR-V entry selection.
It also checks indexed matches across all three formats, changes to case
and default UV values, discard thresholds, sample coordinates and color
channels. The texture mapping cases swap output roles between two
otherwise identical views and require rejection when a role is missing.
The DXBC atlas cases change tile width and the separate opacity parameter
index while preserving the texture layouts.
The DX11 WARP baseline draws each map variant with no override, the
reference hash and a declaration pattern. A skipped draw produces a black
target. Removing reflection changes the hash. The pattern accepts a cutout
pass with the same outputs and rejects a pass missing one channel.

`cases.json` records the DLL digest, input binaries, roles and pixel counts.
Use the reference and training rows to build a rule. Keep the evaluation
rows separate. The different formats of a source share its split. The
stripped copy is a metadata stability check, not a new game version.
Use separately identified game captures to measure update coverage.

## Vertex transfer controls

Build the D3D12 and Vulkan harnesses and run the following command with
a fresh output path. The Vulkan variants use the Vulkan SDK's `dxc` on PATH.

```bat
python -B tools\harness\shader-scope\check_transfer.py --dll x64\Release\d3d11.dll --output C:\temp\transfer-results
```

Both backends use `transfer.hlsl`. The D3D12 harness reads this file from
its working directory. The `transfer` option draws an affine object transform followed
by a scene transform. The vertex shader forwards UV and writes a zero vector
to a second interpolator. Use `transfer-matrix`, `transfer-uv` and
`transfer-output` to change a single relation with the same declarations.
Compare each variant with its own unmodified and skipped captures. The
matrix variant changes depth and can produce the same color as the original.
A selector that requires the temporary register `r0` must leave the draw
unchanged. Neither native representation identifies that register.

## Conditional discard

Use the same harnesses and DXC installation as the vertex transfer check.

```bat
python -B tools\harness\shader-scope\check_discard.py --dll x64\Release\d3d11.dll --output C:\temp\discard-results
```

The check compares a dot product, an indexed constant-buffer difference
and a maximum gated by a comparison. It varies the original condition,
the IniParams switch, and the presence and activation of an optional mask.
The Vulkan dot-product pass has no color output and uses an occlusion
query. The DXIL version uses a color target and starts without resources.
The conjunction uses eager evaluation. Short-circuit branches do not
prove that the same operations run on every path.
The indexed case also shifts the base row by one. The selector for row
zero must leave the discard intact and the selector for row one must
apply the guard.

The combined case passes the vertex callback's phase to the pixel guard
on the same draw. A matching transfer must expose the original geometry
even when the original pixel test would discard it. Swapping the UV
components must leave the discard active. The endpoints are the two
unmodified reference shaders.

## Related integration checks

Use the following controls to distinguish shader selection, resource
identity and command submission. A classified provider still needs a
matching shader, live bindings and a successful draw.

| Check | Observable result |
| --- | --- |
| `check_transfer.py` | Matrix, UV and output controls isolate vertex matching. A separate draw tests constant ranges, spatial cells and explicit unbinding. |
| `check_material.py --api dx11 dxbc dxil vk` | Direct bindings and unmodified scenes provide references for material edits. Dependent rules see declarations from successful edits in order. |
| `dx12/check.sh outputs game-targets side` | Split capture and composition preserve depth across a game clear and leave the next game draw intact. A wait covering capture remains valid after an unrelated copy. A wait recorded too late must leave the captured layers unused. |
| `vk/bin/bindings.exe --batched --timed --srv-changes --original-formats` | A format lookup followed by handle reuse must resolve the original view for single and batched reads. A new draw must see the replacement. |
| `dx12/check_dxil_cache.py run` and `vk/check_reload.py run` | Check cache invalidation and live reload separately. The Vulkan run folder needs `Desktop.channel=1` and the CPU harness client. |

Run each backend check from its own harness directory after building and
running its setup script. The shader-scope scripts take the paths shown
above. These fixtures cannot establish that a game's current shaders
match a provider, that a hash-only hook ran, or that the game supplied
the required depth buffer.

## Shader rule inventory

Run the inventory against one or more Mods folders. Use a new path for the report.

```powershell
python -B tools/harness/cpu/shader_inventory.py C:\ModsA C:\ModsB --output inventory.json
```

The tool reads INI files with the harness parser. It skips files and directories
starting with `DISABLED` unless `--include-disabled` is set. It records legacy
replacement groups, shader models, declared resource kinds and instruction
counts. `groups_by_opcode` counts a group once per opcode, including separate
copies in different files. The report contains local paths.

The separate `match_only` array lists legacy selectors with a shader model
and no replacement, inserted declarations or native pattern. An empty
pattern list means that no legacy expression was found. The instruction
hints flag common literal opcodes in expressions for manual inspection.
They do not evaluate the regex or predict a match. Only replacements
contribute to the group counts and compiler probes.

The default scan records the presence of `run`, `checktextureoverride`,
their pre/post variants and
`filter_index`. The `restrictions` field describes the shape of the source.

For compiler decisions, build the Vulkan harness and supply a local DLL.
This mode requires a Vulkan device and uses `ini_params = 120`.

```powershell
tools/harness/vk/build.bat
python -B tools/harness/cpu/shader_inventory.py C:\ModsA C:\ModsB --dll x64/Release/d3d11.dll --output routes.json
```

The probe creates temporary INIs with synthetic names. It passes shader models,
temporary names, DX12 match keys, declarations and legacy patterns to the DLL.
It omits mod commands, includes, resource files and native patch bodies. Empty
markers preserve Vulkan precedence by file and folder. Native groups that
also contain legacy replacements are reported separately.

| Route | Meaning |
| --- | --- |
| `ir` | The shared compiler accepted a direct insertion. |
| `cutout`, `atlas`, `recipe_candidate` | A specialized converter recognized the pattern. |
| `sample_candidate` | The provider can be tested against reconstructed texture samples and shared mappings. The full pattern and replacement must still match a specific shader. |
| `header_candidate` | The provider can insert a discard after the declarations. Its pattern must preserve the entire header and its input and sampler references must resolve on the selected shader. |
| `normalization_candidate` | The selector may capture a length and direction. The native shader must supply a unique self dot product and scale pair, accessible direction and compatible constant buffer rows. |
| `transform_candidate` | The selector describes a possible normal transform. The native transform or a camera-relative initializer must provide three verified rows to a matching consumer. |
| `guard_candidate` | The template can be tested against a scalar limit or an existing discard. The full selector, original operation and both alternatives still have to match. |
| `vertex_matrix_candidate` | The selector may capture a matrix product. Translation requires a matching DX11 register observation and a unique native product that satisfies the selector. |
| `vertex_dot_candidate` | The selector may capture a four-component transform. A unique native site must consume its XYZ results in order with three consecutive uniform weights. |
| `vertex_translation_candidate` | The vertex rule may insert an update between a vector offset and a multiply. Both rows and the source component must match. Repeated sites require a dependency on the first translated position and a selector that edits only the first occurrence. |
| `projection_candidate` | A shared mapping can consider this group. Vertex insertions require a native operand for every mapped register component. A candidate alone does not establish a match. |
| `unsupported`, `invalid` | The compiler found no applicable path or rejected the group. |
| `native_file`, `native_folder` | Vulkan gives a native file or folder precedence. |
| `native_declared`, `not_probed` | The source declares a native pattern. The probe skips that group. |

`ir_rejection` identifies the direct compiler check that failed when it ran.
`projection_rejection` records the rejected declaration or group restriction
for a shared mapping. The two checks run independently. A failed direct
selector may still have an eligible mapping. The `rejections` summary counts
each reason separately for the two stages.
The inventory does not evaluate include conditions or test game shaders.
Counts include separate copies of a group. Use a rendering test to check
actual shader matches, resource bindings and command timing.

### Captured shader reports

Pass one Mods root and the matching report directory from a single run.

```powershell
python -B tools/harness/cpu/shader_inventory.py C:\Capture\Mods --runtime C:\Capture --output observed.json
```

The tool reads the available `dx12_report.txt`, `vk_report.txt` and
`d3d11_log.txt` files. Enable the corresponding hash dump for patch records
and info logging for section sources. Each group's runtime entry lists
observed shader hashes by backend. Source records distinguish groups
with the same qualified name across files.
If the same name has multiple source files across reloads, the report
marks the attribution ambiguous. Use one configuration per capture.

`runtime.ir_rejections` and `runtime.projection_rejections` list reasons
observed during loading. A direct compiler rejection can coexist with a
successful inferred patch. A section name alone proves only registration.
An empty entry means no evidence was found. Shader failures remain at report level
because a failed shader can include several groups. Patch records describe
shader generation. Pipeline creation, draw execution and visual equivalence
require separate checks. Use `--dll` with `--runtime` to compare compiler
routes and observations without running commands from the original mods.

To check an automatic legacy patch against a captured
fragment module, use `VkSpirvPatchFile` mode 3 with the same declaration and pattern
record format as mode 2. Supply the original pixel shader model, temps and
legacy Pattern and Replace records without a SpirvPattern. The return
values are 0 for a validated patch, 1 for no match and 2 for failure.
This check does not execute mod commands or render a frame.
