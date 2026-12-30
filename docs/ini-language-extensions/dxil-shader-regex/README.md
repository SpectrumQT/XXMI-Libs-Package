# DXIL Shader Regex

> [!NOTE]
> **[Fork extension](../README.md#fork-extensions)** — `DxilPattern` targets D3D12. The upstream `Pattern` syntax targets D3D11.

`DxilPattern` sections match or rewrite DXC's disassembly of a Direct3D 12 game's shader. They use the same PCRE2 syntax and replacement rules as `Pattern`; legacy `Pattern` sections continue to target Direct3D 11 shaders.

```ini
[ShaderRegexGlow]
shader_model = ps_5_0
filter_index = 1234.1

[ShaderRegexGlow.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t60

[ShaderRegexGlow.DxilPatternA]
<PCRE2 expression matching the shader's DXC disassembly>

[ShaderRegexGlow.DxilPatternA.Replace]
<replacement DXC disassembly>
```

* `shader_model` selects a graphics shader stage. Compute (`cs_*`) DXIL groups are rejected. For a DXIL group that also has legacy `Pattern` sections, use `dx12_match_registers`, `dx12_match_render_targets`, or `dx12_match_cbN_size` to select the matching D3D12 shader; the D3D11 pattern is not applied to DXIL.
* The lines of a pattern or `.Replace` section are joined without a separator, after leading and trailing whitespace is removed. A replacement that spans several lines needs `\n` at the end of each line. Lines starting with `;` are ini comments and lines starting with `[` are section headers, so a pattern line cannot start with either; capture the text before it instead, for example `(?<pre>!\{)\[16 x i32\]` replaced by `${pre}[16 x i32]`. A line whose first `=` has nothing after it is dropped with a "No value found" warning, so keep an `=` and the text that follows it on the same line, for example `%1 = call ...` rather than `%1 =` followed by `call ...` on the next line.
* The patcher does not update `!dx.viewIdState`. A replacement that makes an output depend on another input should update that metadata itself.
* Each `DxilPattern*` is applied in name order. Without `.Replace`, it only has to match. With `.Replace`, the first match is replaced. If any pattern fails, that group's changes are rolled back.
* `InsertDeclarations` can add `dcl_resource_texture1d (float,float,float,float) tN` or `dcl_resource_texture2d (float,float,float,float) tN` for `t0`–`t127`. DXIL-only groups also accept `texture1d tN`, `texture2d tN`, `texture2darray tN` for `Texture2DArray<float4>`, and `buffer<float> tN` or `buffer<uint> tN` for scalar typed buffers. Use an unused register for a typed buffer. Bind it with `R32_FLOAT` or `R32_UINT` to match its declaration.
* The patcher adds the corresponding DXIL resource metadata and handle in space 0. A replacement can refer to the handle as `%zz_d3dmigoto_tN`. Values introduced as `%zz_*` are renumbered before assembly. Declare any DXIL operations that the replacement calls and the original shader lacks.
* A patch that adds SRVs other than IniParams is used only for draws where a mod binds at least one of those SRVs; added SRVs the mod leaves unbound read zeros. Elsewhere the game's original shader is used, so such a patch must produce the original result when its added SRVs are zero. A patch that adds no SRV, or only IniParams, is used for every draw of the shader.
* `dcl_sampler sN, mode_default` adds a sampler in space 0, accessible as `%zz_d3dmigoto_sN`. Samplers absent from the game's root signature can use the default state or a `<stage>-sN` binding; see [Sampler States](../resources/sampler-states.md#direct3d-12-and-vulkan).
* Native DXIL patches declaring `dcl_uav_raw uN` and rewrites of shaders that already declare a UAV are rejected, including UAVs outside register space 0. The assembled result is reflected again, so a replacement cannot inject a UAV by editing DXIL metadata directly. Shaders using directly indexed descriptor heaps, and shaders whose resources cannot be reflected, are also left unmodified. Only the legacy compiler can introduce raw stores under the restrictions below.
* DXIL groups may not contain `SpirvPattern` sections. A group with legacy `Pattern` sections must use the D3D11 `dcl_resource_texture1d (...) tN` or `dcl_resource_texture2d (...) tN` declaration syntax.

The shader is used unmodified if it does not match, or if the bundled `dxcompiler.dll` / `dxil.dll` rejects the patched disassembly. Patterns target the DXC version shipped with the runtime. Added resources require the original shader to have a resource metadata list.

## D3D11 patch translation

D3D12 with DXIL and Vulkan can compile a subset of D3D11 pixel shader replacements.
The compiler reads the instructions inserted by a single `Pattern.Replace`
and produces a typed program shared by the DXIL and SPIR-V emitters.
The game's shader still provides the inputs, outputs and original shading.
D3D11 applies the original pattern directly. The D3D12 DXBC path only
selects supported native material patches. Standalone return insertions
are outside that path.

```ini
[ShaderRegexTint]
shader_model = ps_5_0
temps = gain

[ShaderRegexTint.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120

[ShaderRegexTint.Pattern]
(?<ret>\h*ret\n?)

[ShaderRegexTint.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) ${gain}.xyzw, l(37, 0), t120.xyzw\n
if_nz ${gain}.x\n
mul_sat o0.xyz, o0.xyzw, ${gain}.xxxx\n
endif\n
${ret}
```

This example scales RGB by `x37` when it is nonzero and preserves alpha.
It assumes the IniParams register is `t120`. An unrestricted return pattern
can affect every compatible pixel shader.

* For automatic pixel patches, include `ps_5_0` and only pixel models. Automatic translation accepts
  one `Pattern` or named subsection such as `PatternEnd`. A return capture
  can use a custom name, for example `(?<done>^\h*ret\n?)` with `${done}`.
  A return insertion must retain the return.
* A declaration insertion can only discard pixels. A pattern containing
  `dcl_temps` can capture UV inputs and default samplers from the shader's
  declarations. The replacement may reconstruct the header with several
  captures and conditional substitutions. It must preserve the complete
  declaration block verbatim, including declarations after `dcl_temps`.
  The translator checks the replacement both with and without a trailing
  `ret` and compiles only the appended instructions. A reference to an
  existing default sampler uses the game's space-zero binding.
* Use named `temps`, swizzles and write masks. Supported operations include
  moves, float arithmetic, dot products, comparisons, conditional selection,
  structured `if` blocks, `discard`, IniParams loads and 2D texture queries.
  Declare resources in `InsertDeclarations`. A float Texture1D load from
  the configured `ini_params` slot may omit the declaration when another
  DX11 patch supplies it. Translation still requires the matching register
  and a live read. An unrelated slot cannot supply IniParams.
* Integer operations include `ftoi`, `ftou`, `itof`, `utof`, `iadd`, low-word
  `imul null, ...`, comparisons and bitwise `and`, `or`, `xor`. Hexadecimal
  immediates retain their 32-bit representation. Float operations include
  `exp`, `log`, rounding, `deriv_rtx`, `deriv_rty` and single-result `sincos`.
* 2D textures support implicit or explicit LOD sampling, level-zero loads,
  integer size queries and immediate texel offsets in the range -8 to 7.
  Float4 Texture2DArray and TextureCube declarations support `sample_indexable`
  and `sample_l_indexable`. The third coordinate selects the array layer
  or supplies the Z component of the cube direction. The bound view must
  match the declared dimension.
  A translated shader can use a texture as an optional mask. The DX12
  draw path keeps these patches active when all added textures are unbound.
* For a typed float buffer, declare `dcl_resource_buffer (float,float,float,float) tN`
  and read it with `ld_indexable(buffer)(float,float,float,float)`. The first
  coordinate after swizzling is a 32-bit element index. A float address needs
  `ftou` before the load. Use an unused SRV slot in the shader's stage.
  The vertex and pixel stages can bind different buffers at the same index.
* A legacy pixel provider can declare `dcl_uav_raw uN` and use
  `ld_raw r0.xyzw, l(8), uN.xyzw` to read four consecutive 32-bit words
  starting at byte 8 of the bound `ps-uN` view. Addresses are in bytes and
  must be four-byte aligned. A register address uses its first selected
  component. The load preserves the bits of each word and applies the
  source swizzle. For read-only access DXIL uses a private unsigned buffer SRV selected from
  registers unused by the shader, IniParams and patch declarations.
  The original UAV stays available to command lists.
  When a draw needs multiple pixel UAVs, bind their views together using
  a slot range. Separate `ps-uN` assignments replace the previous pixel
  UAV bindings. This also applies to translated Vulkan draws.
* A pixel patch inserted before `ret` can use `store_raw u5.xyzw, l(24), r0.xyzw`
  to write four words starting at byte 24. The write mask must start at
  `x` and be contiguous. The same alignment rules apply to loads and stores.
  A conditional store runs only on its active branch. Loads from that slot
  in the same provider use the writable view. The buffer returns to the
  common state after the draw so later draws can consume the result.
  Only mod-owned buffer views can receive writes. An unbound slot reads
  zero and drops stores. A draw with an incompatible view, a simultaneous
  input binding or a bound store inside a render pass falls back to the
  game's shaders. The same fallback applies when another unsubmitted
  command list holds a pending write to that buffer or a different
  provider reads the same slot through a private SRV.
  A shared pixel projection can supply the store operands. Atomics,
  stores in intermediate updates and combinations with native DXIL
  replacements are unsupported. Patches that write to a UAV bypass
  the disk cache. Multiple fragments writing different values
  to the same word have no guaranteed ordering.
* The shared compiler drops bindings for instructions that do not contribute
  to color, discard or a store. An unused `dcl_uav_raw` in a common declaration block
  needs no GPU binding. The original DX11 declarations stay intact.
* Output edits can read and update multiple float4 targets. Each component
  of each referenced target must have one identifiable write in the same
  basic block. The compiler tracks reads and writes by target and component.
  A later instruction reads the result of an earlier write to that lane.
  Unsupported instructions or missing inputs invalidate
  the whole insertion. Loops, arbitrary edits to the game's
  instruction sequence and arbitrary local register reads need another mapping.
  Existing cutout and atlas conversions take priority where applicable.
  See [Vulkan conversion rules](../spirv-shader-regex/README.md#d3d11-patches-of-mods-on-vulkan).

### Automatic normal transforms

DXIL and Vulkan can match a DX11 selector that captures a normalized
vector and a two-axis transform before `ret`. DXIL traces the products
back to a common dot product and reciprocal square root. Both axes must
use the same vector and three consecutive rows of one constant buffer.
The selector must preserve the transform and produce the same color
program with two different temporary register assignments. The insertion
can reuse the transformed pair or compute it again from those operands.
The patch reads each required row at the insertion point so it can
use rows originally loaded inside a conditional branch. If several
transforms exist, the pattern can distinguish them by buffer and row.
[Candidate ranking](../../unified-shader.md#choosing-among-inferred-candidates)
rejects tied transforms. Unrelated registers or rows prevent translation.

When no native transform is available, a separate DX11 selector can
supply the three rows relative to a camera position. The shader must
encode a normalized XYZ output as `normal * 0.5 + 0.5` and compute a
length or direction from a constant buffer position minus an input
position. The position can occupy one XYZ input or three W components.
DXIL accepts a self dot product or a sum of three squares. Repeated
calculations must agree on the input and the constant buffer row.

The initializer must preserve the camera subtraction and normal store,
use private temporaries, and select three consecutive in-range rows
with a constant offset. The matcher varies temporary register numbers
and the synthetic W registers for packed inputs. The initializer alone
does not change the shader. A matching color selector must consume the
transform. An explicit projection keeps precedence for its consumers.

A DX11 mask lookup can use an input register occupied by position in
the native signature. Remapping requires a direct XY lookup and an
unambiguous native XY input on each corresponding sampler.
For 2D and cube resources, `resinfo_indexable` at mip zero exposes
width, height and mip count in X, Y and W before swizzling. Both float
and `_uint` forms leave Z undefined.

An undefined component normally rejects the insertion. A color-only
shared projection can keep the incoming color on paths that read an
undefined component of a partially written private temporary. The read
must be conditional. This fallback excludes register updates, discard,
raw buffer access and explicit derivatives.

### Capturing multiple outputs

A selector can match a three-component normalization followed by RGB
writes, redirect the writes to private temporaries, and use those values
in a color edit. The matcher projects the declared outputs in location
order and repeats the match with different temporary registers. Each
redirected write must retain its source components and produce a result
for its original target. Unchanged outputs remain in place.

When several directions qualify, the matcher looks for a single vector
encoded as `n * 0.5 + 0.5` in the RGB channels of a render target. DXIL
can trace that encoding through a two-way merge if all three channels
follow the same incoming edge. The direction must be available at the
return. Conflicting directions leave the shader unchanged.

DXIL normally reuses a load for each uniform row referenced by the edit.
For a direction identified by its encoded output, the edit can also load
an unused row within the reflected size of the same constant buffer using
an existing float load from that slot. Vulkan requires a compatible matrix
access. A selector that also uses the scalar length follows the
[length and direction path](#vector-length-and-direction).

DX12 includes matched shaders in draw selection even when the rule has
no command list or filter index. Configuration reload clears the selection
before matching the current rules.

### Vector length and direction

A DX11 selector can capture both the length and direction of a vector.
The supported sequence computes a three-component self dot product,
optionally applies a constant lower bound, takes the reciprocal square
root, then multiplies the original dot product and the vector by that
same scale. A shader that only normalizes its input does not prove this
sequence. Multiple matching directions prevent automatic selection.

The replacement must preserve the sequence and use the direction in
a color insertion. Its constant buffer reads must fit within three
consecutive rows in one buffer. DXIL requires a static load for each
referenced row. The direction has to be available on every path to the
return. A value local to a conditional branch cannot be reused after
the merge unless that branch dominates the return.

### Reading color across return insertions

DXIL and Vulkan combine consecutive automatically translated return
insertions for the same color target in group order. Each read sees the
latest value of that component. For example, one group can set `o0.w`
from a texture and the next can test `o0.w` and issue `discard_nz`
without writing a color. Surviving pixels retain the previous alpha
unless a later group overwrites it. Temporary registers remain local
to each insertion.

A different target or another kind of patch ends the chain. If the
backend cannot emit the combined program, it retries each insertion in
order. An insertion with a missing input then leaves the preceding
color intact for the next insertion. On Vulkan a discard that reads
the output requires the final store to immediately precede the return.

## Optional DXIL fallback

Use `dx12_fallback_for` in a DXIL-only group to supply an implementation
for a legacy shader replacement in another INI. Give the fully qualified
group name, for example `dx12_fallback_for = ShaderRegex\Provider\Effect`.
The provider must declare every shader model used by the fallback. Both
groups must have identical `InsertDeclarations` lines in the same order.
Use legacy declaration syntax in both groups when sharing resources.

The loader omits the fallback if the provider is absent, has no legacy
replacement, uses SPIR-V or already has a DX12 match, DXIL pattern or
automatic DXIL conversion. The fallback selects shaders with its own
DX12 match keys and DXIL patterns. The original DX11 replacement stays active.

### Projecting shader inputs

Use `dx12_projection` when a provider's pattern captures game-specific
instructions before inserting its effect. Supply a short sequence of D3D11
instructions separated by literal `\n` escapes. The runtime appends them
to the reflected declarations, adds `ret`, then runs the provider's pattern
and replacement. For an insertion, the original sequence and return must
survive unchanged. A shared mapping can also describe a
[conditional texture sample replacement](#conditional-texture-sample-replacement).
A projection may use `mov`, `mul`, `mad`, `add`, `dp2`, `dp3`, `dp4` and `rsq`
to define temporary registers. The compiler traces the inputs used by the insertion and drops
unused operations, including unused lanes of the projected registers.

For a shared pixel mapping, omit `dx12_fallback_for`. Set `shader_model = ps_5_0`
and at least one `dx12_match_*` key. Put `InsertDeclarations` in each provider.
The mapping considers legacy pixel shader replacements that lack their own
DX12 or Vulkan mapping and automatic DXIL translation. Direct translations
and shared providers keep their original command lists and `filter_index`.
The runtime links them in section order only for a shader whose patch used
that group. A rejected provider contributes no commands or filter index.
A provider must need the projected instructions to match. Providers run
in section order. Each contributes its own resource declarations on success.
A failed provider leaves earlier effects intact. A change to any candidate
invalidates the cached result. With `dx12_dump_hashes` enabled, the DX12 report
lists the projected groups for each patched shader.

A provider can use several named sections such as `PatternA` and `PatternB`. They run in name order.
Each replacement sees the preceding edits. Captures are local to their own
pattern. A later match failure cancels the group's earlier changes.
Each provider can insert code before the return or replace texture samples.
Mixing the two forms in one replacement is unsupported.

Use `projection_normal = r1` to supply `r1.xyz` from the game's shader.
Choose any unmasked temporary from `r0` through `r4095` that the projection
reads before writing. The matcher traces the RGB stores of each target back
through `0.5 * n + 0.5`. All three components must use the same reciprocal
square root of the dot product of the original vector with itself.
Exactly one target must qualify. The inferred value is the normalized vector
before encoding. The pass determines its coordinate space.

A mapping can also expose the texture sample that supplies the provider's
color target. Either key can be used independently. Give each input a
distinct temporary and read it before writing it in the projection.

```ini
projection_sample = r8
projection_uv = r9
dx12_projection = mov r4.xyzw, r8.xyzw\nmov r5.xy, r9.xyxx
```

The mapping above exposes the sampled RGBA before color multiplication in
`r4` and the two original texture coordinates in `r5.xy`. DXIL must store
RGB from corresponding lanes of the same float Texture2D sample. The matcher
can trace through multiplication by scalar constants or shader inputs. It
accepts direct, biased, explicit LOD and gradient samples with a static SRV
handle. It reads the coordinate operands before any texel offsets. The
provider reuses the original sample result, including its alpha.

A live sample input needs a color write to identify the target. A provider
that mixes samples, reads an unavailable UV component or lacks a provable
source is skipped. These keys supply values to a projection. Existing
`Pattern` sections must still match the projected instructions.

A provider can sample through an existing default sampler in space zero
without declaring it. The translator resolves the register against the
game's resource table. An explicit `%zz_dxbc_s0` mapping takes precedence
for inherited `s0`. Additional samplers still need `InsertDeclarations`.

Use `DxilPattern` to supply other values before the output stores. For
example, `%zz_dxbc_r1_x` supplies a manually mapped `r1.x` and `%zz_dxbc_cb0_2_y`
supplies `cb0[2].y`. Restrict the pass with match keys. A failed projection
rolls back the fallback's DXIL edits.

#### Sharing intermediate values

A shared pixel projection can carry arithmetic across providers on DXIL
and Vulkan. For example, given `mov r4.xyzw, r8.xyzw` with
`projection_sample = r8`, a provider can append
`mul r4.w, r4.w, l(0.25)` before `ret`. Another provider can capture
that sequence and append `mov r4.z, r4.w`. A third can preserve both
instructions and use `r4.z` in a color or discard condition.

Each intermediate update must preserve the preceding instructions and
return. It can use arithmetic, comparisons, conditional selection, declared
2D textures and IniParams. A texture sample can use a declared sampler or
inherit a compatible game sampler. Only lanes already defined by the mapping
carry over to later providers. They can hold floats, 32-bit integers or
comparison results. Named temporaries stay local to the provider.

The final insertion before `ret` can update a mapped register and use the
result in a color, discard or raw store. Writes to unmapped lanes reject
the insertion. A conditional PCRE replacement such as `${selected:+...:...}`
chooses its branch before the insertion is compiled. Only a surviving
`store_raw` needs a writable view. A branch containing just `ld_raw`
uses the read-only path even if the other branch writes to the same slot.
An assembly `if_nz` runs on the GPU and can still require a writable view
when its condition is false for a particular draw.

For example, a provider can query the width of a declared texture and
store a flag in `r4.w`. Another provider can test `r4.w` with `if_nz` or
copy it with `mov` before testing it.

```ini
resinfo_indexable(texture2d)(float,float,float,float)_uint r4.xy, l(0), t62.xyzw\n
ult r4.w, l(0), r4.x\n
```

In shared pixel projections, `mov` preserves the source bits. A comparison
read as an integer yields `0xffffffff` for true and zero for false. When the
arms of `movc` or an `if` block produce different scalar types, the translator
selects the 32-bit pattern. The instruction reading that lane determines
how to interpret it. For example, `0x3f000000` reads as 0.5 in float
arithmetic. Use `utof`, `itof`, `ftou` or `ftoi` for numeric conversion.
The tests in `if_nz`, `if_z` and `movc` consider all 32 bits, including the
sign bit of negative zero.

An update can use nested `if_nz` and `if_z` blocks with an optional `else`.
For example, a provider with `temps = dims color` and a declared 2D texture
at `t62` can append these instructions to the sample and UV mapping above.
The update preserves the incoming alpha when the texture is unbound.

```ini
resinfo_indexable(texture2d)(float,float,float,float)_uint $dims.xy, l(0), t62.xyzw\n
if_nz $dims.x\n
sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, r5.xyxx, t62.xyzw, s0, l(0.0)\n
mul r4.w, r4.w, $color.y\n
endif\n
```

Both arms start with the same incoming values. DXIL and SPIR-V evaluate
the expressions and select each resulting lane. A live selection can
therefore require bindings from both arms, including a texture used only
for a size query. Callbacks run per draw and cannot depend on the branch
taken by an individual pixel. Each provider must close its own blocks.
An intermediate update cannot discard pixels, write outputs, take
derivatives or introduce game inputs outside the mapping. An invalid
update leaves all previous values intact.

Later patterns see the accepted instructions in section order. A pattern
that fails to match the extended sequence gets an independent attempt
against the original mapping. Only updates that supply a live value to
a successfully emitted effect contribute callbacks and filter indices.
Only resource reads that contribute to the result require bindings from
an intermediate update. For example, overwriting a sampled value before
its first use removes the dependency on that texture and sampler.

### Automatic vertex translations

A single `vs_5_0` pattern can capture a full vector addition followed by
a vector multiply. For example, a position offset followed by the first
term of a matrix transform can have this form.

```asm
add r1.xyzw, r0.xyzw, cb2[3].xyzw
mul r2.xyzw, r1.yyyy, cb3[18].xyzw
```

Both buffer rows and the replicated component come from the native shader.
The replacement must retain both instructions and may update the local
and translated XYZ components between them. The matcher repeats the
substitution with different temporary register numbers and requires
identical computations. An existing native edit takes precedence. The
automatic path preserves W and skips edits with ambiguous downstream uses.

When the same translation occurs several times, the matcher checks that
the DX11 selector edits only the first occurrence in a repeated sequence.
Each later local position must depend on the first translated position
within one basic block. Independent positions, different matching rows or
components, and competing providers prevent automatic selection.

### Automatic vertex dot products

A `vs_5_0` provider can capture the fourth result of a transform and
insert a change to XYZ before a scalar constant buffer read.

```ini
(?<before>dp4 (?<position>r\d+)\.w, r\d+\.xyzw, r\d+\.xyzw\n)
(?<after>mov r\d+\.x, cb4\[9\]\.x\n)
```

The matcher requires four `dot4` operations with the same second vector.
The next `dot3` must consume the first three results in XYZ order and
three weights from the same lane of consecutive constant buffer rows.
The selector above therefore requires weights from rows 9, 10 and 11
of buffer 4. Integer loads reinterpreted as floats can identify weights.

Both automatic vertex paths can read a game constant buffer row in
the replacement if an existing floating-point load of that row precedes
the insertion on every path. A load confined to one branch cannot supply
a value after the branches merge. These paths do not declare new game
constant buffers or reconstruct earlier edits from other providers.

An existing SRV at the configured `Rendering.ini_params` register can
supply an IniParams read in a translated or inferred rule. DXIL reflection
must identify a single floating-point `Texture1D` in register space zero.
A different resource type, an array of descriptors or a conflicting
texture slot prevents that rule from running.

### Automatic vertex matrix products

A `vs_5_0` replacement can insert arithmetic before a vector `mul` that
uses the Y component of a transformed position and a constant buffer row.
Four `dp4` operations must share a position input. The product uses the
second row first, then accumulates the first, third and fourth rows with
X, Z and W. The DXIL matcher checks the same scalar dependencies across
all four components. The original selector must still match when temporary
registers are renumbered.

The native shader alone cannot tell which DX11 results shared a temporary.
With `cache_shaders = 1`, run the matching DX11 rule first. On the next
configuration load, the native backend reads observations from the same
shader cache. A rule needs an unambiguous observation for the input
register masks and constant buffer slot and row. Changing the rule
invalidates its observations.

When XYZ share a register, the replacement can update all three components.
When Z lives elsewhere, only XY can change. The original register's Z must
be overwritten before use, and neither X nor Y may depend on that Z.
A conditional product can select between a constant and each of the first
three dot products under the same condition. The patch operates on the
selected values. The fourth dot product can follow the first three terms
of the matrix product.

When the selection writes XYW and the fourth dot reads four consecutive
constant buffer rows through the captured Z, the patch treats Z as the
bit pattern of a row index. The buffer slot must agree with the DX11
observation. Only the fourth dot uses the updated index. Each out-of-range
read contributes zero. A patch that only changes XY retains the original
loads. Conflicting layouts or unverified index expressions prevent
automatic translation.

The observation format includes the index slot. Builds that recorded only
the register layout require a fresh DX11 observation for matrix products.
Other automatic translations do not depend on these matrix observations.

### Vertex register mappings

A shared `vs_5_0` mapping can change floating-point components of one or
more vertex registers at a single insertion point. The mapping author must
identify the corresponding operands in both shaders. DXBC temporary numbers have no
automatic correspondence to DXIL or SPIR-V IDs.

Place `@value rN.c` on its own line in the projected assembly at the
insertion point. The translator removes this line before running the legacy
pattern. In the native replacement, wrap the corresponding operand in
`@zz_value(...)` exactly once. The generated calculation runs immediately
before that instruction and replaces just that use. Other uses of the
original value keep their input.

This example targets the test shader's position Y store. A game mapping
must identify the intended pass and verify the output ID and coordinate
space, especially when the original offset precedes a transform.

```ini
[ShaderRegexPosition]
shader_model = vs_5_0
dx12_match_registers = b0
dx12_projection = add r3.xyw, -cb1[5].xyxz, cb2[3].xyxz\n@value r3.y\nmov r3.w, r0.x
[ShaderRegexPosition.DxilPattern]
(?<head>^  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 1, float )(?<y>%\d+)
[ShaderRegexPosition.DxilPattern.Replace]
${head}@zz_value(${y})
```

For multiple components, list the write masks on one `@value` line. Give
each marked native operand its DXBC name. For example, the two output
stores below receive the updated X and Y components. The second capture
includes the end of the first store and the start of the second.

```ini
[ShaderRegexPositionXY]
shader_model = vs_5_0
dx12_match_registers = b0
dx12_projection = add r3.xyw, -cb1[5].xyxz, cb2[3].xyxz\n@value r3.xy\nmov r3.w, r0.x
[ShaderRegexPositionXY.DxilPattern]
(?<head>^  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 0, float )(?<x>%\d+)
(?<mid>\)[^\n]*\n  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 1, float )(?<y>%\d+)
[ShaderRegexPositionXY.DxilPattern.Replace]
${head}@zz_value(r3.x,${x})${mid}@zz_value(r3.y,${y})
```

For components in separate registers, use `@value r3.y, r0.x` and mark
`r3.y` and `r0.x` individually. Operand order is independent of the order
in the mapping. All source IDs must be available before the first marked
instruction. A missing or repeated component rejects the entire mapping.

The provider must use `vs_5_0` and preserve the projected instructions in
order. It can declare the configured IniParams texture and typed float
buffers, or use no extra resources. It may load those resources into
private temporaries before the captured prefix. A read such as `cb1[5].x`
requires an explicit `%zz_dxbc_cb1_5_x` definition before the insertion.
Each branch must leave a defined float in every mapped component.
A second matching provider, writes outside the masks, missing inputs and
pixel-only operations reject the mapping. Rejected insertions link no callbacks.

### Editing a sample before the game uses it

A pixel provider can keep a captured 2D lookup and append arithmetic
that changes its destination. This requires no projection. For example,
the following edit swaps red and green before the game applies its own
tint or blends this sample with another texture.

```ini
[ShaderRegexSwapChannels]
shader_model = ps_5_0
[ShaderRegexSwapChannels.Pattern]
(?<lookup>^sample_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, v\d+\.xyxx, t0\.xyzw, s0\n)
[ShaderRegexSwapChannels.Pattern.Replace]
${lookup}mov ${dst}.xy, ${dst}.yxzw\n
```

The single pattern must match one reconstructed lookup with direct,
[conditionally selected or scaled coordinates](#conditional-coordinates-and-computed-bias)
and preserve the declarations and lookup. Two temporary
allocations must compile to the same operations and result components.
The inserted code can read the sample, the sampled coordinates, IniParams,
typed float buffers and declared 2D textures. Additional samples must
use the matched sampler. The game keeps its original UV calculation
and sampler handle. No other game register, discard or store can be
part of the insertion. A template containing a literal `discard_nz` or
`discard_z` instruction is ineligible for this automatic edit, including
when a conditional substitution might omit it.

Consecutive result edits can share one lookup. Each provider must match
the lookup independently. When the preceding insertions are present,
the provider must still insert the same code directly after the lookup
and leave the preceding code intact. The translator checks both temporary
allocations. If A edits a sample and B then inserts at the same position,
the shader evaluates the sample, B, then A. Callbacks retain configuration
order. A rule that requires the lookup to be followed by a different
instruction can therefore stop matching after A.

A later edit cannot reinterpret an earlier edit's texture slot as a
different resource type. The compatible edits remain in the chain.
If the backend cannot emit the combined program, it tries the individual
edits in configuration order and keeps the first one it can emit.

A [layout alias](../materials/README.md#shared-texture-layouts) can supply
the texture for an edited sample. A conditional texture substitution
that rewrites the lookup itself reserves it. Weighted sums also reserve
both inputs. Neither can share a result edit on the same input.

### Conditional limits and pixel discard

A pixel rule can select an operand of a scalar `min` or `max` in place
of its result. This example forwards the first operand when `x181` is
nonzero and preserves the original minimum otherwise. Use declarations
or a lookahead to restrict the pattern to the intended pass.

```ini
[ShaderRegexLimit]
shader_model = ps_5_0
temps = flag
[ShaderRegexLimit.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexLimit.Pattern]
(?<limit>^min (?<dst>r\d+\.[xyzw]), (?<left>r\d+\.[xyzw]), r\d+\.[xyzw]\n)
[ShaderRegexLimit.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_nz $flag.x\nmov ${dst}, ${left}\nelse\n${limit}endif\n
```

The translator requires two nonliteral operands and follows their order
in the native instruction. A compiler may exchange the operands of a
commutative operation. Verify the selected value on the intended pass.
Both temporary allocations must produce the same condition and operand.
When the result feeds a constant offset, an ordered greater-or-equal
comparison and a Boolean conjunction, a lookahead can match the
reconstructed `add`, `ge` and `and`. A floating-point selection between
a nonzero constant and positive zero can represent the last operation
with a literal bit mask. The replacement must preserve these uses.

A rule can also preserve a series of scalar `min` or `max` instructions
and insert a conditional `mov` to each captured destination. Both inputs
to each limit must be components of statically indexed constant buffer
rows. For two different rows of the same buffer, the projected instruction
lists the lower row first to follow FXC operand ordering. Other pairs keep
their native order. The condition and replacement can read other lanes of those rows,
use IniParams and evaluate nested comparisons with integer counters.
Each insertion has its own temporary values. The native result remains
available on the inactive path.

The projected sequence lists eligible limits in native order and ends
with `ret`. It omits unrelated arithmetic. Restrict the match by pass
declarations and captured operands. The translator checks the entire
sequence with two temporary allocations. It rejects the rule if an
insertion reads an unrelated row, depends on temporary state from a
previous insertion or changes the original instruction sequence.

For a single existing `discard_nz`, the following pattern and replacement
can use the same declaration and temporary. With `x181` set, the game
continues past the discard. With it cleared, the original predicate
determines whether to discard the pixel.

```ini
[ShaderRegexLimit.Pattern]
(?<reject>^discard_nz r\d+\.[xyzw]\n)
[ShaderRegexLimit.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_z $flag.x\n${reject}endif\n
```

When the shader has several discards, identify one by its comparison.
The following selector uses the replacement above. It requires a direct
comparison of a constant buffer component against a finite literal.
The lookahead requires another discard after the selected one.

```ini
[ShaderRegexLimit.Pattern]
(?<reject>^ge (?<test>r\d+\.[xyzw]), cb0\[1\]\.y, l\(0\.500000\)\ndiscard_nz \k<test>\n)(?=discard_nz r\d+\.[xyzw]\n)
```

The replacement must preserve the comparison and discard together.
A lookahead can also require an addition with a literal offset or a
bitwise AND of a constant buffer component and an unsigned literal.
The translator keeps the native comparison and gates only the discard.
It recognizes an ordered greater-or-equal comparison and the false
edge of an unordered less-than comparison. A branch must lead directly
to a discard block and rejoin the other edge. A bare discard selector
requires a single discard in the entry point. Multiple matching sites
or a changed declaration block prevent the edit.

### Conditional discard offsets

A rule can preserve two discards and select the literal addend of the
multiply-add that feeds the second comparison. The projected DX11
sequence is `and`, `discard_nz`, `mad`, `lt`, `discard_nz`, `and`.
The first conditional arm must reproduce that sequence. The alternate
arm must change only the scalar addend. Both an original and a renamed
register assignment must produce the same edit.

The DXIL matcher requires a Boolean AND, two direct conditional discards
or two simple discard branches, a scalar `FMad` with a single use, an
ordered less-than comparison against a constant and a following AND.
The generated select feeds the existing multiply-add. The original
comparison, both discards and the last AND remain in the shader.

For a fixed IniParams load followed by a single-component test, the
compiler tracks the source component after applying the load swizzle.
It checks the component again after substitution.

### Texture masks and ordered dithering

A single pixel shader rule can insert a texture mask and conditionally
disable an existing dither discard. The mask runs at entry and reads
the declared textures, interpolated coordinates and IniParams. The
second insertion reads an IniParams flag and wraps the original
discard in an `if_z` or `if_nz` block. Both edits must compile and bind
together. Other discard conditions stay active.

The selector must identify an immediate constant table, a conditional
opacity test, unsigned screen coordinates, two bit field inserts and a
multiply-add followed by a comparison and discard. The following
conditional block must contain at least two samples. The translator
checks the native data flow before projecting those instructions.
It preserves the native table lookup and arithmetic. The table index
must pack equal numbers of low bits from the two position components,
with X in the high field. Tables from 2 by 2 to 64 by 64 are supported.

The product must include a static constant buffer component. DXIL fast
math may reassociate one additional multiply when the uniform factor
is unique. Selectors should leave temporary registers and sample
operands unconstrained. The translator checks two register assignments
and requires identical inserted operations. Multiple qualifying discard
sites prevent the edit. A fixed sampler used by the mask can inherit a
game sampler or use the mod sampler binding when the slot is absent.

### Preserving the previous value of a DX11 register

Some rules skip a limit without writing its destination. The value left
in the DX11 register depends on the original register allocation. DXIL
and SPIR-V do not retain that allocation.

With `cache_shaders = 1`, running the affected pass on D3D11 can record
which input the destination already held. The destination must alias
exactly one input. The preceding instruction must limit one input
against a literal. The result must feed the `add`, `ge` and `and` sequence
above. The cache stores a signature for this relationship after a
successful patch. The record contains no shader assembly.

On the next configuration load, D3D12 and Vulkan can reuse the record
from the same shader cache with the same rule and compiler identity.
The translator compares the constant buffer slots and sizes, both
limit operations, the bound, the comparison constants and the mask.
It identifies the bounded input even if the native compiler exchanged
the operands. A missing record, conflicting observations, mismatched
data flow or multiple matching sites leave the native operation unchanged.
Clearing the shader cache removes the record. An explicit fallback
operand works without a D3D11 run.

### Conditional limits with a later discard

One IniParams test can govern a scalar limit and a later discard. Capture
the original limit, the intervening test and the discard calculation.
In the enabled branch, move one operand to the limit destination or
preserve its [previous value](#preserving-the-previous-value-of-a-dx11-register).
Replay the intervening test. In the other branch, preserve the entire
matched range. For example, with the same declarations as above, this
rule forwards the left operand and disables the discard when `x181` is
nonzero.

```ini
[ShaderRegexLimit.Pattern]
(?<limit>^min (?<dst>r\d+\.[xyzw]), (?<left>r\d+\.[xyzw]), r\d+\.[xyzw]\n)
(?<middle>add .+l\(-0\.333000\)\nge .+l\(0\.001000\)\nand .+\n)
(?<clip>min (?<x>r\d+\.[xyzw]), r\d+\.[xyzw], l\(1\.000000\)\nmin (?<y>r\d+\.[xyzw]), \k<x>, r\d+\.[xyzw]\n
add (?<z>r\d+\.[xyzw]), \k<y>, l\(-0\.333000\)\nlt (?<test>r\d+\.[xyzw]), \k<z>, l\(0\.000000\)\ndiscard_nz \k<test>\n)
[ShaderRegexLimit.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_nz $flag.x\nmov ${dst}, ${left}\n${middle}else\n
${limit}${middle}${clip}endif\n
```

The first limit feeds an offset, an ordered comparison and a Boolean
conjunction. The discard calculation starts with a scalar limit against
a literal, followed by a second limit against a variable, a constant
offset and an ordered less-than comparison. Each limit may use `min`
or `max`. The translator checks operand order and data dependencies.
The calculation must follow the conjunction in the same basic block.
Each intermediate result of the discard calculation must have a single
consumer.

The native shader evaluates the shared calculation once. A select feeds
the original limit result or the specified operand to its consumers.
The complementary condition gates the discard. If either site cannot be
identified uniquely or the two branches change the intervening calculation,
the rule remains inactive.

### Editing a weighted sum of two samples

When a single lookup does not match, the translator can reconstruct two
consecutive 2D lookups and their weighted sum. Both must use the same
input and sampler. The two instructions may read the same texture.
The translator checks the native multiply and add operands for each channel.
The two weights must be finite scalar constants and each must be the same
across RGBA. The following example swaps red and green in the sum.

```ini
[ShaderRegexBlend]
shader_model = ps_5_0
[ShaderRegexBlend.Pattern]
(?<blend>^(?<op>sample_indexable\(texture2d\)\(float,float,float,float\) )(?<first>r\d+)\.xyzw, (?<uv>v\d+\.xyxx), t0(?<tail>\.xyzw, s\d+\n)
\k<op>(?<second>r\d+)\.xyzw, \k<uv>, t1\k<tail>
mul (?<dst>r\d+)\.xyzw, \k<first>\.xyzw, l\(0\.250*\)\n
mad \k<dst>\.xyzw, \k<second>\.xyzw, l\(0\.750*\), \k<dst>\.xyzw\n)
[ShaderRegexBlend.Pattern.Replace]
${blend}mov ${dst}.xy, ${dst}.yxzw\n
```

The reconstructed `mul` and `mad` describe the data flow. The game keeps
its original arithmetic. The insertion can read `${first}`, `${second}`
and `${dst}` but can update only the sum and private temporaries. DXIL
requires four consecutive scalar additions. An ambiguous sum, a channel
permutation, a conflicting edit of either lookup or a replacement that
depends on a fixed temporary number leaves this edit inactive.

### Conditional coordinates and computed bias

The translator can reconstruct an `add` for a bias or explicit LOD and a
`movc` for a coordinate choice. Each operation can appear on its own.
For example, a selector can capture the following instruction sequence.

```text
add r5.x, cb0[0].x, cb0[1].x
movc r3.xy, r6.xxxx, v1.zwzz, v1.xyxx
sample_b_indexable(texture2d)(float,float,float,float) r0.xyzw, r3.xyxx, t0.xyzw, s0, r5.x
```

The sum uses the X components of two static rows, ordered by buffer
register and row for matching. Both coordinates must select ZW when the
same condition is true and XY otherwise, from one input. A pair of
lookups sharing a condition uses one `movc`. Independent conditions
produce two `movc` instructions before the lookups. Capture temporary
names in the pattern because the translator tries two allocations.

A `mul` can scale input XY by one component of a static constant buffer
row. Both products must use the same buffer, row and component. For
example, the following pair selects the first coordinates and scales the
second. The two calculations precede the lookups in matching order.

```text
movc r3.xy, r6.xxxx, v1.zwzz, v1.xyxx
mul r4.xy, v1.xyxx, cb0[1].zzzz
sample_indexable(texture2d)(float,float,float,float) r0.xyzw, r3.xyxx, t0.xyzw, s0
sample_indexable(texture2d)(float,float,float,float) r1.xyzw, r4.xyxx, t1.xyzw, s0
```

The replacement must retain the input calculations. An edit can read
the computed scalar and the sampled coordinates of the lookup being
edited, or of the second lookup for a weighted sum. The predicate is
opaque. The native shader keeps its original comparisons and arithmetic.
DXIL branches separate lookup sequences. Ambiguous output stores block
inference from the output color but still allow a unique lookup to match.

### Conditional texture sample replacement

A legacy pixel shader provider that declares one or two Texture2D resources
can work without a projection. After explicit mappings, the translator
tries the original Pattern and Replace on the reflected declarations and
reconstructed lookups. Each replacement must use the width check and
fallback shown below and change only the texture operand.

Automatic matching requires static texture and sampler registers and
an ordinary, biased or explicit LOD sample without instruction offsets.
The base coordinate can be two components from one input, a conditional choice or scaled XY
as described above. Bias and LOD can come from a literal, the first
component of a static constant buffer row or the sum of two such components. A component-wise
multiply of the sampled RGB or RGBA by the same components of a constant
buffer row can also be matched. When DXC reassociates fast multiplications,
a finite, nonzero literal gain can appear on either factor of a tint.
The translator retries a match with a different temporary number because
native shader IDs do not identify a DX11 temporary.

For automatic selection and result edits, a repeated lookup keeps its
original instruction position. For example, two biased reads of `t4` with
`s0` can use `v0.zyzz` and `v0.xyxx`. A pattern requiring `v0\.xyxx`
selects the second read. A single-lookup pattern matching both reads
leaves the shader unchanged. A separate edit of the first read can coexist
with a texture substitution on the second. Direct coordinates use the
first component to fill both unused lanes. An edit can read only the
components that supplied the matched coordinates.

If any indexed lookup with the same texture, sampler and method cannot be
reconstructed, automatic inference excludes that entire set. A missing
candidate could otherwise make a broad pattern appear unique. Explicit
projection mappings still require a unique native lookup for each binding
and method. For two different textures contributing to one output, a
[matching D3D11 blend observation](../../unified-shader.md#choosing-among-inferred-candidates)
can distinguish which lookup a single-lookup rule edited.

For a single lookup, the translator also recognizes `uv + delta * scale`
and `uv - delta * scale`. Both coordinates must use the same input row
and the same operation. The two DXIL products must share exactly one SSA
operand, the dynamic scale. Either product can have its operands reversed.
The legacy pattern sees a `mad` followed by a sample using its result.
The temporary registers and scalar lane are probed twice because native
shaders do not identify their original DXBC allocation. A replacement
must preserve the coordinate calculation and the sample's UV operand.

For a single lookup, the translator can reconstruct a normal map decode.
It traces the square root back through `1 - min(dot(xy, xy), 1)` or the
saturated dot product. Both coordinates must come from the same sample
and use the `2 * value - 1` remap. Supported inputs are red and green,
or red times alpha and green. A second decode of blue and alpha from
that sample allows a four-channel remap in the legacy pattern.
The replacement must preserve the entire decode. Only the texture
selection changes in the native shader.

For a pair, the translator requires two consecutive texture lookups in
the same basic block with the same input, sampler, sampling method and
bias or LOD. Each lookup can use direct, selected or scaled coordinates.
It matches in instruction order, even if the first lookup
uses a higher texture register. A pair may read one texture twice.
The two replacement slots must be distinct. Only one pair may match.
If either rewrite fails validation, neither is applied. At draw time each
unbound replacement falls back to its own original texture.

An automatic pattern can wrap a conditional sample produced by another
group. After a successful automatic or shared projection patch, the
translator exposes the alternate texture declaration and a block of this
form to other automatic patterns on the same shader.

```text
if_nz r189.x
sample_indexable(texture2d)(float,float,float,float) r0.xyzw, v1.xyxx, t61.xyzw, s0
else
sample_indexable(texture2d)(float,float,float,float) r0.xyzw, v1.xyxx, t0.xyzw, s0
endif
```

Match temporary numbers generically. A size check can test the width
directly or add width and height into a named temporary and test the
same component. The projected condition preserves that component.
The new branch must change only the alternate texture and keep the
entire previous block in its `else` branch. The last bound replacement
wins. With no replacements bound, the original sample supplies the value.
A failed patch supplies no projected branch.

DXIL and Vulkan try automatic providers in configuration order. When a
single-texture pattern finds no match, a later successful replacement
allows another attempt against conditional branches. The translator stops
when no earlier pattern can benefit from a new branch. Each provider can
apply once. Ambiguous matches and rejected rewrites are final. Command
lists retain configuration order on both cold and cached launches.

A physical texture binding can
supply one through a [layout alias](../materials/README.md#shared-texture-layouts).
The translator first checks the original lookup for a direct match. A
dependent match uses the layout's condition component and legacy register.
The native material already supplies the fallback at the physical slot.
The legacy alias itself needs no descriptor. The dependent texture still
needs a real SRV. The runtime can append a descriptor table to a graphics
root signature that contains root constants. It preserves the constants
when switching to the extended signature and back, including partial
writes and values supplied by bundles. A root constant occupies its
original `b` register and does not become a writable CBV descriptor.
The extended signature must fit within the D3D12 root signature size limit.

For additional context, use a shared projection. For example, a mapping
for a pass that samples `t0` with `s0` can include

```ini
dx12_projection = sample_indexable(texture2d)(float,float,float,float) r3.xyzw, v1.xyxx, t0.xyzw, s0
```

The provider's pattern must match the projected text. The following expanded
replacement illustrates the supported change. The provider declares `size`
in `temps` and the replacement texture `t61` in `InsertDeclarations`.

```text
resinfo_indexable(texture2d)(float,float,float,float) $size.xyzw, l(0), t61.xyzw
if_nz $size.x
sample_indexable(texture2d)(float,float,float,float) r3.xyzw, v1.xyxx, t61.xyzw, s0
else
sample_indexable(texture2d)(float,float,float,float) r3.xyzw, v1.xyxx, t0.xyzw, s0
endif
```

The translator finds the original instruction by the texture and sampler
registers and the sampling method. It accepts regular, biased, explicit
LOD and gradient samples with static handles. Exactly one instruction must
match each request. The other projected operands provide context for the
DX11 pattern and do not disambiguate repeated lookups. Use pass guards to
limit the mapping to shaders where the projected context holds.

The translated shader reads the alternate texture with the game's original
UV, sampler and sampling arguments. It selects that result when the texture
width is nonzero. Later lighting and material calculations use the selected
value. Several independent replacements can share a provider. A missing or
ambiguous lookup, an occupied replacement register or a change to another
operand cancels that provider's changes. An entire conditional block in
the original shader cannot be replaced by this form.

## Disk cache

With the default `dx12_cache_patched_shaders = 1` in `[Rendering]`, the runtime stores DXIL patches and match results in `cache_directory/Shaders/v2/Patched/DX12` with a separate file for each shader, stage and patch configuration. It skips shaders with no candidate groups, failed patches and patches that write to UAVs. An unmatched candidate that declares a UAV does not prevent caching a read-only result. Writes run in the background and may be skipped if the queue fills or the process exits.

On a later run the runtime checks the original shader, candidate groups in order, IniParams register, patch compatibility, DXC and validator binaries, and file checksum. It validates patched bytecode and reconstructs bindings from current declarations and reflection. An invalid entry causes a fresh patch. If D3D12 rejects a pipeline using a cached patch, the runtime reapplies the patch once. Identical bytecode keeps the cache entry. Otherwise the runtime discards the entry and retries the pipeline with the fresh result.

Set `dx12_cache_patched_shaders = 0` to disable disk reads and writes for DXIL patches. This leaves in-memory reuse and the separate `cache_shaders` setting for CustomShader compilation unchanged.

### D3D12 pipeline variants

With `cache_shaders = 1` and `dx12_cache_pipelines = 1` (both defaults),
the runtime saves driver-compiled pipeline variants under
`cache_directory/Shaders/v2/Pipeline/DX12`. These entries share the
`shader_cache_size_mb` budget. The key includes the adapter model, driver
version, shader bytecode, root signature, input layout and final pipeline
state. If the driver rejects a cached blob, the runtime retries without
the blob. Set `dx12_cache_pipelines = 0` to disable this disk cache.

Shader preparation and pipeline compilation use separate background queues.
`shader_precompile_limit` bounds each queue. A predicted variant can be
reused only when the draw requests the same variant of the same pipeline.
Draw-specific state can still require synchronous creation on first use.

With `dx12_dump_hashes = 1` in `[Hunting]`, the `Shader totals` line in `dx12_report.txt` records cumulative shader hashing, reflection, DXIL processing, disk hits and mod pipeline creation. DXIL processing includes cache lookup, validation, patching on misses and preparation for writing. Background writes report successful and failed attempts separately, with their combined time.

## Legacy declaration matches

The declaration list includes space-zero samplers and their modes from DXBC
declarations or DXIL metadata. For DXBC pixel shaders, `ps->srv_sampled(i)`
uses the first access to each texture in instruction order. Indirect texture
selection disables automatic slot matching when the register cannot be determined.

Direct3D 12 and Vulkan link declaration matches and unconditional stage callbacks in the same section order. This order includes successful DXIL patches and legacy pixel shader groups translated by the shared compiler on Vulkan. A classifier can set a variable before a later section runs `CheckTextureOverride = ib`. A `post` command can clear it after the draw. The order includes the section namespace.

For a legacy group without replacements or inserted declarations, the runtime tests every pattern against a Direct3D 11 style declaration list. Explicit `dx12_match_*` conditions take precedence on Direct3D 12. Instruction sequences and exact temporary register counts cannot be recovered from this list.

Direct3D 12 reads vertex and pixel declarations from DXBC tokens or DXIL reflection and direct handle uses. Constant buffer access analysis supports DXIL `createHandle` and `cbufferLoadLegacy` with direct register selection. It uses the highest constant vector read for immediate indexing and the declared range for dynamic indexing. If access analysis fails, the runtime skips the DXIL declaration match. The runtime analyzes a stage at shader registration when a classifier, cutout mask or a command using `cb_type`, `cb_size` or `srv_sampled` needs it. After adding the first such rule for a stage, restart the game if earlier shader creations lack this information.

## Legacy cutout masks

Direct3D 12 and Vulkan recognize the same [cutout mask](../spirv-shader-regex/README.md#d3d11-patches-of-mods-on-vulkan) operation. The legacy patch checks an IniParams value, reads a channel of a Texture2D at the fractional UV and discards pixels below a threshold. The Direct3D 12 conversion requires a matching DXIL pixel shader with a separate UV input, the configured IniParams register and an unused mask register in space 0. A missing mask or a different IniParams value leaves the pixels unchanged.

## Legacy material atlases

The DX12 runtime can recognize a legacy pixel shader patch that samples a packed mip atlas for four material textures. It reads the texture registers, typed buffer gates, mip layout, coverage mask and lighting constants from the original `Pattern`, `Pattern.Replace` and `InsertDeclarations` sections. It applies the converted patch to matching native DXIL pixel shaders. The conversion also supports the associated UV overlay, packed coverage flags and texture-array blend when their instruction patterns match.

This conversion covers the material atlas operations above. Other legacy replacements, including additional fade and discard instructions, need a DXIL patch for those effects.

Use `dx12_dump_hashes = 1` in `[Hunting]` to list D3D12 shader hashes and declarations in `dx12_shaders.csv`. `dx12_match_*` keys can identify a shader before a `DxilPattern` is applied.
