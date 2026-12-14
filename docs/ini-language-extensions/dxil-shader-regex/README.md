# DXIL Shader Regex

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
* Writable UAV execution is not enabled. `dcl_uav_raw uN` patches and rewrites of shaders that already declare a UAV are rejected, including UAVs outside register space 0. The assembled result is reflected again, so a replacement cannot inject a UAV by editing DXIL metadata directly. Shaders using directly indexed descriptor heaps, and shaders whose resources cannot be reflected, are also left unmodified.
* DXIL groups may not contain `SpirvPattern` sections. A group with legacy `Pattern` sections must use the D3D11 `dcl_resource_texture1d (...) tN` or `dcl_resource_texture2d (...) tN` declaration syntax.

The shader is used unmodified if it does not match, or if the bundled `dxcompiler.dll` / `dxil.dll` rejects the patched disassembly. Patterns target the DXC version shipped with the runtime. Added resources require the original shader to have a resource metadata list.

## Disk cache

With the default `dx12_cache_patched_shaders = 1` in `[Rendering]`, the runtime stores DXIL patches and match results in `cache_directory/Shaders/v2/Patched/DX12` with a separate file for each shader, stage and patch configuration. It skips shaders with no candidate groups and failed patches. Writes run in the background and may be skipped if the queue fills or the process exits.

On a later run the runtime checks the original shader, candidate groups in order, IniParams register, patch compatibility, DXC and validator binaries, and file checksum. It validates patched bytecode and reconstructs bindings from current declarations and reflection. An invalid entry causes a fresh patch. If D3D12 rejects a pipeline using a cached patch, the runtime reapplies the patch once. Identical bytecode keeps the cache entry. Otherwise the runtime discards the entry and retries the pipeline with the fresh result.

Set `dx12_cache_patched_shaders = 0` to disable disk reads and writes for DXIL patches. This leaves in-memory reuse and the separate `cache_shaders` setting for CustomShader compilation unchanged.

With `dx12_dump_hashes = 1` in `[Hunting]`, the `Shader totals` line in `dx12_report.txt` records cumulative shader hashing, reflection, DXIL processing, disk hits and mod pipeline creation. DXIL processing includes cache lookup, validation, patching on misses and preparation for writing. Background writes report successful and failed attempts separately, with their combined time.

## Legacy declaration matches

The declaration list includes space-zero samplers and their modes from DXBC
declarations or DXIL metadata. For DXBC pixel shaders, `ps->srv_sampled(i)`
uses the first access to each texture in instruction order. Indirect texture
selection disables automatic slot matching when the register cannot be determined.

Direct3D 12 and Vulkan link declaration matches and unconditional stage callbacks in the same section order. On Direct3D 12 this order also includes successful DXIL patch groups. A classifier can set a variable before a later section runs `CheckTextureOverride = ib`. A `post` command can clear it after the draw. The order includes the section namespace.

For a legacy group without replacements or inserted declarations, the runtime tests every pattern against a Direct3D 11 style declaration list. Explicit `dx12_match_*` conditions take precedence on Direct3D 12. Instruction sequences and exact temporary register counts cannot be recovered from this list.

Direct3D 12 reads vertex and pixel declarations from DXBC tokens or DXIL reflection and direct handle uses. Constant buffer access analysis supports DXIL `createHandle` and `cbufferLoadLegacy` with direct register selection. It uses the highest constant vector read for immediate indexing and the declared range for dynamic indexing. If access analysis fails, the runtime skips the DXIL declaration match. The runtime analyzes a stage at shader registration when a classifier, cutout mask or a command using `cb_type`, `cb_size` or `srv_sampled` needs it. After adding the first such rule for a stage, restart the game if earlier shader creations lack this information.

## Legacy cutout masks

Direct3D 12 and Vulkan recognize the same [cutout mask](../spirv-shader-regex/README.md#d3d11-patches-of-mods-on-vulkan) operation. The legacy patch checks an IniParams value, reads a channel of a Texture2D at the fractional UV and discards pixels below a threshold. The Direct3D 12 conversion requires a matching DXIL pixel shader with a separate UV input, the configured IniParams register and an unused mask register in space 0. A missing mask or a different IniParams value leaves the pixels unchanged.

## Legacy material atlases

The DX12 runtime can recognize a legacy pixel shader patch that samples a packed mip atlas for four material textures. It reads the texture registers, typed buffer gates, mip layout, coverage mask and lighting constants from the original `Pattern`, `Pattern.Replace` and `InsertDeclarations` sections. It applies the converted patch to matching native DXIL pixel shaders. The conversion also supports the associated UV overlay, packed coverage flags and texture-array blend when their instruction patterns match.

This conversion covers the material atlas operations above. Other legacy replacements, including additional fade and discard instructions, need a DXIL patch for those effects.

Use `dx12_dump_hashes = 1` in `[Hunting]` to list D3D12 shader hashes and declarations in `dx12_shaders.csv`. `dx12_match_*` keys can identify a shader before a `DxilPattern` is applied.
