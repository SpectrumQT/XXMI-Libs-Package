# Shader fingerprints

> [!NOTE]
> **[Fork extension](../README.md#fork-extensions)** — The `FingerprintOverride`, `FingerprintRegex` and `FingerprintFix` sections require the fork. See [coverage by shader format](#coverage-and-reload).

A fingerprint selects an original shader by its interface, resource use and instructions.
It can keep a mod working after an update changes the shader hash. Two unrelated
passes can share these features. Check similar passes and scenes where the target
should be absent before shipping a rule.

Use `FingerprintOverride` for commands, `FingerprintRegex` for a pattern gate and
`FingerprintFix` for a compiled replacement. Older DLLs can ignore these separate
section prefixes. Putting a fingerprint key in a legacy `ShaderRegex` section
could leave its commands unconditional on older versions.

**Regenerate references when upgrading to the texture access layout.**
The prefixes `sfp1-` and `sff1-` and the `.sfc` version number 1 are unchanged.
Update the DLL and `ShaderFingerprintTool` together. Capture the original
shaders again, regenerate Family tokens and replace the references in your INI.
Earlier captures lack the required access data. The runtime rejects the
entire selector if any individual or Family member uses the old layout,
even when the shader hash matches. Hash-only rules are unchanged.

## Author a rule with Nahida Desktop MCP

With `[Desktop] channel = 1`, check `xxmi_get_session` for `shader_analysis`.
The MCP workflow does not run `ShaderFingerprintTool.exe`. Read and analysis
access allow inspection of retained shaders. Control is also required to start
collection, save a baseline or export a draft.

1. Start `xxmi_shader_analysis` with `action=begin`. Keep the private `analysis`
   ID. Poll `status` until `scan=complete` and check `source_unavailable`. Collection ends
   after five minutes. If the original was discarded, recreate the shader or
   restart with `capture_shader_fingerprints = 1` before shader creation.
2. Request `fingerprint` in `xxmi_inspect_shader` for either a live shader
   (`stage` and `hash`) or a completed capture (`capture`, `draw` and `stage`).
   Use the returned `shader_id`, not a numeric record ID. Search related shaders
   with `xxmi_search_shaders` and check slot changes with `xxmi_compare_shaders`.
3. Supply same-stage `include`, `exclude` and optional `review` IDs to
   `xxmi_generate_shader_rule`. Strict is the default. Validate its `rule_id`
   with `xxmi_validate_shader_rule`. Review additional matches in other scenes.
   Check `inconclusive` and `incomplete`. A partial scan or missing exclusions
   cannot establish that the rule is unique.
4. With approval, use `xxmi_export_shader_rule` with `confirm=true` and a unique
   `FingerprintOverride` section name. It creates a new `.ini.disabled` draft
   in Desktop application data. Add the desired commands and review the file
   before installing it. Export never modifies a mod or reloads configuration.
5. End collection with `xxmi_shader_analysis` and the saved ID. Temporary handles
   expire; save a baseline before closing the game to compare across updates.

See the [Desktop protocol](../../desktop-channel.md#shader-analysis) for limits.

## Collect a reference

1. In `[Hunting]`, set `marking_actions = fingerprint` before starting the game.
   Mark the selected VS, HS, DS, GS, PS or CS to copy its `sfp1-` token.
   This takes precedence over `clipboard` for shader marks. Keep any other
   desired marking actions on the same line.
2. To collect a scene, set `capture_shader_fingerprints = 1` before shader
   creation and run Frame Analysis. Each capture contains `shader-<id>.sfc`
   files and `shader-draws.tsv`. Each row lists API, frame, draw, stage and
   record ID. IDs are local to the process. The versioned JSON records store
   original features and the public hash. Binary dumps use the existing settings.
3. Use `ShaderFingerprintTool.exe` from the release to inspect a directory or
   individual records. The tool prints ID, hash, entry point where available
   and token or `insufficient`. Mod users only need the runtime.

```powershell
.\ShaderFingerprintTool.exe replay .\capture
.\ShaderFingerprintTool.exe family .\Map.ini --include .\day\shader-3.sfc .\night\shader-8.sfc --exclude .\cutout\shader-4.sfc --review .\update
```

Each label accepts files and directories of `.sfc` files. Directory scans
cover the top level. Include confirmed examples of the same role and exclude
nearby passes of the same stage. Review reports additional matches without
training on them. The report includes the decision and native operation and
triple overlaps in thousandths. A common match has no native overlap scores.

The tool groups by stage, derives shared constraints and emits one `sff1-`
Family token per group. It rejects unresolved inclusions, matching or
unclassifiable same-stage exclusions and conflicting labels. Without
same-stage exclusions it warns that false positives remain untested.
The output path must be new. Review the generated selector, give the section
a unique name and add the desired commands before enabling it.

## Match commands

Replace angle-bracket placeholders with the complete values from your capture.
Keep each token on a single line.

```ini
[FingerprintOverrideMusic]
match_fingerprint = <music-token>
match_resources = texture=1 sampler=1 cb=1
pre ps-t[FilterOriginal] = ref ps-t3
post ps-t1 = ref ps-t0
```

The example assumes a [texture filter](../filters/README.md) named
`FilterOriginal`, a replacement at `ps-t3` and a saved original at `ps-t0`.
Choose bindings that exist on the actual draw. The shader identifies a pass.
The filter still checks the bound texture on each draw.

```ini
[FingerprintOverrideMap]
match_mode = family
match_fingerprint = <day-token>
match_fingerprint = <night-token>
match_outputs = o1.xyzw o2.xyzw o3.xyzw
run = CommandListMap
```

| Key | Meaning |
| --- | --- |
| `match_fingerprint` | Required. Up to 64 individual references of one stage, or one generated Family token. Duplicate individual tokens count once. |
| `match_vs_fingerprint`, `match_hs_fingerprint`, `match_ds_fingerprint`, `match_gs_fingerprint`, `match_ps_fingerprint` | Optional in `FingerprintOverride`. Require one token per additional graphics stage on the same draw. All stages use the same `match_mode`. |
| `match_mode` | `strict` by default. `family` allows more instruction changes. Both apply automatically. |
| `hash`, `hash_dx12`, `hash_vulkan` | Optional exact alternative for the active API. A valid fingerprint selector and supported original are still required. |
| `match_outputs` | Require the listed pixel outputs `o0` through `o7` with exact channel masks. Additional outputs are allowed by this constraint. |
| `match_resources` | Space-separated exact counts for any of `cb sampler texture structured raw storage`. |
| `map_resources` | Optional in `FingerprintOverride`. Resolve the listed reference slots on the selected shader. Requires an individual first reference and cannot be combined with `filter_index`. |
| `match_cb_bytes`, `match_cb_used` | Require a constant buffer with the declared size or observed access extent in bytes. When both are specified the same buffer must satisfy both. An unknown range cannot satisfy a required value. |
| `filter_index` | Override callback filter. Existing explicit filters take precedence. Conflicting values at the same fingerprint priority leave the fingerprint filter unset. |

Required constraints apply to both exact and fingerprint matches.
A section matching both paths runs once. Separate matching sections can
all contribute commands. Existing hash and pattern callbacks retain their
order. Fingerprint overrides append Strict before Family. Moving a command
into a hybrid section avoids duplicating it in a separate hash section.

### Follow a resource when its slot changes

Use the first individual `match_fingerprint` token as the reference for
literal command slots. Regenerate it from a fresh capture to include texture
read counts and output dependencies. A generated Family token has no designated reference slots.

```ini
[FingerprintOverrideTint]
match_fingerprint = <pixel-token>
map_resources = t5 cb0
pre ResourceSavedTint = ref ps-t5
pre ps-t5 = ref ResourceTint
post ps-t5 = ref ResourceSavedTint
```

Here `ResourceTint` and `ResourceSavedTint` are mod-defined resources. If
the sampled texture moves from `t5` to `t1`, the save, replacement and restore
all use `ps-t1`. The requested constant buffer must also resolve uniquely.
List only the slots that need to follow the shader. Unlisted slots and the
other stage keep their original meaning. The mapping applies within the
callback and command lists it runs. A nested texture override receives the
physical `this` target and uses its own slot numbers.

The runtime resolves all requested slots when linking the callback. A
missing or ambiguous role disables the entire callback, even for an exact
hash match. The criteria are texture dimension, scalar type, depth and
sample count, filtered or gathered reads and direct loads. Structured
buffers use stride, raw buffers use kind, and constant buffers require equal
reported byte sizes. If two textures have the same profile, the runtime
can distinguish them by the output channels they feed in straight-line
code. A conditional discard that leaves only one path to the output
can retain these roles. For example, one may supply red and green while the other supplies
blue and alpha. If a profile is unique in the reference but occurs twice
in the target, both target masks must be known and exactly one must
match the reference. Missing or identical masks leave the mapping ambiguous.
The runtime cannot infer material names such as albedo or normal from a
channel mask. DXBC may report a shorter buffer than DXIL
when the shader reads only its prefix.

Use `t0` through `t127` and `cb0` through `cb13` on the primary stage.
D3D uses space zero. Vulkan uses XXMI view and uniform buffer indices in
declaration order. Multi-entry SPIR-V modules and vertex views subject to
storage buffer reordering cannot supply those mappings. Use individual
literal commands for mapped slots. Dynamic slot expressions, sampler and
UAV slots, shader code and replacement binary bindings are outside this
mapping.

### Match multiple graphics stages on the same draw

If a vertex shader is shared by several passes, select the pixel shader
that identifies the intended pass on the same draw in `shader-draws.tsv`.

```ini
[FingerprintOverrideBlur]
match_fingerprint = <vertex-token>
match_ps_fingerprint = <horizontal-blur-pixel-token>
handling = skip
```

For a pixel shader reference, use `match_vs_fingerprint` instead. The
additional condition applies to pre and post commands, including when
the primary shader matches by hash. A missing or ambiguous partner
prevents execution. The other layout constraints apply to the primary
shader. Use one individual token or, in Family mode, one Family token
for the partner. Paired conditions cannot set `filter_index` or be used
in `FingerprintFix` or `FingerprintRegex` sections.

For example, this rule skips a draw only when the hull, domain and geometry
shaders all match. Each companion must name a different stage from the primary.

```ini
[FingerprintOverridePatch]
match_fingerprint = <hull-token>
match_ds_fingerprint = <domain-token>
match_gs_fingerprint = <geometry-token>
handling = skip
```

### Match a compute dispatch

Use the compute token directly. A dispatch has no companion graphics stages.
On DX12, pre and post commands run once per intercepted Dispatch or
ExecuteIndirect call with a compute signature. The latter may submit a batch
of dispatches. The GPU determines the actual count, group dimensions and any
root arguments supplied by the argument buffer. These values are unavailable
to the CPU-side selector. Skipping the call skips the entire batch.

The following rule requires exactly one storage resource.

```ini
[FingerprintOverrideCompute]
match_fingerprint = <compute-token>
match_resources = storage=1
handling = skip
```

## Gate a pattern

```ini
[FingerprintRegexMap]
shader_model = ps_5_0
match_fingerprint = <map-token>
handling = skip

[FingerprintRegexMap.Pattern]
dcl_output o1\.xyzw\n
```

The original must satisfy the selector and the active pattern must match.
The selector also applies when a DX12 projection uses the group as a provider.
Keep the usual `Pattern.Replace`, [DXIL](../dxil-shader-regex/README.md)
or [SPIR-V](../spirv-shader-regex/README.md) sub-sections for the target
backend. Supply a native pattern when the backend needs one. A fingerprint
cannot translate an assembly patch. A group with no pattern is invalid.

## Replace a whole shader

```ini
[FingerprintFixSign]
match_fingerprint = <sign-token>
replace_dxbc = Shaders\Sign.dxbc
replace_dxil = Shaders\Sign.dxil
replace_spirv = Shaders\Sign.spv
```

Specify at least one compiled binary relative to the included INI or the
runtime directory. Each binary must be word-aligned and at most 16 MiB.
The runtime selects the original format and checks stage, entry, typed
inputs and outputs, resource layouts and actual bindings. It rejects an
embedded D3D root signature. Vulkan requires a single matching entry point
and validator acceptance. The driver must accept the resulting shader or
pipeline. Keep binding numbers fixed even if the selector tolerates changes.

An explicit DX11 ShaderFixes replacement takes precedence. A pattern that
patches shader code takes precedence over a whole fingerprint replacement.
A pattern that only runs commands or sets a filter can run alongside the
whole replacement, including on Vulkan. Among whole fixes
the priority is exact hash, Strict, then Family. Different winners at the
same priority cancel replacement. A missing or incompatible winning binary
leaves the game shader in place. The runtime never searches captures for
replacement code. Fix sections accept selectors and file names only.
Commands in other sections are independent and can run when a fix fails.

## Coverage and reload

| Runtime | Original formats | Tested rendering path |
| --- | --- | --- |
| DX11 | DXBC | WARP and hardware, pixel shader, filtered texture and restoration, binary replacement and pattern cache |
| DX12 | DXBC and DXIL | WARP and hardware, pixel shader with a retained graphics pipeline and binary replacement, DXIL pattern callback |
| Vulkan | SPIR-V | Native graphics pipeline, pixel shader pattern callback, vertex and pixel replacement and reload |

Version 1 accepts VS and PS with 5 to 4096 normalized operations.
HS, DS and GS accept 3 to 4096 operations. CS accepts 3 to 8192 operations.
These four stages require known resources and stage execution metadata.
Mesh and amplification shaders are unsupported.

The additional stages match within the original binary format. Include a
reference for each target format when generating a Family. The execution
data distinguishes compute workgroup sizes, geometry input and output
primitives and limits, and tessellation modes and control points where
declared. D3D patch constants and geometry stream signatures also participate
in matching. A replacement must preserve the execution data.

DX11 and DX12 WARP tests exercise HS, DS and GS together. DX12 tests also
exercise compute callbacks and replacements in DXBC and DXIL. The Vulkan
dispatch test covers compute callbacks. Vulkan compute replacements require
a single entry point, a live pipeline layout and a pipeline with no extension
chains, creation flags or specialization data. Compute callbacks do not
provide Vulkan descriptor remapping.

A vertex replacement that translated a test
triangle matched direct rendering on DX11 DXBC and DX12 DXBC and DXIL with
WARP and hardware. Validate vertex replacements on the target pipeline.
Unresolved specialization, incomplete descriptor layouts and ambiguous public hashes
cannot safely select automatic actions. A multi-entry Vulkan module may
produce separate capture records. On SPIR-V 1.4 and later, declaration-only
`FingerprintRegex` patterns use the selected entry's interface and resources
while preserving module slot numbers. Ambiguous bindings prevent this match.
If a second entry is observed for the same module hash, the runtime removes
the fingerprint callbacks and restores any independent filter.
Shared patch plans require a single entry.
SPIR-V fragment shaders that write depth require native references with the
same depth execution mode. A whole replacement must preserve that output.
DXBC and DXIL shaders with `[earlydepthstencil]` and SPIR-V shaders with
`EarlyFragmentTests` are excluded from automatic selection and whole
replacement. The same restriction applies to unsupported SPIR-V fragment
outputs such as sample masks and stencil references.

DXBC and DXIL replacements must preserve each sampler's mode. Comparison
and mono samplers require native references. Recapture those shaders if
the original records did not distinguish sampler modes. Existing default
sampler tokens still work.

Texture declarations must have a known 32-bit float, signed integer or
unsigned integer return type. Mixed or unknown return types prevent automatic
selection and whole replacement. Pixel inputs distinguish flat, linear and
non-perspective interpolation, including centroid and sample qualifiers.
Cross-format matching distinguishes pixel shaders that read `SV_SampleIndex`,
`SV_Coverage` or `SV_InnerCoverage`. Recapture shaders with these inputs,
integer textures or non-default interpolation if the reference predates
these checks.

DXBC and DXIL distinguish the declared sample count of `Texture2DMS` and
`Texture2DMSArray`. An unspecified count matches only another unspecified
count. SPIR-V multisampled images require native references. DXIL structured
UAV replacements must preserve counter, global coherence and rasterizer
ordering requirements. A UAV with any of these flags needs a native reference.

SPIR-V depth images and comparison samplers require native references.
The runtime tracks depth comparisons for both combined and separate
samplers. An unresolved comparison binding prevents automatic selection
and whole replacement.

SPIR-V native matches and replacements must preserve uniform buffer member
offsets, scalar types, bit widths, vector sizes and enclosing array lengths
and strides. Buffers containing matrices require native references and must
also preserve matrix dimensions, storage order and strides. Recapture SPIR-V
references for buffers with scalar or vector members if the original records
omitted their layouts.

SPIR-V storage buffers support a single array of scalars or vectors with
a known offset and stride. They require native references with the same
element type, bit width and component count. A fixed array must retain its
length. A runtime array must remain a runtime array. Other block layouts prevent automatic
selection and replacement. Fragment outputs preserve the dual-source
blending index. Secondary outputs require native references.

Recapture affected shaders if the reference predates these checks.

SPIR-V input references include the type and identity of `VertexIndex`,
`InstanceIndex` and `FragCoord`. Other built-in inputs prevent automatic
selection and whole replacement.

SPIR-V vertex references include position, point size, clip distances and
cull distances, whether declared separately or in a built-in block.

DXIL supports single read-only raw buffer bindings (`ByteAddressBuffer`).
Raw buffer arrays and writable raw buffers prevent automatic selection.

Native matches check texture swizzles, operand modifiers and supported
constant buffer reads in DXBC, sample component selections and uniform
offsets in SPIR-V, and selected resource reads in DXIL. DXIL also requires
equal constant buffer read counts. Changing offsets or sample coordinate
calculations can require another reference even in Family mode.

Both modes compare known Gather channels, array slices, explicit sampling
levels and constant texel offsets. A dynamic value can leave that field
unknown. Static constant buffer reads in DXBC and uniform loads in SPIR-V
are collected independently of the vertex and pixel expression graph.

For multiple textures, matching compares the distribution of sample and
direct load counts by texture shape. When both shaders have complete output
dependencies, it also compares which output components each texture feeds.
Swapping physical slots preserves these roles. An unresolved texture handle
prevents automatic texture slot mapping. Reading a known UAV in DXIL does
not add a read to the SRV with the same register number.

Native references take precedence for their format. Strict requires equal
instruction counts by operation and at least 90% overlap of consecutive
triples. Family normally requires 75% operation and 62.5% triple overlap.
Both require compatible structure. When the target format has no reference,
the runtime can recognize selected position transforms, vertex-ID geometry
with texture loads, pixel shaders with direct loads or multiple samples,
and traced multi-output and single-sample pixel shaders. The profiles
compare system inputs, typed interfaces, resource shapes and normalized
operations.

Fresh captures also record selected dependencies between inputs, texture
reads and outputs. The runtime can recognize the following cases across
DXBC, DXIL and SPIR-V when it can trace the required values.

- A vertex-ID switch writes constant components for each case and the
  default path. Repeated reads of the same constant index in one 1D
  texture at mip zero count once in this profile. It requires at least
  two distinct indices.
- A pixel shader tests both an input and a sampled channel before
  discarding pixels. The profile compares the thresholds, sample
  coordinates and color expressions, including supported branch merges.
- A single-output shader without resources computes its result from
  inputs and arithmetic. Vector operations and multiply-adds are compared
  as scalar expressions for each output component.

For multi-output pixel shaders without resources, Strict compares traced
color expressions. Family can vary one full color output when at least
three other full outputs agree. Across formats, include examples that
demonstrate which output varies. With one native example, the varying
output must change which channels depend on inputs or differ only by a
positive final RGB scale on a computed value. In the latter case FXC may
repack scalar writes. DXBC Family can accept lower overlap if all output
expressions agree after removing the scale and the shader uses only
unmodified moves, returns and the same counts of add, multiply and
multiply-add operations.

For supported UI and layered pixel shaders, native Family can also vary
a positive final RGB scale while preserving the alpha expression, sample
coordinates, buffer components and operation overlap. Strict and
cross-format matching still compare the exact traced expressions.
One texture may be sampled several times with one sampler and one
constant buffer. A clamp is optional when the full expression is known.
A matching layout alone cannot authorize a cross-format match.

All three formats compare the X, Y and mip expressions of supported
direct 2D texture loads. This can separate atlas layouts
that have identical operation counts but use different tile sizes.
Constant indices in a 1D parameter texture remain distinguishable when
the shader also reads a 2D texture.

Missing or conflicting expression evidence can reject a match even in
Family mode. Unsupported control flow, reassociation
and compiler optimizations can prevent recognition. Different shaders
can still share the observed features. Use Strict when a small change
such as an extra alpha multiplier must distinguish two passes. Verify
both examples before enabling a rule. Prefer at least one capture per
target format. The [measurements and token layout](../../../tools/harness/shader-scope/fingerprint-measurements.md)
describe the tested cases and provisional thresholds.

The runtime analyzes an original on first observation and keeps the original
and summary in process memory. The registry uses `shader_cache_memory_mb`
as a separate retention limit. Zero disables new registrations. Configuration
reload reuses retained features and re-evaluates selectors. When fingerprint
fixes are present, `reload_fixes` also schedules a configuration reload to
reread the binaries. Remove rules and reload to stop using them.

When deferred includes or a reload first enable fingerprints, the runtime
also scans the originals retained by the graphics backend. This includes
shaders created before the first Present. Missing bytecode or an exhausted
retention budget may still require recreation or a restart. If an original
cannot be retained, its public hash is excluded from automatic selection
until restart. If a second original makes a hash ambiguous, its fingerprint
actions are withdrawn.
A changed binding, entry point or shader role can require new references
and replacement files after an update.
