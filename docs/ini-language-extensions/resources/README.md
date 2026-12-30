# Resources

## Topics

### Fork extensions

* [Sampler states](sampler-states.md) — declare `type = SamplerState` and bind a sampler to a slot such as `ps-s0`
* [Video textures](video-textures.md) — play a file into a texture with `type = Video`
* [Resource queries](resource-metadata.md#fork-extensions) — read game constants with `Uint` or `Float` and compare RGBA fingerprints with `FingerprintDistance`
* [Pixel shader resources](../shader-resources/README.md) — query the original game view and select API-specific shader hashes
* [Direct3D 12 skinning](#direct3d-12-skinning) — check UV metadata and associate position, weight and output overrides

### Upstream XXMI resources

* [Resource Options](resource-options.md) — color space override
* [Resource Metadata](resource-metadata.md) — resource identity and attributes such as size, stride, offset, region and spatial hashes
* [Resource Regions](resource-regions.md) — existing buffer regions and explicit regions for `copy` and `ref` operations
* [Slot Indexing](slot-indexing.md) — dynamic slot indices and slot ranges
* [Stream Output](stream-output.md) — binding `so0`–`so3`, the bind flags they need, and what D3D11 does not report back
* [Buffer Resizing](buffer-resizing.md) — buffer size override options, including vertex count and stride

## Direct3D 12 skinning

These UV queries and skin group settings require the fork’s D3D12 backend.

### UV checks during compute skinning

During a skinning `TextureOverride`, a mod can check the filter index of `vb1`, `vb1->size` and `vb1->stride` even when the game's compute shader only takes positions and weights. The DLL learns the UV stream from a submitted indexed draw that reads the skinned positions in `vb0` and texture coordinates in `vb1`. The UV view must cover one complete hashed upload with one record per vertex.

The first dispatch can see an unbound slot. Later dispatches with the same input mesh can use the observed metadata even if the output buffer rotates. Conflicting UV streams disable the lookup. Reloading the configuration clears learned associations.

The observed stream is available only to these queries. It does not bind a GPU buffer for `ref` or `copy`, or run UV override commands through `checktextureoverride`. An explicit mod binding takes precedence.

### Position overrides

Hash-based `TextureOverride` sections can identify a mesh through `dx12_skin_group` and `dx12_skin_role`. Give the related sections the same group name within the same INI namespace. Group names are case-insensitive and cannot contain a backslash. Section names can be arbitrary, including numbers.

```ini
[TextureOverride042]
hash = 12345678
dx12_skin_group = Body
dx12_skin_role = position

[TextureOverride007]
hash = 23456789
dx12_skin_group = Body
dx12_skin_role = blend
```

Use `position` for the position override and `blend` for the game's bone weights. The optional `output` role identifies the skinned output. When `output` and either `index` or `texcoord` are present, the runtime can also identify the mesh by its index buffer or texture coordinates on a subsequent draw. Use one hash for each role in a group.

Sections without these settings can be inferred from their commands. A non-indexed draw at vertex zero that binds a file-backed buffer to `vb0` identifies a position candidate. A single-instance draw is also supported. The draw can use a replacement `vb2` buffer or reuse the original weights when they cover the draw's vertices. An output override in the same INI namespace can declare its byte capacity with `override_vertex_count` and `override_byte_stride`. The capacity must cover the draw at the game's output stride, and the hash must match the original skinned output description. Separate INIs can declare the same namespace.

Overrides without commands can also identify the original skinned buffer by its Direct3D 11 stream-output description hash. Metadata such as `match_priority` can be present. The original index or UV buffer hash must match an applicable override. The DLL checks for a draw that uses both the scoped mesh's vertices and the replacement binding, including draws submitted by post commands. An active mesh remains eligible while its toggles change. The replacement can be bound through a resource reference or through `this` when the checked slot is the index or UV buffer. A UV slot expression is checked against the slot it resolves to. When the shader's command lists are known to omit checks for that slot, a single unconditional binding can also identify the mesh. A full index draw can rule out candidates with too few positions. Shared replacement directories and the amount of spare UV or output capacity can help resolve multiple matches. Use the explicit group and role settings for meshes that remain ambiguous.
