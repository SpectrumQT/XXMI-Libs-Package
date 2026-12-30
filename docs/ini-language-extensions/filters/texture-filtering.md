# Texture Filtering

The dHash examples below use [upstream XXMI syntax](README.md#compatibility) to select a texture in a pixel-shader resource slot (`ps-t`). The fork also accepts a [v1 RGBA fingerprint](fingerprints.md) and supports [D3D12 and Vulkan](#direct3d-12-and-vulkan).

This is useful when the same texture can appear in different `ps-t` slots, or when its CRC32 hash changes between mip levels or game resource quality tiers.

For the **[Filter]** section syntax and available properties, see the [Filter overview](README.md).

## Filter-Based Texture Slot Overriding

Bind a replacement resource to the matching pixel shader slots.

```ini
[CommandListExample]
ps-t[FilterTexture] = ref ResourceTexture
drawindexed = 1000, 0, 0

[FilterTexture]
match_format = BC7_UNORM
match_dhash = 8cb4796369a42c84

[ResourceTexture]
filename = Texture.dds
```

This searches the eligible `ps-t` slots declared by the currently bound pixel shader for textures matching `FilterTexture`, then binds `ResourceTexture` to the slot or slots with the best qualifying match. If `match_format` is specified, candidates with a different format are excluded before the dHash comparison.

> DHashes are included in texture names of extracted objects by **EFMI Tools** and **WWMI Tools** as `d=` and are sourced from `log.txt` of frame dumps made with **XXMI DLL v1.3.2+**.

> Filter-based slot matching currently supports pixel-shader resource slots (`ps-t`) only.

> Direct3D 11 can resolve the first request synchronously. For asynchronous requests, see [Direct3D 12 and Vulkan](#direct3d-12-and-vulkan).

For the underlying dHash comparison, Hamming-distance calculation, and confidence-to-distance conversion, see [Texture Filtering - Advanced](texture-filtering-advanced.md).

### Texture Similarity and Confidence

Use `match_confidence` to control how closely a candidate texture must resemble the Filter's reference texture:

```ini
[FilterTexture]
match_format = BC7_UNORM
match_dhash = 8cb4796369a42c84
match_confidence = 0.90
```

When omitted, `match_confidence` defaults to `0.75` (75%). Higher values require a closer visual match; lower values allow more variation.

- Increase the confidence when visually similar texture states are being confused with one another.
- Lower the confidence only when the intended texture is not being matched.

For example, wet and dry versions of a material may look similar. A stricter threshold can help prevent one state from being mistaken for the other. If a stricter value stops the intended texture from matching, check the reference dHash and format before lowering the threshold.

### Conditional Texture Switching

Use ordinary INI flow control to choose between replacement Resources while keeping the same Filter:

```ini
if $toggle_a == 1
    ps-t[FilterTexture] = ref ResourceTexture_A
else
    ps-t[FilterTexture] = ref ResourceTexture_B
endif
```

Both branches use `FilterTexture` to identify the target texture. The condition determines which replacement Resource is bound.

### Replacing Multiple Textures

A modded draw often needs several textures replaced, such as diffuse, normal, and light maps.

Assign a separate Filter to each replacement:

```ini
ps-t[FilterDiffuse] = ref ResourceDiffuse
ps-t[FilterNormalMap] = ref ResourceNormalMap
drawindexed = 1000, 0, 0

[ResourceDiffuse]
filename = Diffuse.dds

[FilterDiffuse]
match_format = BC7_UNORM
match_dhash = 8cb4796369a42c84

[ResourceNormalMap]
filename = NormalMap.dds

[FilterNormalMap]
match_format = BC5_UNORM
match_dhash = 56577a2d6a2759a8
```

Each Filter is matched against the [initial texture snapshot](#capturing-the-initial-texture-snapshot), rather than against a texture installed by an earlier Filter-based assignment. This gives all assignments a consistent baseline, even when multiple Filters target the same slot.

When multiple Filter assignments target the same slot, a later assignment can replace the current match if it finds an **equally good or better match**. This prevents a weaker match from overwriting a stronger one without unnecessarily rejecting equally similar replacements.

### Reusing a Filter for Consecutive Replacements

The same Filter can be reused across consecutive replacement assignments. This is useful when separate custom draw calls (for example, INI-toggleable parts) need different replacement textures while targeting the same original texture.

For example:

```ini
; Draw the first 1000 indices using ResourceDiffuseA.
ps-t[FilterDiffuse] = ref ResourceDiffuseA
drawindexed = 1000, 0, 0

; Draw the next 1000 indices using ResourceDiffuseB and the same Filter.
ps-t[FilterDiffuse] = ref ResourceDiffuseB
drawindexed = 1000, 1000, 0
```

Each assignment matches against the original texture stored in the [initial texture snapshot](#capturing-the-initial-texture-snapshot), rather than against a texture installed by a previous assignment.

To prevent weaker matches from overriding better ones, the implementation tracks the best match accepted for each slot during the current draw. A replacement is applied only when both conditions are met:

1. Its similarity ties the Filter's best match across all eligible slots for the current assignment.
2. Its similarity is equal to or greater than the best similarity previously accepted for that slot.

A subsequent assignment can therefore replace an earlier one with an equally good match, while a less similar match is still rejected.

### Capturing the Initial Texture Snapshot

The **initial texture snapshot** is the set of `ps-t` bindings saved at a particular point in time. "Initial" is relative to that capture point; it does not necessarily mean the textures originally bound by the game.

If no snapshot has been captured explicitly, the toolkit captures one automatically immediately before processing the first Filter-based assignment (`ps-t[FilterTexture] =`). Any texture changes made before that first assignment are therefore included in the automatic snapshot.

Use `run = SnapshotInitialTextures` to choose exactly when the snapshot is captured:

```ini
; Save the current texture bindings before changing any slots.
run = SnapshotInitialTextures

; Override a slot directly.
ps-t0 = ref ResourceFallback

; Filter matching still uses the snapshot captured above.
ps-t[FilterDiffuse] = ref ResourceDiffuse
ps-t[FilterNormalMap] = ref ResourceNormalMap
drawindexed = 1000, 0, 0
```

A snapshot can be captured only once for a given draw call. Further `SnapshotInitialTextures` calls during that draw call are ignored.

Some model importers and mod INI templates manage snapshot capture automatically. Check their command lists before adding an explicit snapshot:

- **EFMI** captures a snapshot immediately before calling `[CommandList\EFMIv1\Callback_Component_DrawCustom]` for each instance of an instanced draw.
- **WWMI Tools**' latest `mod.ini` template captures a snapshot in `[CommandListTriggerResourceOverrides]`.

### Restoring the Initial Texture Snapshot

Use `run = RestoreInitialTextures` to restore the `ps-t` bindings saved in the snapshot. This is useful when a game reuses texture bindings between draws, as in Wuthering Waves, or uses instanced draws, as in Arknights: Endfield, and you want replacements to affect only selected draws.

```ini
run = SnapshotInitialTextures

ps-t[FilterDiffuse] = ref ResourceDiffuse
ps-t[FilterNormalMap] = ref ResourceNormalMap

; Draw using the replacement textures.
drawindexed = 1000, 0, 0

run = RestoreInitialTextures

; Draw again using the snapshotted textures.
drawindexed = 1000, 1000, 0
```

A captured snapshot can be restored multiple times. Restoring it also resets the per-slot best-match tracking, allowing subsequent Filter assignments to be evaluated against the restored bindings.

Some model importers and mod INI templates perform restoration automatically. Check their cleanup flow before adding an explicit restore:

- **EFMI** restores the snapshot after calling `[CommandList\EFMIv1\Callback_Component_DrawCustom]` for each instance of an instanced draw.
- **WWMI Tools**' latest `mod.ini` template restores the snapshot in `[CommandListCleanupSharedResources]`.

## Direct3D 12 and Vulkan

The fork extends `[Filter]` sections, filter references, `@FilterFoo`, `SnapshotInitialTextures` and `RestoreInitialTextures` to Direct3D 12 and Vulkan games. A filter can match an uploaded, single-sample 2D game texture through its bound shader resource view. The GPU samples the view's format and visible mip range, including BC5 and sRGB BC7.

The first draw that requests a hash may still show the original texture. The runtime submits the hash calculation with the draw's work and reads the result after GPU completion. Until a value is available, `->HammingDistance` returns the unknown resource-property result (`-1`). Later draws can use the cached result. Each result belongs to the sampled mip, so an upload to another mip can finish while the hash is pending. A recorded request becomes pending when the runtime schedules GPU work. After filters are enabled by a configuration reload, the next tracked upload can initialize an existing texture for hashing.

In `[Rendering]`, `dhash_mip_size` controls the preferred mip size (default 256). With `dhash_allow_rehash = 1`, a later upload can refresh a cached hash. Vulkan requires a sampled color image on a compute-capable queue and a descriptor binding that is stable through submission. Storage images, render targets and update-after-bind descriptors are excluded. Uploads may fill a mip in several regions. A texture-to-texture copy carries the known initialized coverage of its source. Discarding a Vulkan mip clears that coverage and invalidates its cached hash. An upload followed by a draw in the same Vulkan submission can supply the new hash. Overlapping writes to the same mip on different queues clear its known coverage when GPU completion has not established their order. A fresh upload after completion can initialize the mip again. With `vkQueueSubmit2`, a submission with a signal that does not include `ALL_COMMANDS` keeps its original signal scope and supplies no new hash.

### Direct3D 12

The runtime schedules the hash on the Direct queue that executed the draw. If the scene and presentation use different queues, the runtime checks their fence dependencies before switching. An unresolved wait can defer hashing until a later draw.

The runtime restricts sampling to the SRV's visible mip range and rounds a fractional minimum LOD up to the next whole mip. When the preferred size is unavailable, it uses the finest fully initialized mip in that range. Changing `dhash_mip_size` selects a separate cache entry.

For a single-slice reserved texture without render target or unordered access flags, a mip must be fully mapped and initialized before sampling. Remapping a tile discards the previous upload coverage for that tile. Packed mips share a tile range and lose coverage together. A `CopyTiles` write invalidates the affected mips. After `CopyTileMappings`, the runtime excludes the shared tiles on both resources until they are remapped. An aliasing barrier clears upload coverage for any reserved texture named in the barrier.

Textures created with render target or unordered access flags can match after a complete upload, a copy with known coverage or a full clear. A transition to a writable output state invalidates the affected mips. A partial clear, a discard or a draw alone cannot establish full coverage. The runtime leaves one full frame after output writes before hashing, so continuously rewritten targets remain ineligible. Depth, multisampled, reserved and simultaneous-access output textures are excluded.

For copies from non-output 2D arrays, the tracker keeps initialized regions separately for each slice and mip. Copying a complete region into an ordinary 2D texture can supply a hash. Partial uploads on different slices cannot complete one another. The array itself remains ineligible for matching.

A later write in the same submission cancels a read if it can change the selected mip or its contents. Legacy refreshes that select by upload time also reject later writes in the visible range. An unfinished split barrier defers the read. An aliasing barrier after a draw cancels outstanding requests for placed textures unless both resources in the barrier are known to share a different heap. Global and enhanced barriers retain the conservative behavior.

Frame analysis includes `dhash=...` on texture binding lines in `log.txt`, even without `dump_tex`. The log can remain open for up to five presentations while readbacks complete. See [missing results](fingerprints.md#missing-results) for the status fields.

The snapshot uses the pixel shader's declared slots when binding metadata is available. Otherwise it checks the entire `ps-t` range.
