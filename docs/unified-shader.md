# DX11 shader compatibility on D3D12 and Vulkan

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

### Limits

* The compiler supports a subset of D3D11 patch semantics. Bytecode
  replacement, arbitrary PCRE matches over compiler-specific instruction
  order and arbitrary register lifetimes cannot be translated in general.
  The D3D12 DXBC path has separate, narrower support.
* Ambiguous sites or unsupported instructions can leave a shader or an
  individual effect unchanged. A working texture override does not imply
  every mask, shadow, outline, brightness mode or extra pass is present.
* Full FXBuffer synchronization, custom render-pass insertion, access to
  arbitrary game render targets and depth buffers, and advanced compute
  simulations such as LiquidGravityProbe remain outside this scope.
* Explicit [Material and TextureLayout commands](ini-language-extensions/materials/README.md)
  remain available to mod authors. Existing DX11 mods need no conversion
  to these commands. The old provider fingerprint, virtual sections,
  automatic helper rewrite and ownership rules have been removed.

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
visual equivalence. See the [shader inventory](../tools/harness/shader-scope/README.md#shader-replacement-inventory)
for correlating reports with INIs.
