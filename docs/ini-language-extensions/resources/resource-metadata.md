# Resource Metadata

Both DLLs support two metadata operators. See [fork extensions](#fork-extensions) for constant buffer reads and RGBA matching.

- `@` returns a numeric identity for the underlying D3D11 resource.
- `->` retrieves resource attributes such as size and stride.

## Resource Identity (`@`)

Returns a numeric (floating point) identity value for the underlying D3D11 resource.
* Can be used with any `ResourceCopyTarget` entity, such as `@ResourceCustom` or `@vs-t0`.
* Returns `0` if no underlying D3D11 resource is available.

```ini
$resource_id_custom = @ResourceFoo
$resource_id_d3d11 = @vs-t0
```

The identity value is derived from the **C++ pointer** to the underlying D3D11 resource. It has **nothing** to do with the resource data itself, so it is not a replacement for data hashes.

> It's essentially a 30-bit hash of 48-bit virtual memory address (standard x86-64 processors typically don't use upper 16 bits). This allows the value to fit into INI variables, which use IEEE-754 floats, where upper 7 bits become the exponent, and lower 23 bits become the mantissa.

### Non-null Resource Check

Resource identity provides an efficient way to check for non-null resource:

```ini
if @ResourceFoo
    ; Do something
endif
```

> It's a lightweight alternative to `ResourceFoo !== null`, which is significantly more expensive.

## Resource Attributes (`->`)

Resource attributes can be accessed using the `->` syntax.

### `BindFlags`

