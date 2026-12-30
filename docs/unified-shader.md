# DX11 shader compatibility on D3D12 and Vulkan

> [!NOTE]
> **[Fork extension](ini-language-extensions/README.md)** — The fork translates supported DX11 shader patches for D3D12 and Vulkan. The original DX11 INI syntax remains usable with upstream XXMI on D3D11.

Keep the DX11 version of a mod and its dependencies. The DLL reads the
original INIs and runs their command lists. See the [upgrade instructions](INSTALLATION.md#dx11-mods-on-dx12-and-vulkan)
before switching from a NativeMaterials installation. A missing provider
cannot be supplied by a profile. If a mod requires RabbitFX, install it.

## Automatic translation

In `d3dx.ini`, set `unified_shader` under `[Rendering]` and press **F10** to reload.
The default is `1`, including when the setting is absent. Set it to `0` to
disable automatic translation and inference by the shared compiler on DXIL
and SPIR-V. Cached patches from the previous setting do not need to be deleted.

D3D11 ShaderRegex, explicit `DxilPattern` and `SpirvPattern` rules and their
projection mappings remain active. The existing cutout, atlas and Vulkan
recipe conversions also remain available.

## Initial scope

| Runtime | Provider used for validation | Character INIs checked |
| --- | --- | --- |
| ZZMI D3D12, DXIL | RabbitFX 7.10 and KatMatcapFX 1.2 | Phoenix Midnight |
| WWMI D3D12, DXIL | RabbitFX 8.4 and KatFXMatcap 1.1 | Aemeath and Mornye |
| EFMI Vulkan, SPIR-V | RabbitFX 2.8 and KatFXMatcap 1.1 | Gilberta |

These are test inputs. Matching uses the shader and the supplied rules.
No provider version selection is required. Other versions can work when
they use the same supported operations. GIMI and SRMI retain their D3D11 path.

### How translation works

D3D11 continues to run ShaderRegex against DXBC assembly. For native DXIL
and SPIR-V shaders, the loader classifies the replacement at config load.
The backend describes the available inputs, samples, constant buffers,
control flow and outputs. The shared compiler applies the original pattern
and captures to supported representations of those operations. It emits
typed operations, resolves resource requirements and checks whether
multiple edits can use the same shader. The backend emits and validates
the native patch. Existing command lists supply the per-draw values and
bindings. The patch cache can reuse compiled shaders between launches.

The loader indexes patch rules by shader stage. The first request for a
game shader checks its declarations and retains eligible rules in their
original order. A material can enable a rule that the base shader did
not use. Vulkan performs this classification on the patch worker and
uses the same selected rules for the disk key and the generated module.
Rules with raw UAV writes can run without a disk key.

Each shader can reuse its base result and most recent material variant.
The material key includes the source texture, destination and lane of
each alias. Vulkan modules with multiple entry points use the full
entry-specific lookup. For a repeated pair of base and variant results,
the shim reuses the ordered list of extra callbacks. Pre and post
commands still execute in draw scope. The binding step reads live
resources again after pre commands. Reloading the configuration
discards these decisions. A rejected cached shader goes through the
backend's existing retry path.

For diagnostics, enable `shader_cache_stats = 1` and `log_level = info`
in `[Logging]`. The cumulative `Shader selection` report distinguishes
submitted game draws and recorded mod batches. Compare two reports after warmup. A static
rejection skips the patch map. A probe consults that map. Callbacks
count eligibility checks for material aliases, and callback plans count
rebuilds of the command list for a pair of results. Selections count
ready shader lookups on the draw path and can exceed the number of draws.
Variants count patched shader results, including validated disk hits.

For a sequence of conditional texture substitutions, the compiler checks
the destination, coordinates, sampler, swizzle and sampling arguments
against the original lookup. Each replacement must have an original
fallback and a size test for its own texture. Two temporary register
allocations must agree. The backend reuses the original sampling
instruction with the selected image. This preserves the game's bias or
LOD. Supported effects can update sampled colors, discard pixels by
alpha, or write conditional emission. MatCap requires a recoverable
normal and any required transform.

For DXIL and SPIR-V sample sequences, the compiler tracks the original
lookup order after filtering. Skipped lookups and control-flow boundaries
leave opaque lines in the projected sequence. A pattern can capture and
restore the entire gap. Rules requiring adjacent samples cannot cross it.
Gap lengths are estimates based on the native instructions, so bounded
patterns can behave differently from DXBC.

Repeated sums of the same two constant-buffer rows share a projected
bias register, including when the operands are reversed. Distinct sums
and distinct UV selection conditions use separate registers. A sequence
replacement must preserve the order and count of projected operations
between lookups. If it drops, duplicates or reorders those operations,
the compiler skips the sequence replacement as a unit.

### Choosing among inferred candidates

DXIL and SPIR-V use the same integer ranking for automatic normal and
sample edits. Ranking runs when building a patch. Draws reuse the selected
result. A single eligible candidate follows the existing validation path.
With several candidates, the leader must reach both thresholds in the
`[Rendering]` section of `d3dx.ini`. The defaults are 85 points and a lead
of 15 points over the runner-up.

```ini
[Rendering]
unified_shader_min_score = 85
unified_shader_min_margin = 15
```

Both settings accept integers from 0 to 100. Missing or out-of-range
values use the corresponding default. Press **F10** to reload. A change
to either threshold selects a separate cache entry for affected rules,
including previously rejected matches.

For example, scores of 95 and 85 give a lead of 10. Lowering
`unified_shader_min_margin` to 10 allows that choice. Lower thresholds
can select an unintended candidate. Ties are always rejected, even with
both thresholds set to zero. Candidate order has no weight. Resource,
control-flow and native patch validation still apply.

| Evidence | Points |
| --- | ---: |
| Matching projected pattern | 60 |
| Recovered length, packed normal output, complete two-axis transform or original sequence input declaration | +25 |
| Lower bound recovered from a vector normalization | +10 |
| Matching D3D11 observation of a direct two-texture blend, including its data flow | +40 |

The blend bonus applies to a single texture substitution or sample update.
The original D3D11 rule must have edited one of two implicit 2D reads with
the same sampler and direct XY coordinates. The native shader must reproduce
the texture pair, sampler, two distinct constant weights and full output
target. With shader caching enabled, D3D11 records which lookup each rule
edited after earlier rules ran. The record depends on the order and
contents of preceding rules that can change the shader. Restoring those
rules restores access to their previous observations.

Each successfully patched DXBC cache entry retains its sample, guard and
vertex observations. Fresh analysis and cache hits merge the same records.
The profile snapshot lives in `Observations/dx11.bin` under `cache_directory`,
outside the compiled shader eviction budget. Writers merge the latest file
before replacing it. Replaying a shader cannot undo a conflict. Conflicts
remove the sample bonus or prevent selection of the affected guard or
vertex input. An unrelated vertex input remains eligible.

A configuration uses a fixed snapshot. Press **F10** after collecting new
D3D11 evidence to use it. The next launch also reads the snapshot. Changes
to relevant evidence invalidate the corresponding native patch keys.
Older summaries without verifiable context require fresh D3D11 evidence.

A sequence competes as a complete edit. If the original input declaration
and a projection restricted to XY produce the same edit on the same
bindings, they count as one candidate. For distinct edits, the original
declaration scores higher. Guard, discard and
vertex operations keep their own control-flow and source checks. Explicit
mappings retain their binding requirements.

With shader cache statistics enabled, the log lists the rule, operation,
candidate count, two leading scores, actual lead, thresholds and decision
for competing matches.
The cumulative report separates tied and weak matches from failures to
emit a selected patch.

### Reload and recovery

D3D12 retains the original graphics stages while a pipeline is live. A
rule added after pipeline creation can request access analysis on reload.
Hunting retains visited programs until the visited list is cleared.
Changing the rules rebuilds command links and filter decisions against
the current configuration.

D3D12 and Vulkan can draw the original shader while a patch or a pipeline
is unavailable. Temporary failures retry after 1, 2, 4, 8, 16, 32 and
then 60 presented frames. A device admits one due retry per frame. An
inactive pipeline waits for its next use. A repeated unknown driver
failure suspends that variant after one clean retry. **F10** allows a
new attempt and rechecks missing compiler dependencies. An unchanged
reload keeps the delay for transient failures.

Enable `shader_cache_stats` in `[Logging]` to inspect the evidence
revision, rule matches, callbacks, native creation results and retry
deadlines. The [render trace](../tools/harness/etw/README.md#xxmi-event-fields)
also records the actual pipeline, shader and SRV masks for traced draws.
A match alone does not establish that the effect reached the draw.

### Limits

* The compiler supports a subset of D3D11 patch semantics. Bytecode
  replacement, arbitrary PCRE matches over compiler-specific instruction
  order and arbitrary register lifetimes cannot be translated in general.
  The D3D12 DXBC path has separate, narrower support.
* Ambiguous sites or unsupported instructions can leave a shader or an
  individual effect unchanged. A working texture override does not imply
  every mask, shadow, outline, brightness mode or extra pass is present.
* Explicit [Material and TextureLayout commands](ini-language-extensions/materials/README.md)
  remain available to mod authors. Existing DX11 mods need no conversion
  to these commands. The old provider fingerprint, virtual sections,
  automatic helper rewrite and ownership rules have been removed.

## Game render targets

Command lists can check two capabilities independently of shader translation.
These operands describe the backend. Check the actual slot for a null binding
before using it.

| Operand | D3D11 | D3D12 | Vulkan |
| --- | --- | --- | --- |
| `dll_game_targets` | Yes | Yes | Single-subpass framebuffers |
| `dll_game_texture_copy` | Yes | Restricted | No |

During a D3D12 draw, `o0` through `o7` and `od` expose tracked 2D color and
depth views. Pixel and compute UAV queries use the active descriptor tables.
A `ref` to a game texture preserves its identity without keeping the game's
allocation alive. A later copy requires the same live allocation and a known
state on the current command list.

D3D12 supports whole-resource copies to compatible mod textures with one
mip and one array slice. A custom draw or dispatch that depends on the
current scene runs on the game's list. The shim restores resource states
and pipeline bindings before the game resumes. It skips operations that
require switching targets, copying or dispatching inside an explicit
D3D12 render pass or bundle. A mod that inherits the game's vertex shader
can draw to contiguous mod color targets without a depth target when its
shaders and resource bindings fit the game pipeline.

D3D12 can skip a slot check when a global condition already selects a
branch with no work for the draw. For example, a once-per-frame pass
guarded by `!$done && o0 !== null` can skip looking up `o0` while
`$done` is set. Clearing the flag makes the next draw check the slot
again.

Vulkan exposes attachment metadata for supported single-sample 2D images
in ordinary framebuffers created for a single subpass. Dynamic rendering,
imageless framebuffers and copying or writing game attachments from a
custom pass are unsupported. An occlusion query prevents restarting the
pass but leaves the attachment metadata visible.

## Checking a mod

Compare the same pose, lighting, camera and mod settings against DX11.
Check diffuse, normals, lightmaps, alpha edges, emission and moving
reflections. Toggle the effect, switch characters, reload with F10 and
repeat after a restart. Check for stale textures on the next draw.

For a missing effect, check that the dependency INIs are enabled once and
that the runtime DLL and compiler libraries come from the same release.
Use info logging and the backend's shader hash dump for a short reproduction.
Retain the provider version, failing effect, before and after images and
the matching shader reports. A matched group alone cannot establish
visual equivalence. See the [shader inventory](../tools/harness/shader-scope/README.md#shader-rule-inventory)
for correlating reports with INIs.
