# Automatic LOD recovery

Set `auto_lod = 1` under `[Rendering]` in d3dx.ini and reload with F10. The default is 0. Regular overrides and existing skin inference have priority. The engine fills a missing Blend match in a supported draw or skin dispatch. It leaves game LOD selection and INI files unchanged.

## Pixel texture slots on D3D11, D3D12 and Vulkan

An indexed mesh can keep its index hash while its pixel shader moves a texture to another slot. With `auto_lod = 1`, the command compiler links file-backed replacements assigned to `this` to fixed pixel texture writes that use the same file or a resource initialized by a single unambiguous copy of it. This also covers a texture modified through a UAV after initialization.

The mesh override must check the game's pixel textures before binding the replacement. For each execution of its pre commands, a successful texture hash override identifies the physical slot. Nested command lists share that observation. A missing or ambiguous match keeps the written slot unchanged. No camera transition or saved shader profile is required.

The mapping applies only to the identified writes. Reads, dynamic slots, post commands and explicit material mappings retain their existing behavior. Set `auto_lod = 0` on the index override to disable this behavior for that mesh. In a command capture, compare the slot recorded for `this` with the slot recorded for the later pixel texture write.

## Separate skinning and indexed draws on D3D11 and D3D12

When the game skins vertices before drawing them, the engine can identify a replacement from the input positions and weights. A candidate needs distinct matching pairs for at least 1% of the input vertices, with a minimum of 32 pairs. Each pair uses the first 12 bytes of the position and all 32 bytes of the weights and bone indices. Multiple qualifying meshes prevent selection.

With both inputs in the snapshot cache, the engine can prepare a separate skinned buffer before the first indexed draw of a new LOD. The draw must use the matching output, UV layout and index range in the same frame. The primary range must start at zero. An optional second range must follow it and end at the end of the index buffer. An explicit UV or index override prevents this substitution. Missing snapshots can delay recovery while a nonblocking readback completes.

* D3D11 supports immediate-context point-list draws with one non-rasterized stream output. Inputs must start at offset zero and use immutable storage or default storage with unchanged initial data. Writes and writable bindings invalidate the affected default buffer. A later write to the output cancels the replacement. The indexed draw checks the required vertex streams before the index buffer and runs the UV override before the index commands.
* On D3D11, a two-stream skin draw can bind positions to vb0 and weights to vb1. The indexed draw must read the skinned output in vb0 and a separate UV stream in vb1. The mod needs a static position override, a Blend override that skips the original, binds a 32-byte weight buffer and issues a fixed draw at vertex zero, and a matching output size override.
* The replacement UV stream uses the stride declared by the mod. If the indexed draw leaves vb2 unused and the original UV layout ends with four 16-bit unsigned bone indices followed by four 32-bit floating-point weights, the engine can read that pair from the replacement Blend buffer through vb2. Any other input extending beyond the replacement UV stride keeps the original draw.
* If that indexed draw also reads vb2, the engine looks up the exact buffer bound there. It must be an unchanged skin output from the preceding frame with the same replacement mesh, source positions, weights, UV data and primary index range. The engine binds the two replacement poses together for passes such as anti-aliasing and outlines. A missing or overwritten previous pose leaves the entire draw on the original streams. This can happen on the first frame after a change of LOD.
* D3D12 can use a producer recorded earlier in the same command list. For a producer submitted separately, the consumer records both draws and selects one at submission based on queue ordering and intervening writes. Resetting a list discards its unsubmitted UV observations. If the shader does not read the UV stream, the draw keeps the original output.

## Shared skin command lists on D3D12

The loader indexes replacement positions, weights, UVs, index bounds and output sizes in each INI namespace. It compares the commands of multiple Blend overrides after expanding supported calls. Inline and separately named lists can share a decision if the resources, binding options, command order, guards, constant variable writes and draw arguments agree. The supported list skips the original, binds weights to vb2 and issues one fixed-size skin draw with replacement positions in vb0 in the `DRAW_TYPE == 1` branch. Different actions, dynamic draw arguments, incomplete files and incompatible palettes prevent recovery.

A submitted skin producer and indexed consumer establish the UV and index evidence. The first eligible dispatch resolves the command and caches its decision. A draw must still match the observed resources and range. A new configuration rebuilds the links. Existing `dx12_skin_group` and `dx12_skin_role` entries retain their meaning.

## Direct indexed draws on D3D11, D3D12 and Vulkan

Use a group when the game binds position, UV and weights as three separate per-vertex streams. The mod must already check the weight slot. Supply one original weight buffer as a reference. Both files contain four float32 weights followed by four uint32 bone indices per vertex. Only changes to supported influences are accepted. The engine checks the reference against the original bound data before enabling a replacement.