Returns [D3D11_BIND_FLAGs](../expressions/literals.md#d3d11_bind_flags-enum-literals) of a resource.

```ini
$bind_flags = ResourceFoo->BindFlags
```

### `Offset`

Returns the byte offset of the currently configured buffer region.

For constant buffers, index buffers, and vertex buffers, the offset is derived from the corresponding D3D11 region parameter:

* Constant buffers — `FirstConstant`
* Index buffers — `FirstIndex`
* Vertex buffers — `FirstVertex`

```ini
$offset = vs-cb0->Offset
$offset = ib0->Offset
$offset = vb0->Offset
```

### `Size`

Returns the resource size in bytes.

```ini
$size = ResourceFoo->Size
```

### `Stride`

Returns the resource stride in bytes.

```ini
$stride = ResourceFoo->Stride
```

### `Format`

Returns [DXGI_FORMAT](../expressions/literals.md#dxgi_format-enum-literals) of resource (integer enum value).

```ini
$format = ResourceFoo->Format
```

### `Array`

Returns the array dimension of **texture** resource.

```ini
$array = ResourceTexture->Array
```

### `Mips`

Returns mipmap level count of **texture** resource.

```ini
$mips = ResourceTexture->Mips
```

### `Width`

Returns width of **texture** resource (in [texels](https://en.wikipedia.org/wiki/Texel_(graphics))).

```ini
$width = ResourceTexture->Width
```

### `Height`

Returns height of **texture** resource (in [texels](https://en.wikipedia.org/wiki/Texel_(graphics))).

```ini
$height = ResourceTexture->Height
```

### `SourceStride`

Returns the stride of the source resource used to populate the target **custom** resource.

```ini
[ResourceBar]
type = Buffer
stride = 42
filename = Bar.buf

[PoolFoo]
pool_size = 2
type = Buffer
format = R32_FLOAT

PoolFoo[0] = copy ResourceBar

$bar_stride = PoolFoo[0]->SourceStride ; 42
$foo_stride = PoolFoo[0]->Stride       ; 4
```

Pipeline slots, such as `vb0`, are not supported by `SourceStride`.

### `HashRegion($byte_offset, $byte_size)`

Returns a hash of the buffer contents in the specified region.

* `$byte_offset` — byte offset of the region, relative to the currently configured [buffer region](resource-regions.md) of the target.
* `$byte_size` — size of the region in bytes. A region past the end of the buffer is truncated.

```ini
$object_id = vs-cb1->HashRegion(0, 64) ; Hash of the first 64 bytes visible to the shader.
```

The value is a CRC32C of the data encoded as a 30-bit float, so it fits an INI variable and can be compared or used as a [FIFO pool](../pools/indexing.md#fifo-indexing) key. It is derived from the data itself, unlike the [resource identity](#resource-identity-), so equal data in different buffers produces the same hash.

Hashing requires a CPU-side copy of the buffer contents, so the buffer type has to be listed in `cache_resource_data` in the `[Rendering]` section. Hashing a buffer of a type that is not cached returns an [error value](#error-values).

```ini
[Rendering]
cache_resource_data = constant_buffer ; Any of vertex_buffer, index_buffer and constant_buffer, or all, or none.
```

Cached data is captured as the game writes it through `Map` or `UpdateSubresource`, and the hash of a region is then computed once per data change. A buffer that is written on the GPU has to be read back the first time it is hashed, which stalls the pipeline.

> `track_region_hashes = 1` enables the cache for the buffer types it needs itself, so ini files that only set it keep working.

For custom resources, the hash additionally requires that the data was captured from a pipeline slot (`ref` or `copy`). Other custom resources return an [error value](#error-values).

> **Experimental:** `->HashRegion(...)` is experimental and its behavior may change. **Only CB regions** are really tested.

### `SpatialHash($x, $y, $z, $cell_size)`

Returns a **spatial hash** of a world position stored in the buffer: the position is quantized into a 4096×256×4096 grid of cells (X, Y, Z) and the cell coordinates are packed into a single value.

* `$x`, `$y`, `$z` — offsets of the three position floats, in 32-bit elements, relative to the currently configured [buffer region](resource-regions.md) of the target.
* `$cell_size` — size of a grid cell in world units. A nonpositive size or a cell coordinate outside the signed 32-bit range returns `-1`.

```ini
$hash = vs-cb1->SpatialHash(12, 13, 14, 0.5) ; Position at floats 12-14 of the visible region, 0.5 unit cells.
```

Positions within the same cell produce the same hash, and positions in neighboring cells produce hashes that a [spatial pool](../pools/indexing.md#spatial-indexing) can resolve to the same element. The grid wraps around along each axis, so positions `4096` cells apart on X or Z (`256` on Y) collide.

On D3D12, the fork reads game constant buffers using the [live CPU access rules](#fork-extensions). Other resources follow the caching rules for [`HashRegion`](#hashregionbyte_offset-byte_size).

> **Experimental:** `->SpatialHash(...)` is experimental and its behavior may change. **Only CB regions** are really tested.

### `HammingDistance(FilterReferenceTexture)`

Returns the [Hamming distance](../filters/texture-filtering-advanced.md#2-what-is-hamming-distance) between the dHash of the target texture and `match_dhash` of [FilterTexture](../filters/README.md).

```ini
$hamming_distance = ps-t[$slot_id]->HammingDistance(FilterReferenceTexture)

[FilterReferenceTexture]
match_dhash = 56577a2d6a2759a8
```

- `0` means an exact dHash match.
- Larger values indicate greater differences.
- `64` represents the maximum possible Hamming distance.

### Performance

Accessing `->` attributes from custom resources is extremely inexpensive, as the metadata is stored directly with the custom resource.

```ini
ResourceFoo->Size
```

Accessing attributes through pipeline slots is slower because the underlying D3D11 resource must be queried.

```ini
vb0->Size
```

Typical access times are approximately ~1 ns for custom resources and ~10–100 ns for slots, depending on the operation and environment.

### Error Values

Attribute getters return the following values when data retrieval fails:

| Value   | Meaning                                                   |
| ------- | --------------------------------------------------------- |
| `-1.0f` | `UNKNOWN` — all data sources returned `0`                 |
| `-2.0f` | `RESOURCE_NOT_FOUND` — no buffer was found for the target |
| `-3.0f` | `NOT_A_BUFFER` — the target is not a D3D11 buffer         |
| `-4.0f` | `NOT_A_TEXTURE` — the target is not a texture resource    |

## Fork extensions

These additional `->` attributes require XXMI-Libs-Package-Forked.

### `Uint($byte_offset)` and `Float($byte_offset)`

Return the 32-bit value at `$byte_offset` of a constant buffer the game bound, read as an unsigned integer or as a float.

```ini
$vertex_offset = cs-cb0->Uint(65 * 16 + 4) ; cb0[65].y
$scale = vs-cb1->Float(12)                 ; cb1[0].w
```

* Direct3D 12 reads upload memory and initialized root constants. Each 32-bit word touched by the read must have been set for the current root signature. A skinning dispatch exposed as a vertex draw also exposes its compute constants through the corresponding vertex slots.
* Vulkan reads a mapped uniform buffer at the bound offset, including the dynamic offset. Buffers created with GPU write capabilities such as storage or transfer destination usage are excluded from these queries.
* Both backends read on the CPU while recording the call. Writes made later are invisible to the query. There is no GPU wait.
* Only constant buffer slots (`<stage>-cb0` to `<stage>-cb13`) of the current draw or dispatch are supported, and only while the slot still holds the game's buffer.
* `$byte_offset` is relative to the start of the buffer view and must lie within the buffer size the shader declares.
* `Uint` values above `16777216` are rounded to the nearest float.

Assigning `null` to a constant buffer override removes it and exposes the game's binding again. Assigning `null` directly to a game slot leaves it unbound.

Both queries return `-1` on Direct3D 11, for an unbound slot or a mod buffer, or when the requested bytes are unavailable. A `Float` read can also return `-1` as data, so check readability with `Uint` when that matters. For compatibility with DLLs that skip lines containing unknown attributes, assign the result to a variable initialized to `-1` before testing it.

### `FingerprintDistance(FilterReferenceTexture)`

Returns the sum of absolute differences between the target texture and a [v1 RGBA reference](../filters/fingerprints.md). Results range from `0` to `16320`. A query returns `-1` for an unavailable fingerprint or incompatible filter. A missing resource retains the ordinary resource-property error code. Check for a nonnegative value before testing a limit.

```ini
$distance = ps-t0->FingerprintDistance(FilterDiffuse)
```

The expression measures one view. It does not rank other slots or apply the filter threshold. Both `FingerprintDistance` and the upstream `HammingDistance` query may trigger GPU work on a cache miss.
