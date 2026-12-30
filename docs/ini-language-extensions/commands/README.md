# Commands

## Fork extensions

The commands below require this fork. For playback commands such as `play_sound` and `stop_sound`, see [Sound effects](../sound-effects.md#commands).

### `capture_mouse`

Use `capture_mouse` in `[Present]` or a command list it runs to reserve a rectangular area for a mod menu. Button, movement and vertical wheel regions are independent. The command does not require a Desktop connection.

```ini
[Present]
if $menu_open && cursor_showing
    capture_mouse = VK_LBUTTON, $x, $y, $width, $height
    run = CustomShaderMenu
endif
```

The four expressions after the input name give the left edge, top edge, width and height in the normalized client coordinates used by `cursor_x` and `cursor_y`. The origin is the upper left. Both dimensions must be positive. Use `0, 0, 1, 1` for the whole client area. Each execution registers a region for the displayed frame. Run the command only while drawing the menu.

#### Buttons and movement

`VK_LBUTTON`, `VK_RBUTTON`, `VK_MBUTTON`, `VK_XBUTTON1` and `VK_XBUTTON2` capture individual buttons. The game window does not receive a press that starts inside the region or its release. A press outside stays with the game. Crossing the boundary or closing the menu during a drag does not change who receives the release. Existing `[Key]` bindings continue to read the button.

`MOVE` blocks movement inside the region while the mod can still read cursor coordinates. During a drag, the position of the first press determines whether movement is blocked until the last button is released. To block clicks as well, register the buttons separately.

#### Vertical wheel

```ini
[Constants]
global $menu_open = 1
global $wheel = 0
global $offset = 0

[Present]
if $menu_open
    capture_mouse = MOVE, 0, 0, 1, 1
    capture_mouse = WHEEL, 0.6, 0.2, 0.3, 0.5, $wheel
    $offset = $offset - $wheel
endif
```

`WHEEL` captures vertical scrolling over the region. If regions overlap, only the last matching wheel region registered for that window receives the input. Register a popup after the list underneath it. The wheel position is taken at the event, independently of drag ownership.

The next game frame writes the accumulated steps into the specified writable variable. One notch up is `1`, one notch down is `-1` and partial notches retain their fractional value. A command that runs without input writes `0`. Read the result after the command in the same branch. A skipped command leaves the variable unchanged. Additional presents of a generated frame do not advance the total.

When a shared command list draws several panels, pass a stable numeric ID as the last argument and use the output before the next call.

```ini
capture_mouse = WHEEL, $x, $y, $width, $height, $wheel, $panel_id
```

The ID is local to that command. Use a distinct integer from −16777216 through 16777216 for each panel, independent of its position or drawing order. Use a constant or a variable available at the game frame boundary. Expressions that require the current shader or render target dimensions are rejected. Omitting the ID is distinct from passing zero. An invalid numeric ID registers no region and returns zero. If the same command runs twice with the same ID in one pass, the first call receives the accumulated steps and the second receives zero.

#### Input delivery

The DLL filters window messages and foreground raw mouse input. It counts vertical wheel steps from ordinary messages, or from raw input when the mouse is registered with `RIDEV_NOLEGACY`. Horizontal scrolling passes through.

Raw packets cannot be filtered in parts. A captured click or release also blocks movement in the same packet, even outside a `MOVE` region. If the game needs a button or wheel event, it receives the entire packet. Games that recenter the cursor, poll devices directly or read input through another window may still respond.

### `store_async`

Reads a buffer using the same variable, resource and 32-bit value index as [`store`](#store).

```ini
[Constants]
global $power = 0

[Present]
store_async = $power, ResourceState, 2
```

A CPU cache hit updates the variable immediately. On the native DX11 immediate context, each command can queue up to four GPU copies. Call it repeatedly to collect the newest completed result. An unfinished read leaves the variable unchanged, including on the first call. A full queue skips the next copy. Changing the buffer, index or output variable discards pending results for the old target. A dynamic pool destination reserves a slot only when a value is ready. Changing the pool key discards earlier results even if both keys would use the same slot. Reloading clears the queue.

DX12, Vulkan and deferred contexts use the synchronous `store` path and may wait for the GPU. Use this command for sampled state. Short transitions can occur entirely between samples.

## Upstream XXMI commands

Both DLLs support these commands on D3D11. See [texture filtering on D3D12 and Vulkan](../filters/texture-filtering.md#direct3d-12-and-vulkan) for the fork's snapshot behavior on those APIs.

### `SnapshotInitialTextures`

[Captures the initial textures](../filters/texture-filtering.md#capturing-the-initial-texture-snapshot) in the `ps-t` slots declared by the currently bound pixel shader.

```ini
run = SnapshotInitialTextures
```

A snapshot can be captured only once for a given draw call. Further `SnapshotInitialTextures` calls during that draw call are ignored.

This snapshot is used as the reference state for subsequent [textures filtering operations](../filters/texture-filtering.md).

A snapshot is also captured automatically when the first filter-based slot operation executes without an active snapshot.

### `RestoreInitialTextures`

[Restores the textures](../filters/texture-filtering.md#restoring-the-initial-texture-snapshot) captured by `SnapshotInitialTextures`.

```ini
run = RestoreInitialTextures
```

It also resets per-slot best-match distances, allowing subsequent [textures filtering operations](../filters/texture-filtering.md) to start with a clean state.

It is generally recommended to restore the initial textures after the draw call that uses the replacements.

### `store`

Reads a 32-bit floating-point value from a GPU resource and stores it in an INI runtime variable or a [pool variable](../pools/variables.md).

```ini
store = $out, ResourceFoo, $offset
```

> ⚠️ **`store` is VERY expensive** unless the value comes from a [cached buffer](#cached-reads). A readback stalls the CPU until the GPU has finished all queued work. Used on every draw call, or even every frame, it **will kill the frame rate**. Gate it so it runs rarely, see [GPU Readback](../examples/gpu-readback.md).

The command takes three arguments:

1. **Output variable** — the INI variable or pool variable that receives the value, such as `$out` or `$PoolFoo[$index]`.
2. **Resource target** — the pipeline slot or custom resource to read from.
3. **Offset expression** — a dynamically evaluated expression specifying which 32-bit value to read.

For example:

```ini
store = $out, ResourceFoo, 4
```

The offset is interpreted as a **32-bit value index**, so `4` reads the fifth 32-bit value from the resource.

#### GPU Readback

`store` performs **GPU → CPU readback**. The requested data is copied from the GPU resource into a CPU-readable staging buffer and then read by the CPU.

Only the required data is read back whenever possible. For regular buffers, only the requested 4-byte value is copied. For structured buffers, the smallest range containing the required complete structures is copied.

Readback staging buffers are reused across `store` invocations rather than recreated for every call.

Despite these optimizations, GPU → CPU readback remains **very expensive**: the CPU has to wait for the GPU to finish everything it was given before the value can be read, which serializes the two and can cut the frame rate by a large factor when done frequently. `store` should therefore only be used when the value is actually needed by the CPU-side INI runtime, there is no other way around it, and the call is guarded so it does not execute on every draw or frame.

#### Cached Reads

Buffer types listed in `cache_resource_data` in the `[Rendering]` section are kept in RAM as the game writes them through `Map` or `UpdateSubresource`. `store` reads such a value straight from that copy, with no staging buffer and no stall:

```ini
[Rendering]
cache_resource_data = constant_buffer
```

The cache only holds what the CPU wrote. A buffer the GPU produced, such as the output of a custom compute shader, still takes the readback path above, and so does any buffer of a type that is not cached.

See [GPU Readback](../examples/gpu-readback.md) for practical usage patterns.