The example uses illustrative hashes. Replace the position, UV and index hashes with the observed values for the same draw and set the Blend hash to the normal override key.

```ini
[TextureOverridePosition]
hash = 10000001
lod_group = Body
lod_level = 1
lod_role = position

[TextureOverrideUV]
hash = 10000002
lod_group = Body
lod_level = 1
lod_role = texcoord

[TextureOverrideIndices]
hash = 10000003
lod_group = Body
lod_level = 1
lod_role = index
match_index_count = 600

[TextureOverrideWeights]
hash = 10000004
lod_group = Body
lod_level = 1
lod_role = blend
lod_reference = ResourceOriginal
vb2 = ResourceReplacement

[ResourceOriginal]
type = Buffer
stride = 32
filename = original.buf

[ResourceReplacement]
type = Buffer
stride = 32
filename = replacement.buf
```

Group names are local to the INI namespace. Use the same `lod_level` on every member or omit it throughout a single-level group. Set `auto_lod = 0` on an override to exclude it from recovery. The global switch takes precedence. Use empty position, UV and index anchors and one static Blend binding. The first matching submission supplies evidence for subsequent draws.

Position and UV default to slots 0 and 1. The Blend destination determines the weight slot. For example, to use slots 3, 4 and 5, set `lod_slot = 3` on the position anchor and `lod_slot = 4` on the UV anchor, bind `vb5 = ResourceReplacement` and check `checktextureoverride = vb5` in the draw path. Slots must be distinct, supported by the backend and in the range 0 through 31. Per-instance streams are ineligible.

* `lod_bone_map` names an R16_UINT or R32_UINT buffer mapping each replacement bone index to an original palette index. Repeated outputs are allowed. The loader validates every active influence against the reference and generates a separate translated buffer.
* To derive a one-to-one map at load time, specify `lod_source_poses` and `lod_target_poses` together and omit `lod_bone_map`. Each lists three space-separated Buffer resources with stride 48. Supply one row-major float32 3-by-4 skinning transform per bone, in replacement palette order for the source and original order for the target. Each pair must use the same coordinate system, bind pose and sample time. The first two poses establish unique exact matches. A third distinct pose must confirm each weighted match. A missing, stationary, divergent or ambiguous influence blocks recovery.
* `lod_source_parts` and `lod_target_parts` are space-separated lists of up to 64 index resources each. Use both on the Blend section. Their concatenated indices must agree in order, width and extent. Each target needs a distinct full-range index anchor. Recovery requires a complete set of target draws from the previous frame. Changes to the set can take a frame to invalidate evidence.
* One index anchor can track up to eight smaller levels with distinct index counts. A trip starts at the anchor and ends on returning to it. Visiting the same level on the way out and back counts once. Each level needs two trips. For unchanged vertex streams, the worker checks index bounds, triangle membership and winding before approving the level. Missing triangle data, an ambiguous range or overlapping observations prevent automatic recovery. Validated levels are stored together under `cache_directory/Shaders/v2/Observations/LOD`. Reuse requires the anchor, matching resource signatures, shaders and index contents.
* A smaller triangle list may also use fewer vertices in a different order. The worker requires a unique exact match for each referenced position, UV and weight tuple, and checks that every target triangle appears in the source with the same winding. It reorders the validated replacement weights and preserves original weights for unused target vertices. Duplicate referenced vertices, changed bone indices or missing bytes can prevent recovery. On a cache hit the worker still checks the current geometry and rebuilds the replacement from the current mod.
* After more than 600 frames without an eligible observation, compact tracking resumes from the next matching anchor. Conflicting observations, including overlapping draws, still block recovery for that shader pair until reload.

No automatic conversion is attempted for changed vertex layouts, arbitrary skeletons, indirect draw arguments or unreadable streams. A failed check leaves the ordinary override path in control. The engine uses up to 512 observations per recorded list, 1024 direct history slots and 4096 cached skin decisions per configuration.

The compact path uses immutable D3D11 creation data, readable D3D12 uploads and complete readbacks, or mapped Vulkan regions. It does not wait for GPU work. The snapshot cache accepts up to 2048 blocks, 4 MiB per block, 8 MiB per frame and 32 MiB total. It evicts the least recently used blocks that are neither being copied nor held by a consumer. Content snapshots can survive enabled reloads. Plans and observations expire on reload. Enabling the feature after the initial upload or losing a snapshot to eviction can require the game to recreate the streams. The worker queue holds eight jobs. A configuration can track up to 64 shader pairs and reserve 32 MiB of compact output.

If snapshots, queue space or output capacity are unavailable, subsequent observations retry validation at increasing intervals of up to 64 frames. A completed geometry check that rejects the mesh does not trigger retries.

## Component streams on D3D11, D3D12 and Vulkan

