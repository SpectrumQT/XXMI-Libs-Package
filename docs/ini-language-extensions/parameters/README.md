# INI Runtime Parameters

## Fork extensions

These parameters require this fork. When supporting older DLLs, initialize a variable to `0` and assign the parameter on a separate line in `[Present]`. An unknown name can cause the DLL to skip the entire line, including an `if` that uses it directly.

### `DX12`

Returns `1` when the D3D12 shim is active and `0` on native D3D11. Vulkan also uses the shim, so this value alone cannot distinguish D3D12 from Vulkan. This example assumes the target shader uses `ps-t0` on both paths and a patched D3D11 shader uses `ps-t60`.

```ini
[Constants]
global $use_game_slots = 0

[Present]
$use_game_slots = DX12

[CommandListBindDiffuse]
if ps == $shader_id && $use_game_slots
    ps-t0 = ref ResourceDiffuse
else if ps == $shader_id
    ps-t60 = ref ResourceDiffuse
endif
```

A legacy `[ShaderRegex].Pattern` cannot match or rewrite a Direct3D 12 game's DXIL. Use [`DxilPattern`](../dxil-shader-regex/README.md) for DXIL matching and rewriting. A group without either pattern type can still match a shader by its declarations and run its command list and `filter_index`:

```ini
[ShaderRegexMain]
shader_model = ps_4_0 ps_5_0
filter_index = 1718.1
; Registers of space 0 the shader declares
dx12_match_registers = t0 t1 b2
; Render targets a pixel shader writes
dx12_match_render_targets = >=4
; Bytes of the constant buffer at b0 to b15
dx12_match_cb1_size = 64
```

The values of a game's shaders are listed in `dx12_shaders.csv`, written with `dx12_dump_hashes = 1` in `[Hunting]`.

### `DLL_GAME_TARGETS` and `DLL_GAME_TEXTURE_COPY`

`DLL_GAME_TARGETS` reports support for accessing game render targets. `DLL_GAME_TEXTURE_COPY` reports support for copying game textures. Check the binding as well as the capability. The [game render target table](../../unified-shader.md#game-render-targets) lists the restrictions for each API.

### `DLL_SAMPLER_SLOTS`

Returns `1` for full [sampler slot bindings](../resources/sampler-states.md) on D3D11 and `0` on D3D12 and Vulkan. D3D12 still supports [additional graphics sampler registers](../resources/sampler-states.md#direct3d-12-and-vulkan).

```ini
[Constants]
global $sampler_slots = 0

[Present]
$sampler_slots = dll_sampler_slots
```

See [Detecting Support](../resources/sampler-states.md#detecting-support) for a fallback shader example.

## Upstream XXMI parameters

Both DLLs evaluate the following counters and timing values when the expression runs.

### `FRAME_NUMBER`

Returns the number of the current frame.

```ini
$frame_id = FRAME_NUMBER
```

The frame boundary is defined by the `Present` call.

### `DRAW_NUMBER`

Returns the number of the current draw call within the frame.

```ini
$draw_id = DRAW_NUMBER
```

The counter starts at `1` for each new frame.

### `DISPATCH_NUMBER`

Returns the number of the current compute dispatch within the frame.

```ini
$dispatch_id = DISPATCH_NUMBER
```

The counter starts at `1` for each new frame.

### `TIME`

Returns a number of seconds passed since the game launch. Has microsecond precision (unlike 10-16 ms of original 3dmigoto).

```ini
$run_time = TIME
```

### `FRAME_TIME`

Returns a number of seconds passed between the previous and the current frame. Has microsecond precision.

```ini
$frame_time = FRAME_TIME
```

### `FPS`

Returns average FPS calculated by exponential moving average based counter.

```ini
$fps = FPS
```
