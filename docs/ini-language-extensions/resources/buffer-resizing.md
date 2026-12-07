# Buffer Resizing

XXMI DLL extends 3DMigoto's buffer override functionality with support for dynamically resizing vertex and structured buffers.

These options are specified in `[TextureOverride]` sections, not `[Resource]` sections.

Buffer resizing is controlled globally by `allow_buffer_resize` in `[Rendering]`. It is enabled by default.

## When to Use Buffer Resizing

**Resizing original game buffers should only be used when strictly necessary.**

Increasing the capacity of an existing game buffer can affect other parts of the rendering pipeline that use the same resource. Do not increase buffer sizes preemptively or simply because a mod replaces a mesh.

A typical use case is when a game uses a buffer as a dynamically populated output throughout the rendering pipeline. For example, the game may write generated vertex data into a buffer and subsequently consume that data in other pipeline stages. When the original allocation is insufficient for the required workload, increasing its capacity may be necessary.

Before applying an override, verify the actual buffer layout, required capacity, and stride. Incorrect values can cause rendering problems, invalid resource accesses, or game crashes.

## `override_vertex_count`

Specifies the desired number of vertices. This is the primary parameter controlling the buffer capacity.

When set to a positive value, the buffer size is recalculated using `override_byte_stride`.

## `override_byte_stride`

Specifies the size of a single vertex data, in bytes.

**Required** when using `override_vertex_count`. The resulting buffer size is calculated as:

```ini
Buffer ByteWidth = override_vertex_count * override_byte_stride
```

A missing or non-positive stride causes the buffer size override to fail.

## `uav_byte_stride`

Optional parameter specifying the stride, in bytes, of elements exposed through an unordered access view (UAV).

Use this when the actual buffer layout has a different structure stride from the vertex stride used to calculate its size.

When specified, the UAV element count is calculated as:

```ini
UAV NumElements = Buffer ByteWidth / uav_byte_stride
```

Otherwise, UAV element count defaults to `override_vertex_count`.

## Example

```ini
[TextureOverrideMyMesh]
hash = 01234567
override_vertex_count = 100000
override_byte_stride = 32
uav_byte_stride = 16
```

In this example:

- Buffer capacity is 100,000 vertices.
- Buffer size is 3,200,000 bytes.
- UAV element count is 200,000, using a 16-byte stride.

### Legacy `VertexLimitRaise` behavior

For backward compatibility with older mods, a `[TextureOverride]` section containing `VertexLimitRaise` in its name still receives a default buffer size of approximately 8.8 MB when no positive `override_vertex_count` is specified.

Explicit buffer resizing takes precedence over this legacy fallback.

### Disabling buffer resizing

Set `allow_buffer_resize = 0` in `[Rendering]` to disable both explicit buffer resizing and legacy `VertexLimitRaise` behavior.

**Warning:** Incorrect vertex counts or stride values can cause rendering problems or game crashes. Only use these options when the target buffer layout and required capacity are understood.
