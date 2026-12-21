# SPIR-V Shader Regex

**XXMI DLL** can patch the SPIR-V vertex and pixel shaders of Vulkan games with ShaderRegex groups, as 3DMigoto patches D3D11 assembly.

A ShaderRegex group with at least one `SpirvPattern` subsection is a SPIR-V group. D3D11 and D3D12 never apply it, and the Vulkan path applies nothing else, apart from the D3D11 patches it [converts](#d3d11-patches-of-mods-on-vulkan). Put SPIR-V groups in their own file: a DLL without this feature disables the group with a warning and does nothing else.

The feature needs `SPIRV-Tools-shared.dll` next to `d3d11.dll`. Without it SPIR-V groups patch nothing.

## Where the patched shader is used

* Only mod draws use it, never the game's own draws, and only draws that do not set their own `vs` or `ps`.
* Each stage is decided on its own, by the groups for that stage (their `shader_model`):
  * A mod draw wants the patched shader of a stage when it has a texture bound for that stage (`vs-tN` or `ps-tN`) at a `t` register that a group for the stage declares in `InsertDeclarations`.
  * If a group for the stage declares no texture (only the IniParams or a sampler), every mod draw wants the patched shader of that stage. Translated pixel programs and shared mappings also run this check on every mod draw because their textures can be optional. Such a group has to keep the game's behaviour unless an IniParams value that the mod sets for its draw says otherwise, as the [vertex shader example](#vertex-shader-example) does.
  * The draw then uses the patched shader if the game's shader of that stage was patched. A draw can use a patched vertex shader and a patched pixel shader together.
* Shaders are patched and their pipelines are made on a worker thread, when a draw first needs them. Until then the draw uses the game's shaders, so the patch can be missing for the first frames.
* A declared texture is taken from the stage of the patched shader that reads it, from the pixel shader's if both do. If the game's shader of that stage already uses that `t` register, the patched shaders are not used for that draw.
* `vk_report.txt` counts the mod draws that wanted a patched shader. Draws that want one only because a group declares no texture count only when the game's shader of that stage is patched or still being patched.

## D3D11 patches of mods on Vulkan

The Vulkan path makes SPIR-V groups of the D3D11 ShaderRegex patches it recognises, each time the configuration is loaded, and uses them as if they were in the mod's folder. Nothing is written to the mod. D3D11, D3D12 and the other importers never run this.

The [shared D3D11 patch compiler](../dxil-shader-regex/README.md#d3d11-patch-translation)
accepts pixel shader insertions with command lists and `filter_index`.
For both direct translations and shared input mappings, Vulkan checks the
shader before linking the original provider's commands. This lets a pre-draw
command bind the first texture the patch needs. The worker records each
successful group with the validated module. A subsequent frame links the
commands in INI order. The shader cache preserves these group names.
The command list and filter index apply to a whole module hash. Vulkan skips
these links for modules with multiple entry points to keep one entry point's
commands from affecting the others.
It reads `v0` from `FragCoord` when available, maps `v1` to input location 0 and subsequent registers to consecutive locations,
and maps `oN` to output location N. A patch can read and update several
float4 outputs. Each referenced location must have one direct store in
the same block. The patch combines these writes at the last affected
store. A combined discard and color edit requires this store to precede
`OpReturn` immediately so that splitting the block preserves control flow.
For [declaration insertions](../dxil-shader-regex/README.md#d3d11-patch-translation),
the sampler number follows the order of samplers in the reflected D3D11
declarations. A captured sampler must resolve to a separate sampler variable.
Combined image samplers and descriptor arrays occupy their slots but cannot
supply a standalone sampler for a new texture.
A legacy patch that needs intermediate shader values can use a [shared input mapping](#shared-input-mappings).

The following specialized conversions take priority on Vulkan.

  * the cutout mask of `CutoutMask.ini` (Zhuang Fangyi Ink Cheongsam, Liino Moonlit Violet and their copies), with any IniParams index, mod id, mask register, channel and threshold;
  * `[ShaderRegexSmoothNormalColor]` of Si FGO lancer Melusine and its copies, with any IniParams index and mod id. It patches the outline vertex shader to take the normal made of the vertex colour when that IniParams value is set. The declaration checks of the D3D11 pattern become the `Pattern` subsection of the Vulkan group.
* A patch is not converted when its ini has sections of its own for Vulkan (a section name containing `Vulkan`), or when its folder has a SPIR-V group of its own: that group is used instead. Groups that only classify shaders need no conversion.
* `d3d11_log.txt` says what became of each patch:

```
ShaderRegex: [ShaderRegex\Mods\...\CutoutMask.ini\ZhuangCut] is used for Vulkan as [ShaderRegexZhuangCutVulkanV2] (cutout mask)
ShaderRegex: the D3D11 patch [...] is not used for Vulkan: no conversion knows this patch
```

  The converted groups are named after the D3D11 group with `Vulkan` added (and for the cutout mask the width of the TEXCOORD it reads, `V2` or `V4`). That is the name the log gives when one of them patches a shader.

### Automatic vertex translations

The [vertex translation matcher](../dxil-shader-regex/README.md#automatic-vertex-translations)
recognizes an `OpFAdd` of a computed vector and a uniform row, followed
by `OpCompositeExtract` and `OpVectorTimesScalar` with a second uniform row.
A direct column load requires a statically indexed column-major matrix
with a 16-byte stride. Constant buffer numbers follow the order of uniform
buffers in the reflected declarations. A shader with a different declaration
order can therefore require a different selector even when the Vulkan
binding numbers match. The patch preserves each vector's fourth component.
Repeated translations follow the same first-occurrence and dependency
checks as DXIL. The dependency must stay in one SPIR-V block.

### Automatic vertex dot products

The [vertex dot product matcher](../dxil-shader-regex/README.md#automatic-vertex-dot-products)
requires four `OpDot` results with the same second vector. A four-component
`OpPhi` result can supply that vector after a merge. An `OpCompositeConstruct` must collect them in order and an `OpVectorShuffle`
must select XYZ for the following three-component `OpDot`. Its weights
must come from the same lane of consecutive uniform rows. A replacement
can reuse an aligned `vec4` uniform load that dominates the insertion.
A missing load or a different component order leaves the shader unchanged.

### Automatic vertex matrix products

The [vertex matrix matcher](../dxil-shader-regex/README.md#automatic-vertex-matrix-products)
uses the same cached DX11 register observations and component checks.
SPIR-V must supply four `OpDot` results from a common input and an
`OpVectorTimesScalar` product. Each subsequent term must use
`OpVectorTimesScalar` with `OpFAdd` or a GLSL `Fma` on the previous result.
Three consecutive scalar `OpSelect` instructions can choose constants or
the first three dot products under one condition. The patch runs after
the selection. A DX11 layout that reuses Z as a relative row index is
unsupported on this path and leaves the SPIR-V unchanged.

### Shared input mappings

Vertex shaders use the [vertex register mapping rules](../dxil-shader-regex/README.md#vertex-register-mappings).
Use `vs_5_0` and `spirv_projection` in a separate folder from the providers.
Capture one scalar SPIR-V ID per component. Every ID must be available
before the first marked instruction.
The following pattern selects the second component of the test shader's
position vector. Restrict a game mapping to the actual position calculation.

```ini
[ShaderRegexPosition]
shader_model = vs_5_0
spirv_projection = add r3.xyw, -cb1[5].xyxz, cb2[3].xyxz\n@value r3.y\nmov r3.w, r0.x
[ShaderRegexPosition.SpirvPattern]
(?<head>^%\d+ = OpCompositeConstruct %zz_v4float %\d+ )(?<y>%\d+)
[ShaderRegexPosition.SpirvPattern.Replace]
${head}@zz_value(${y})
```

For `@value r3.xy`, capture both operands of the same vector constructor.
The following subsections replace the single-component example above.

```ini
[ShaderRegexPosition.SpirvPattern]
(?<head>^%\d+ = OpCompositeConstruct %zz_v4float )(?<x>%\d+) (?<y>%\d+)
[ShaderRegexPosition.SpirvPattern.Replace]
${head}@zz_value(r3.x,${x}) @zz_value(r3.y,${y})
```

The same named operands work across registers. If the insertion reads
`cb1[5].x`, declare `dxbc_cb1_5_x` in `temps` and supply a `%zz_float`
definition before the first use, as for pixel mappings.

Use `spirv_projection` in a `ps_5_0` group with a `SpirvPattern`. Keep the
mapping in a separate folder from the DX11 providers. Restrict it to the
intended shader pass with declaration checks in `Pattern` and instruction
checks in `SpirvPattern`. A mapping supplies the DX11 instructions a family
of providers expects to capture. It follows the [DXIL projection rules](../dxil-shader-regex/README.md#d3d11-patch-translation)
for matching, arithmetic and insertion before `ret`.

For [automatic normal transforms](../dxil-shader-regex/README.md#automatic-normal-transforms),
the SPIR-V matcher follows three `OpVectorTimesScalar` products and two
`OpFAdd` instructions. Each scalar must come from the corresponding
component of one normalized three-component vector. Both output axes
must use the same consecutive uniform rows. This path needs no
`spirv_projection` entry. Cube and 2D size queries use
`OpImageQuerySizeLod` for width and height and `OpImageQueryLevels`
for the mip count.

For a camera-relative transform, the matcher traces `Normalize` or
`Length` to an `OpFSub` and checks the encoded normal output separately.
The three inferred rows must fit in the same array of four-component
vectors as the camera position. The array must have a 16-byte stride.
The patch reuses the access chain prefix and changes only its last index.

For [redirected output writes](../dxil-shader-regex/README.md#capturing-multiple-outputs),
a single GLSL `Normalize` can provide the three direction components.
The matrix must start at the declared row of the corresponding reflected
uniform buffer. With multiple directions, exactly one must feed an RGB
output encoded as `n * 0.5 + 0.5`. The direction must be available at
every output store modified by the edit.

The [length and direction path](../dxil-shader-regex/README.md#vector-length-and-direction)
requires a shared `OpDot` and `InverseSqrt` feeding scalar and vector
products. The insertion can read a uniform 4x4 float matrix with a static
access chain and a 16-byte matrix stride. Extraction respects the member's
row-major or column-major layout. The matcher checks control flow to
the color store and skips functions with non-default switch cases it
cannot trace. Keep the provider's parameter declarations and commands
enabled so every requested IniParams index is available.

Set `projection_normal = r1` to infer the three components of a normal used
in octahedral projection. Choose an unmasked temporary from `r0` through
`r4095`. The matcher follows the original SPIR-V IDs from a two-axis division
back to a normalized vector `n`. Its denominator must replicate
`dot(abs(n), float3(1, 1, 1))`. The two distinct axes and the denominator must
come from the same vector. The mapping requires a unique candidate in the
entry function. Use pass guards to identify the coordinate space.

The `projection_sample` and `projection_uv` keys follow the same
[register conventions as DXIL](../dxil-shader-regex/README.md#d3d11-patch-translation).
Use `spirv_projection` to describe the instructions. The matcher traces
the color location in the selected entry point to a single float4 sample
from a 2D image. It accepts implicit and explicit LOD operations and can
follow multiplication by shader inputs or constants. It reuses the original
sample result and its float2 coordinates. An ambiguous store or a blend
of multiple samples leaves the provider inactive.

[Conditional limits and pixel discard](../dxil-shader-regex/README.md#conditional-limits-and-pixel-discard)
use the same DX11 rule syntax on Vulkan. Scalar `FMin`, `NMin`, `FMax`
and `NMax` retain the native operation. Its consumers receive a selection
between that result and one original operand or a conditional assignment.
For limits with two static uniform inputs, the translator can reuse a
loaded `vec4` or reconstruct its address from a scalar `OpAccessChain`
into a known four-component vector. Each assignment runs at its own
limit. A failed assignment rejects the group.

The optional lookahead
recognizes `OpFAdd` or `OpFSub` with a constant, followed by
`OpFOrdGreaterThanEqual` and `OpLogicalAnd`. A scalar `OpSelect` with
a nonzero float constant and positive zero can represent an AND with a
literal mask. A skipped write can [preserve the previous DX11 value](../dxil-shader-regex/README.md#preserving-the-previous-value-of-a-dx11-register)
when a matching D3D11 cache record identifies the input. A discard requires an
`OpKill` in an otherwise empty true branch with the merge block as the
false successor. A selector covering `ge` and `discard_nz` can identify
one of several kills by a direct `OpFOrdGreaterThanEqual` on a static
uniform component. The lookahead can require a second conditional
kill, a constant offset or an unsigned mask. The replacement changes
only the selected branch predicate and preserves the original blocks.

[Conditional discard offsets](../dxil-shader-regex/README.md#conditional-discard-offsets)
require a logical AND before the first kill. Its merge block must contain
a single-use scalar GLSL `Fma` followed by `OpFOrdLessThan` and a second
kill. A bitwise or logical AND must follow that merge. A float
`OpSelect` supplies the addend. A shared result, a variable addend or
an ambiguous match prevents the edit.

[Texture masks and ordered dithering](../dxil-shader-regex/README.md#texture-masks-and-ordered-dithering)
require a product with a direct uniform operand and a lookup indexed
by the unsigned X and Y components of `FragCoord`. The constant array
must be stored immediately before the indexed access. The dither kill
must rejoin the outer opacity test before the conditional samples.
An unrecognized lookup or branch leaves both edits unapplied.

[Conditional limits with a later discard](../dxil-shader-regex/README.md#conditional-limits-with-a-later-discard)
use the same rule on Vulkan. The two edits share one IniParams condition.
The discard calculation must end in `OpFOrdLessThan` feeding the kill
branch directly. A selection merge or another basic block between
the first limit and the discard calculation prevents the combined edit.

[Conditional texture sample replacement](../dxil-shader-regex/README.md#conditional-texture-sample-replacement)
can infer a single lookup or an ordered pair without a mapping. The same
pairing and fallback rules apply on both backends. The translator can
recognize an RGBA multiplier split into RGB and alpha operations when
both use the corresponding components of the same sampled value and
the same uniform buffer row. The translator uses the same logical
registers as the reflected declarations. Fragment input location zero maps
to `v1`. A direct load or a two-component shuffle from one input
can supply the coordinates. The two indices must address the first
source vector. Repeated reads of one image and sampler can match
independently when the original pattern distinguishes their coordinates.
An incomplete set of reads of the same binding or a tie prevents automatic
selection. For two different textures contributing to one output, the
[shared ranking rules](../../unified-shader.md#choosing-among-inferred-candidates)
can use a matching D3D11 blend observation. Uniform buffer references require a known, 16-byte-aligned offset. Native Vulkan
files and folders keep their existing precedence.

[Edits to a captured sample](../dxil-shader-regex/README.md#editing-a-sample-before-the-game-uses-it)
can use its coordinates and sampler without a mapping. The translator
keeps the lookup and gives its original result ID to the edited vector.
Later operations, including blends of several samples, use that vector.
Consecutive edits of the same lookup follow the shared insertion order.
The last insertion reads the sampled value first. A layout alias can
provide the texture without reserving the result for a single provider.
Implicit lookups accept both an omitted image operand mask and `None`.

The [weighted sum pattern](../dxil-shader-regex/README.md#editing-a-weighted-sum-of-two-samples)
matches an `OpFAdd` of two float4 `OpVectorTimesScalar` results. The
original samples remain available to the insertion. Only consumers of
the sum receive its edited value.

A single lookup can add or subtract a scaled offset from the input XY
pair. The translator matches `OpFAdd` or `OpFSub` with a two-component
`OpVectorTimesScalar` product. A subtraction must keep the input on the
left. Both the original and alternate samples use the same coordinate ID.
Scaled offsets are limited to single lookups.

[Conditional coordinates and computed bias](../dxil-shader-regex/README.md#conditional-coordinates-and-computed-bias)
work for single and paired lookups. A float2 `OpSelect` must repeat one
Boolean in both lanes. A two-input `OpPhi` must receive its values from
the true and false blocks of a structured selection. The translator
matches the incoming labels to those blocks regardless of operand order.
Both shuffles must read the same float4 input. An `OpFAdd` of two static
uniform row X components supplies a computed bias or explicit LOD.

An `OpVectorTimesScalar` can scale input XY by one uniform component.
The scalar can come from a direct float load or an `OpCompositeExtract`
of a float4 row. The reconstructed `mul` repeats the component in all
four lanes. Paired reads can combine direct, selected and scaled
coordinates from the same input. The native lookup retains its original
coordinate ID.

Normal map inference accepts vector shuffles and component inserts as
well as a two-component vector built from red times alpha and green.
The dot product must use the same two-component vector twice. A clamp
to the unit interval and a minimum with one are both supported. The
translator preserves the original SPIR-V arithmetic.

A later automatic pattern can match the declared texture and conditional
sample of an earlier successful replacement. The same rules apply to
automatic and explicitly mapped predecessors. Each replacement selects
between its own sample and the previous result. An unbound view preserves
that result, including any earlier replacement. A failed match leaves
the existing selections intact.

A [layout alias](../materials/README.md#shared-texture-layouts) can supply
the initial branch for a directly bound material role. The SPIR-V patch
uses the original image lookup as its fallback. The legacy register is
only visible during pattern matching. Shader and pipeline variants
distinguish the physical slot, alias register and condition component.

For explicit mappings, use `spirv_projection` and the logical texture and sampler registers in
the reflected D3D11 declarations. The pass must use separate 2D images
and samplers. The translator preserves the original sample operands and
selects the result before the game uses it. Multiple lookups with the
same texture, sampler and sampling method are ambiguous.

For a manual mapping, this example exposes the first two components of a normalized
vector in a pass with a particular constant buffer. The provider can capture
`r0` in the projected `mov` and use its components in the inserted code.
Use a more specific instruction pattern when the shader normalizes multiple
vectors.

```ini
[ShaderRegexView]
shader_model = ps_5_0
temps = dxbc_r1_x dxbc_r1_y
spirv_projection = mov r0.xy, r1.xyxx

[ShaderRegexView.Pattern]
^dcl_constantbuffer CB0\[45\],

[ShaderRegexView.SpirvPattern]
^(?<line>(?<normal>%\d+) = OpExtInst %zz_v3float %zz_glsl Normalize %\d+)$

[ShaderRegexView.SpirvPattern.Replace]
${line}\n
${dxbc_r1_x} = OpCompositeExtract %zz_float ${normal} 0\n
${dxbc_r1_y} = OpCompositeExtract %zz_float ${normal} 1
```

Declare each source as a group-local `temps` name and define it before
the insertion point. The definition must dominate the use in SPIR-V.

| DX11 source | Temporary | SPIR-V result type |
| --- | --- | --- |
| `r1.x` | `dxbc_r1_x` | `%zz_float` |
| `cb0[2].y` | `dxbc_cb0_2_y` | `%zz_float` |
| `s0` without a provider declaration | `dxbc_s0` | `%zz_sampler` |

For inherited `s0` the translator can load a single standalone sampler
when the shader has no combined image samplers. An explicit `dxbc_s0`
takes precedence. To select among multiple samplers, capture the game's
sampler value and use `OpCopyObject`, or load a sampler declared by the
mapping. Each provider declares its own
additional textures. The runtime tries eligible providers in section name
order, keeps each successful provider once and rolls back the mapping if
none apply. A change to a candidate provider invalidates cached matches
and misses. The assembled module must still pass SPIR-V validation.

## Syntax

```ini
[ShaderRegexMyCutout]
shader_model = ps_5_0
temps = c245 pini ini on end

[ShaderRegexMyCutout.Pattern]
dcl_input_ps linear v0\.xy\n

[ShaderRegexMyCutout.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t116
dcl_sampler s0, mode_default

[ShaderRegexMyCutout.SpirvPatternA]
^%zz_in_loc0 = OpVariable %zz_ptr_Input_v2float Input$

[ShaderRegexMyCutout.SpirvPatternB]
^@zz_entry$

[ShaderRegexMyCutout.SpirvPatternB.Replace]
...
@zz_entry
```

* `shader_model`: only the stage is compared. Only vertex shaders (`vs_*`) and pixel shaders (`ps_*`) are patched.
* `temps`: each `${name}` in a replacement becomes an id of its own for the group, `%zz<n>_name`.
* `Pattern` (optional): must match the D3D11-style declarations the DLL derives from the shader's reflection, such as `dcl_input_ps linear v0.xy`. A dynamically indexed array counts in full, so constant buffer sizes can differ from D3D11. It cannot have a `Replace`.
* `InsertDeclarations`: the resources the patched shader can read. See [Declarations](#declarations).
* `SpirvPattern*`: regular expressions on the shader's text, applied in name order. With a `Replace` subsection the first match is replaced; without one the pattern only has to match. If any pattern of the group does not match, the whole group is undone for that shader. Groups are applied in name order.
* The lines of a pattern or `Replace` subsection are joined without a separator, after leading and trailing whitespace is removed, so a replacement that spans several lines needs `\n` at the end of each line. A line whose first `=` has nothing after it is dropped with a "No value found" warning, so keep an `=` and the text that follows it on the same line, for example `${c0} = OpConstant %zz_int 0\n`.
* Commands and `filter_index` on a native `SpirvPattern` group are ignored. Put them in a separate classifier or on the legacy provider that a shared mapping translates.

## The shader's text

The shader is disassembled with SPIR-V assembly syntax (`spirv-dis`) and then changed so that patterns do not depend on the game.

### Names

| Name | What it is |
|---|---|
| `%zz_main` | the entry point function |
| `%zz_in_loc<N>`, `%zz_out_loc<N>` | Input and Output variables at Location N |
| `%zz_in_<BuiltIn>`, `%zz_out_<BuiltIn>` | BuiltIn variables, for example `%zz_in_FragCoord` |
| `%zz_glsl` | the `GLSL.std.450` import, added if the shader has none |
| `%zz_void`, `%zz_bool`, `%zz_int`, `%zz_uint`, `%zz_float` | scalar types (other widths add the width, e.g. `%zz_float16`) |
| `%zz_v<2-4><scalar>` | vectors, e.g. `%zz_v2float`, `%zz_v4int` |
| `%zz_image2d_float`, `%zz_sampler`, `%zz_sampled_image2d_float` | sampled image types |
| `%zz_ptr_<Storage>_<type>` | pointers, e.g. `%zz_ptr_Input_v2float`, `%zz_ptr_Uniform_v4float` |
| `%IniParams`, `%t<N>`, `%ta<N>`, `%tc<N>`, `%tb<N>`, `%s<N>` | the declared resources |

All other ids keep their numbers (`%123`). The scalar and vector types above, `%zz_ptr_Uniform_v4float` and the types of the declared resources are added when the shader lacks them, so replacements can always use them.

### Markers

| Marker | Where |
|---|---|
| `@zz_globals` | before the first function: constants and types go here |
| `@zz_entry` | in a new first block of `%zz_main`, before it branches to the shader's own first block: code that runs before the shader goes here |

Keep the marker line in the replacement if a later pattern needs it. Marker lines are removed before the shader is assembled. Code at `@zz_entry` may branch with `OpSelectionMerge`/`OpBranchConditional`, but it has to end in the block that the marker is in, so that the branch to the shader's first block follows it. In a pixel shader, `OpKill` discards the pixel. A vertex shader can use neither `OpKill` nor implicit-LOD sampling; it can read textures with `OpImageFetch` or `OpImageSampleExplicitLod`.

## Declarations

| Line | Becomes |
|---|---|
| `dcl_resource_texture1d (...) t<ini_params>` | `%IniParams`: a uniform block of `v4float[count]`. Read element N with `OpAccessChain %zz_ptr_Uniform_v4float %IniParams <int 0> <int N>`. The values are those at the draw. |
| `dcl_resource_texture2d (...) tN` | `%tN`: a `%zz_image2d_float` of the texture the draw has at tN of the shader's stage (`vs-tN` or `ps-tN`). If none is bound, its size reads as 0 and texels as 0. |
| `dcl_resource_texture2darray (...) tN` | `%taN` has type `%zz_image2darray_float`. The third sample coordinate selects a layer. |
| `dcl_resource_texturecube (...) tN` | `%tcN` has type `%zz_imagecube_float`. Supply a three-component direction. |
| `dcl_resource_buffer (...) tN` | `%tbN` has type `%zz_imagebuffer_float`. Use `OpImageFetch` with an integer element index. |
| `dcl_sampler sN, mode_default` | `%sN`: a linear sampler that repeats |

The register of `%IniParams` is the one `ini_params` in `[Rendering]` sets. Other declarations disable the group with a warning.

Typed buffer views use one, two or four 16-bit or 32-bit float components
per element. Each stage reads its own view, including when `vs-tN` and
`ps-tN` use the same slot number. The view must fit within its resource
and the device's texel buffer limit. An incompatible bound view keeps
the original shaders for the draw.

Legacy pixel replacements can use `ld_raw` and `store_raw` on a
`dcl_uav_raw uN` declaration. The bound `ps-uN` view supplies unsigned
32-bit words independently of `ps-tN`. Byte addresses must be multiples
of four. Reads outside the view return zero and writes outside it are
ignored per word. Atomic operations are unsupported.

The final insertion of a [shared pixel projection](../dxil-shader-regex/README.md#sharing-intermediate-values)
can read or update mapped registers before a store. The compiler selects
the access mode after expanding the matching replacement. An unselected
PCRE branch containing a store does not require a pass restart for a
read-only draw. A candidate with a possible store bypasses the SPIR-V patch cache.

Read-only bindings use a snapshot of the current resource version.
On the native Vulkan backend a writable binding uses a storage texel
buffer. Subsequent translated raw accesses to that resource share its
contents until the resource version changes, for example after a clear.
Writes are not copied back for unrelated compute or CPU consumers.
Concurrent fragments writing the same address have no defined ordering.

Writes require fragment stores and a render pass that can preserve
its attachments. The fragment entry point must have a single return.
When the patch replaces a color output, the store to that output must
immediately precede the return.
The backend ends the pass, orders memory accesses and resumes with
attachment loads before each draw that accesses the writable copy.
This path supports single inline subpasses created with
`vkCreateRenderPass` without input or resolve attachments. It declines
passes with discarded attachment contents, extended creation or begin
parameters, or a query, conditional rendering or transform feedback
started within the pass. Unsupported draws keep the original shader.

## Vulkan pipeline cache

With `cache_shaders = 1` and `vk_cache_pipelines = 1` in `[Rendering]` (both defaults),
XXMI stores driver data for mod graphics and compute pipelines under
`cache_directory/Shaders/v2/Pipeline/Vulkan`. The files share the
`shader_cache_size_mb` budget. Reuse requires matching device and driver
information, Vulkan API version, pointer size and pipeline cache UUID.
XXMI starts with an empty cache if the data is missing, damaged or rejected by
the driver. If cache creation fails, pipeline creation continues without it.

Background saves run at least 300 frames apart. Consecutive failures double
the retry interval up to 2,400 frames. A clean device shutdown retries pending
data without waiting for the interval. If the cache exceeds the disk budget,
raising `shader_cache_size_mb` and reloading with F10 resumes saving once the
data fits. The 64 MiB per-file limit still applies.

Set `vk_cache_pipelines = 0` to disable this cache. The separate
`vk_cache_patched_shaders` setting controls SPIR-V patch results.

## Validation

The patched shader is assembled and has to pass the SPIR-V validator with the block layout rules the original shader passes with. A shader that fails is drawn as it is, and `vk_report.txt` notes the validator's message.

## Debugging

With `vk_dump_hashes = 1` in `[Hunting]`, these files are written:

* `vk_report.txt`: which section patched which shader (`the vertex shader ... is patched by [...]`, `the pixel shader ...`), why a shader could not be patched, and counts of the draws that used the patch or the game's shader instead.
* `vk_patched\<hash>-<vs|ps>.before.spvasm`: the text the patterns are applied to.
* `vk_patched\<hash>-<vs|ps>.after.spvasm`: the text after the patterns are applied.

## Pixel shader example

A cutout for a mask at `ps-t116`, on when `x245 = 245997` is set for the draw: the pixel is discarded where the mask's alpha at TEXCOORD0 is below 1.

```ini
[ShaderRegexCutout]
shader_model = ps_5_0
temps = c0 c245 cguid fone pini ini inix on check img size sx sy sum bound fetch uv frc sizef scaled coord texel alpha cut kill end end2 end3

[ShaderRegexCutout.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t116

[ShaderRegexCutout.SpirvPatternA]
^%zz_in_loc0 = OpVariable %zz_ptr_Input_v2float Input$

[ShaderRegexCutout.SpirvPatternB]
^@zz_globals$

[ShaderRegexCutout.SpirvPatternB.Replace]
${c0} = OpConstant %zz_int 0\n
${c245} = OpConstant %zz_int 245\n
${cguid} = OpConstant %zz_float 245997\n
${fone} = OpConstant %zz_float 1\n
@zz_globals

[ShaderRegexCutout.SpirvPatternC]
^@zz_entry$

[ShaderRegexCutout.SpirvPatternC.Replace]
${pini} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${c245}\n
${ini} = OpLoad %zz_v4float ${pini}\n
${inix} = OpCompositeExtract %zz_float ${ini} 0\n
${on} = OpFOrdEqual %zz_bool ${inix} ${cguid}\n
OpSelectionMerge ${end} None\n
OpBranchConditional ${on} ${check} ${end}\n
${check} = OpLabel\n
${img} = OpLoad %zz_image2d_float %t116\n
${size} = OpImageQuerySizeLod %zz_v2int ${img} ${c0}\n
${sx} = OpCompositeExtract %zz_int ${size} 0\n
${sy} = OpCompositeExtract %zz_int ${size} 1\n
${sum} = OpIAdd %zz_int ${sx} ${sy}\n
${bound} = OpINotEqual %zz_bool ${sum} ${c0}\n
OpSelectionMerge ${end2} None\n
OpBranchConditional ${bound} ${fetch} ${end2}\n
${fetch} = OpLabel\n
${uv} = OpLoad %zz_v2float %zz_in_loc0\n
${frc} = OpExtInst %zz_v2float %zz_glsl Fract ${uv}\n
${sizef} = OpConvertSToF %zz_v2float ${size}\n
${scaled} = OpFMul %zz_v2float ${frc} ${sizef}\n
${coord} = OpConvertFToS %zz_v2int ${scaled}\n
${texel} = OpImageFetch %zz_v4float ${img} ${coord} Lod ${c0}\n
${alpha} = OpCompositeExtract %zz_float ${texel} 3\n
${cut} = OpFOrdLessThan %zz_bool ${alpha} ${fone}\n
OpSelectionMerge ${end3} None\n
OpBranchConditional ${cut} ${kill} ${end3}\n
${kill} = OpLabel\n
OpKill\n
${end3} = OpLabel\n
OpBranch ${end2}\n
${end2} = OpLabel\n
OpBranch ${end}\n
${end} = OpLabel\n
@zz_entry
```

## Vertex shader example

The outline of a mod's mesh takes the normal made of the vertex colour when `x197 = 314159` is set for the draw, as if the material's flag for that were on. This is what the Vulkan path makes of `[ShaderRegexSmoothNormalColor]` of Si FGO lancer Melusine, without the `Pattern` subsection that it copies from the D3D11 pattern. The group declares no texture, so every mod draw with a shader it patches uses the patched shader, and `x197` decides what it does.

The game's shader compares a float of a uniform block with 0.5 (`%flag`) and branches on that to a block that makes the normal of the colour's xy. The patch keeps that comparison as `${was}` and makes `%flag` the OR of it and the IniParams test.

```ini
[ShaderRegexSmoothNormal]
shader_model = vs_5_0
temps = c0 cindex cid was pini ini inix gate

[ShaderRegexSmoothNormal.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120

[ShaderRegexSmoothNormal.SpirvPatternA]
^@zz_globals$

[ShaderRegexSmoothNormal.SpirvPatternA.Replace]
${c0} = OpConstant %zz_int 0\n
${cindex} = OpConstant %zz_int 197\n
${cid} = OpConstant %zz_float 314159\n
@zz_globals

[ShaderRegexSmoothNormal.SpirvPatternB]
(?s)\A(?=.*?^(?<half>%\d+) = OpConstant %zz_float 0\.5$)
(?<prefix>.*?^(?<pw>%\d+) = OpAccessChain %zz_ptr_Uniform_float %\d+ %\d+\n(?<width>%\d+) = OpLoad %zz_float \k<pw>\n)
(?<flag>%\d+) = OpFOrdGreaterThan %zz_bool \k<width> \k<half>\n
(?=OpSelectionMerge (?<merge>%\d+) None\nOpBranchConditional \k<flag> (?<smooth>%\d+) \k<merge>\n\k<smooth> = OpLabel\n
(?<x>%\d+) = OpCompositeExtract %zz_float (?<color>%\d+) 0\n(?<y>%\d+) = OpCompositeExtract %zz_float \k<color> 1\n
(?<v>%\d+) = OpCompositeConstruct %zz_v3float \k<x> \k<y> %\d+\n(?<xy>%\d+) = OpVectorShuffle %zz_v2float \k<v> \k<v> 0 1\n
(?<dot>%\d+) = OpDot %zz_float \k<xy> \k<xy>\n(?<sat>%\d+) = OpExtInst %zz_float %zz_glsl FClamp \k<dot> %\d+ %\d+\n
(?<rest>%\d+) = OpFSub %zz_float %\d+ \k<sat>\n%\d+ = OpExtInst %zz_float %zz_glsl Sqrt \k<rest>\n)

[ShaderRegexSmoothNormal.SpirvPatternB.Replace]
${prefix}${was} = OpFOrdGreaterThan %zz_bool ${width} ${half}\n
${pini} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${cindex}\n
${ini} = OpLoad %zz_v4float ${pini}\n
${inix} = OpCompositeExtract %zz_float ${ini} 0\n
${gate} = OpFOrdEqual %zz_bool ${inix} ${cid}\n
${flag} = OpLogicalOr %zz_bool ${was} ${gate}\n
```

The lines of a pattern are joined without line breaks, so a long pattern can be split anywhere. Temps and named groups must have different names: temps are replaced first.