For supported indexed components with alternate vertex bindings, the engine compares original positions and UVs and stores the verified target geometry with the index mapping. The first match requires seeing the source geometry. A later run on the same graphics API can reuse that mapping even if the allocator places the streams in separate buffers.

The engine retains references to D3D snapshots or takes ownership of the Vulkan copy on the first source draw. A saved target match can skip source indexing when the owner fingerprint agrees. An unknown target or a new competing source triggers indexing of compatible pending sources on the next target lookup. If queuing another source would exceed one million pending vertices on that API, the engine indexes the pending batch first. If the index itself exceeds one million points, automatic component matching stops on that API until reload.

Each thread keeps 64 recent component results. Repeated observations with the same configuration generation, backend and source revision can reuse a result without taking the program mutex. Observing another source on that backend invalidates previous misses and triggers reconsideration of saved matches. Component and indexed mesh lookups each use a separate 4096-slot cache for misses. Replacing a miss leaves confirmed matches and conflicts intact.

Each distinct rounded position and eight-byte UV pair counts once. A source that shares at least 32 points and 5% of the target counts as a contender. Two contenders block automatic replacement. Only points unique to one compatible source contribute to the coverage thresholds below. For 12-byte blend streams the engine counts matching nonzero eight-byte prefixes as supporting evidence. Bone indices can differ across levels.

| Decision | Minimum exclusive points | Coverage of target points | Coverage when at least half the exclusive points have matching weight prefixes |
| --- | ---: | ---: | ---: |
| Apply in memory | 32 | 25% | 10% |
| Save for later runs | 32 | 50% | 25% |

The engine can restore a saved mapping before the owner appears. It removes the record if the observed source fingerprint changes, another source contests the target, or the mapping loses enough exclusive points to fall below the persistence threshold. The asynchronous writer replaces the affected record with an empty slot and preserves unrelated records. Misses and conflicts stay in memory. A changed source with the same index identity within a session blocks further inference from that source until reload.

The split path requires a complete 16-bit triangle list with no base vertex. Slots 0, 1 and 2 must carry per-vertex positions (16 bytes), UVs (12 or 8 bytes) and blend data (12 or 4 bytes). The engine rounds the highest referenced vertex plus one up to a multiple of four. It combines the three streams in slot order and reuses the result while the index and stream contents and layout stay the same.

D3D11 uses immutable buffers with zero binding offsets. D3D12 uses complete, tracked uploads matching the bound views. Both require retained CPU snapshots. Vulkan verifies mapped regions and also supports contiguous allocations. Missing data, conflicting candidates and explicit target overrides leave the original command path intact.

## Diagnostics

`transition_verified` identifies an approved smaller index stream. `checking_indices` and `incompatible_indices` indicate a pending or failed triangle check. `compact_cache_candidate` means a previous compact transition matched. `compact_verified` means its replacement is ready. `missing_streams`, `budget_exceeded` and `incompatible_vertices` distinguish unavailable data, exhausted capacity and failed geometry checks.

On a session advertising `lod_diagnostics`, begin a recording with `xxmi_begin_diagnostics` and mode `lod`. Reproduce the transition, then use `xxmi_list_diagnostic_events` and `xxmi_end_diagnostics`. Compare the generation, shader, index, position or output, UV and Blend hashes. `blend_selected` indicates a skin candidate. `skin_submitted` and `blend_submitted` report CPU submission. Verify the final image and original draw outcome separately. The [desktop channel](desktop-channel.md) defines retention and paging.

### Offline inspection

Run the following commands from the repository root. Supply at least one INI, diagnostic page or mapping cache.

```powershell
python tools/harness/cpu/lod_report.py mod.ini disabled.ini --events page1.json --events page2.json
python tools/harness/cpu/lod_report.py --mappings "C:\path\to\ShaderCache\Shaders\v2\Observations\LOD"
```

The tool reads each named INI independently. It reports declared groups, local file sizes, vertex counts, full index bounds and short inputs on literal shared skin draws. It does not execute commands, follow includes, select toggle branches or activate mods. A null count means the static value is unknown. The DLL rechecks compatibility at activation.

For observed decisions, save the JSON payload of each `xxmi_list_diagnostic_events` reply. The report groups actual reasons by recording, generation, shader and resource hashes and counts overlapping event sequences once. Use the first page through the final page for a complete retained history. The report cannot recover overwritten events.

`--mappings` reads one LOD file or the files directly inside the given directory. It checks the header, CRC32C, index ranges and layout for each file independently. Schema 3 describes direct mappings. A null `target_streams` indicates shared vertex streams. Component mappings support equal index counts. Schema 5 includes both geometry fingerprints, stream layouts, point counts and matching evidence. The report can read legacy schema 4 records. The runtime ignores those records and needs a fresh source observation before learning a new mapping. These records describe original game meshes. The current mod still needs independent validation.
