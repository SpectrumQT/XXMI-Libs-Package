# RGBA texture fingerprints

> [!NOTE]
> **[Fork extension](../README.md#fork-extensions)** — RGBA matching requires the fork on D3D11, D3D12 and Vulkan. For upstream compatibility, use [dHash filtering](texture-filtering.md).

Use a v1 fingerprint when textures with the same layout differ in color, alpha, normal components or packed material channels. A match identifies a sampled view. Two textures can have the same 16 region averages, even at distance zero. Restrict the operation to a known draw or material and use `match_format` when available.

## Capture and use

1. In the package `d3dx.ini`, set `analyse_fingerprints = 1` under `[Rendering]` and enable `hunting = 1` under `[Hunting]` before loading the textures. The capture option defaults to off.
2. Capture the original draw with `analyse_frame` (F8 in the package configuration). Disable replacements that skip the original draw. Wait for the capture to finish. Direct3D 12 can finish the log over several presentations.
3. Find the texture binding in `FrameAnalysis/FrameAnalysis-*/log.txt`. Copy the entire `v1:` token after `fingerprint=`. Use the SRV format (`fp_format` on Direct3D 11, `format` on Direct3D 12 and Vulkan). Values are numeric DXGI format codes. `fp_mip` is the absolute, zero-based mip index in decimal. Preserve the existing `dhash=` token separately where available.
4. Put the assignment inside the command list for the intended draw, between the snapshot and the draw that consumes the replacement. Reuse the importer's existing snapshot and restoration when provided. F10 reloads the filter settings with the default configuration. When enabling tracking for the first time, reload the game texture if its upload was missed.

This complete filter uses the BC5 view in the GPU test fixtures. Its second mip has red values that decrease across each row and a constant green channel. Supply a replacement DDS. In the same draw override, call `CommandListBindNormal` before the replacement draw and `CommandListRestoreNormal` immediately afterward to restore the original texture bindings.

```ini
[FilterNormal]
match_format = BC5_UNORM
match_fingerprint = v1:ff4000ffdf4000ff204000ff004000ffff4000ffdf4000ff204000ff004000ffff4000ffdf4000ff204000ff004000ffff4000ffdf4000ff204000ff004000ff
match_distance = 64

[ResourceNormal]
filename = Normal.dds

[CommandListBindNormal]
run = SnapshotInitialTextures
ps-t[FilterNormal] = ref ResourceNormal

[CommandListRestoreNormal]
run = RestoreInitialTextures
```

With the direct binding still in place, `ps-t0->FingerprintDistance(FilterNormal)` measures that view against the reference. A nonnegative result is the raw distance. A negative result cannot authorize a match. This expression does not evaluate competing slots. `HammingDistance` still measures dHash. Using the wrong reference type returns unknown (`-1`).

Filter references, metadata copies, namespaces and resetting a proxy with `null` follow the [ordinary filter operations](filter-operations.md). `@FilterNormal` identifies the resolved filter, independent of its contents. `match_confidence` and `->Confidence` belong to the legacy scale. A section mixing v1 keys with `match_dhash` or `match_confidence`, an orphan `match_distance`, invalid data or an unsupported version produces a configuration warning and cannot match.

## Missing results

Direct3D 12 and Vulkan log the active capture and tracking settings in the header. With `analyse_fingerprints=0`, the capture omits v1. Enabling tracking after an upload cannot recover that upload's history. Reload the texture or restart the game with tracking enabled.

On Direct3D 12, read `dhash_status` and `fp_status` independently when the corresponding value is missing.

| Status | Meaning |
| --- | --- |
| `untracked_resource`, `no_initialized_mip` | The tracker has no record for the resource or no fully initialized visible mip. Neither result identifies the upload path. |
| `unsupported_view`, `unsupported_format` | The view or sampling format is ineligible. |
| `write_after_draw`, `alias_barrier`, `enhanced_barrier` | A subsequent write or barrier prevented a reliable read of the draw's texture. |
| `output_write`, `output_state`, `unknown_state` | The resource was recently written as an output or its state prevents a safe read. |
| `queue_unavailable`, `not_submitted`, `timeout` | The queue could not schedule the read, the request did not reach submission, or the read was still pending when the log closed. |
| `resource_changed`, `mip_invalidated` | The tracked resource or mip changed before the result could be used. |

With v1 capture enabled, count distinct 2D views within one log by grouping `fp_resource`, `format` and `fp_view`. The four comma-separated view values are the first mip, mip count, rounded-up minimum LOD and component mapping. Count binding lines separately to measure repeated uses. The resource serial is local to the run.

## Floating-point views

Frame analysis can capture linearly filterable FLOAT views without a filter section. A v1 filter must specify the exact FLOAT view format, including for `->FingerprintDistance`. Omitted or mismatched formats return `-1` for that query. An unqualified v1 filter ignores FLOAT views even when another filter has a pending or cached result for them.

This example matches the half-float test texture. For a BC6H unsigned view, use `match_format = BC6H_UF16` with its own captured fingerprint.

```ini
[FilterMaterial]
match_format = R16G16B16A16_FLOAT
match_fingerprint = v1:ff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ffff0080ff
```

Quantization clamps each channel **after** averaging a cell. Eight zero samples and eight samples of 2 produce 255. Means of 1.5 and 4 also produce 255. Differences beyond the clamp range can disappear, so check nearby materials before choosing a threshold.

## Acceptance

- Apply `match_format` to the initial pixel-shader views. With no format specified, only UNORM views are eligible. Use the lowest distance among available candidates. A pending v1 calculation for an eligible view prevents acceptance, even for a zero-distance leader.
- `match_distance` is an inclusive decimal integer from 0 through 16320. The default is 64, equivalent to one quantization step per byte on average. If every channel spans at most two steps across the reference cells, the default is zero. An explicit value overrides either default.
- Require `2 * best < second` when another distinct sample exists. Two slots sampling the same resource, mip, format and channel mapping can both be replaced. Distinct samples tied for first reject the match, including two exact matches. With a single eligible sample only the absolute limit applies.
- Within one metric, a closer or equal match can replace an earlier binding. Accepted v1 matches have priority over dHash in either order. Rejection leaves the current binding intact. There is no automatic retry with dHash. An independently declared legacy assignment still runs. Restore resets the accepted distances.
- For tuning, capture the intended texture at different streaming levels and record the largest same-texture distance `P`. Measure the nearest competing texture from similar materials or states, distance `N`. When `2 * P < N`, try `match_distance = P` and validate on other scenes including scenes without the target. Otherwise narrow the draw or format scope or use separate references. Extremely small or uniform textures may require independent identifying information.

## v1 format for tools

1. Read a fully initialized mip visible to the bound single-sample 2D view. `[Rendering] dhash_mip_size` defaults to 256. For a positive preference, scan from coarsest to finest, skipping levels whose shorter side is smaller than the preference except for the first visible level. If no such level is initialized, use the finest available visible level. Zero selects the finest available level. The sample grid is independent of texture dimensions and aspect ratio.
2. Use the hardware sample values of the UNORM or FLOAT view, with sRGB decoding on RGB for sRGB views, the view's channel mapping and the API's missing-channel defaults. BC4 and BC5 retain their sampled components. Do not reconstruct normals, premultiply alpha, convert to luminance or apply a second transfer function. SNORM and integer views have no v1 conversion.
3. For integers `x,y` from 0 to 15 sample at `((x+0.5)/16, (y+0.5)/16)` with clamp addressing, bilinear filtering and the selected level only. Start at the upper left. In each 4 by 4 block of samples, average the 16 values independently for each channel. Quantize by `floor(clamp(mean, 0, 1) * 255 + 0.5)`. Filtering precision and compression can move values across rounding boundaries.
4. Store the 16 cells in row-major order, four bytes per cell in RGBA order. The shader packs R in the low byte and A in the high byte of each little-endian word. Format the 64 bytes as `v1:` followed by 128 uninterrupted hexadecimal digits. Writers emit lowercase. The parser accepts either case for digits. Distances sum the 64 absolute byte differences with equal channel weights.

Read the log as whitespace-delimited fields. Ignore unknown keys, preserve leading zeros and retain the format and mip for diagnostics. An existing tool's `d=` filename field still refers to dHash. A dHash cannot be converted to v1 without the texture. The [reference shader](../../../DirectX11/Fingerprint.hlsl) and [evaluation harness](../../../tools/harness/fingerprint/README.md) provide examples.

## Runtime limits

Direct3D 11 batches the uncached views of one slot evaluation on the immediate context. It saves compute state once and uses one blocking readback to resolve the first draw. The cache follows the texture lifetime. On resources with a minimum LOD clamp, only mip levels at or above that minimum are eligible. Render target, depth and unordered access bindings are excluded for v1 on this backend.

A later upload to the selected mip refreshes v1 independently of `dhash_allow_rehash`. An upload covering the entire mip initializes it, including when the destination box is explicit. A partial update preserves initialization only if the mip was already complete. Direct3D 11 applies deferred uploads and copies to the tracked state each time the command list executes. A query on a deferred context cannot resolve a texture written earlier in the same recording or one with a resource LOD clamp.

Direct3D 12 and Vulkan submit asynchronously. The first draw may use the original texture. No matching command waits for a pending result. Continuously rewritten textures may never yield a usable result. The trackers use observed uploads, copies, resource lifetimes and the selected mip generation. A later conflicting write or an unsupported submission can leave a capture blank. Direct3D 12 observes the view's minimum LOD and tracked output state. Vulkan requires a stable sampled image descriptor, a readable layout and a compute-capable queue. Vulkan logs the original draw's pixel-shader texture bindings. See the [backend limits](texture-filtering.md#direct3d-12-and-vulkan) for coverage, queue and barrier requirements.

No fingerprint is stored on disk by the runtime outside explicit capture. The sample is independent of the filter reference, so changing a threshold or reference does not require a new GPU read of unchanged content.
