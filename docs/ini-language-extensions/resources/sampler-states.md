# Sampler States

Declare a sampler state in a `[Resource]` section and bind it to a shader stage with `<stage>-s<slot>`. Custom shaders can use `Sample()` and `SampleLevel()` with the selected filtering and addressing modes.

| Binding | Upstream XXMI | This fork |
| --- | --- | --- |
| [Legacy `sampler` key](#legacy-sampler) | Supported | Supported |
| `type = SamplerState` with `<stage>-s<slot>` | Unavailable | D3D11 slots `s0`–`s15` and [additional D3D12 graphics registers](#direct3d-12-and-vulkan) |

Vulkan ignores the new slot bindings.

## Declaration

### `type = SamplerState`

```ini
[ResourceLinearClamp]
type = SamplerState
filter = linear
address = clamp
```

| Key | Values | Default |
| --- | --- | --- |
| `filter` | `point`, `linear`, `anisotropic` | `linear` |
| `address` | `wrap`, `mirror`, `clamp`, `border`, `mirror_once` — for U, V and W | `clamp` |
| `address_u`, `address_v`, `address_w` | as `address`, for one coordinate | `address` |
| `max_anisotropy` | `1`–`16` | `16` with `filter = anisotropic`, else `1` |
| `mip_lod_bias` | number | `0` |
| `min_lod` | number | `0` |
| `max_lod` | number | `3.402823466e+38` (`D3D11_FLOAT32_MAX`, every mip level) |
| `comparison` | `never`, `less`, `equal`, `less_equal`, `greater`, `not_equal`, `greater_equal`, `always` | not set |
| `border_color` | four numbers, `r g b a` | `0 0 0 0` |

`filter` applies to minification, magnification and mip level selection alike (`point` is `D3D11_FILTER_MIN_MAG_MIP_POINT`, `linear` is `D3D11_FILTER_MIN_MAG_MIP_LINEAR`).

The sampler is a regular one unless `comparison` is given. With `comparison`, the filter becomes its `COMPARISON_` variant for `SampleCmp()` and `SampleCmpLevelZero()`, and the value is the comparison function.

A sampler state section takes no `filename`, `format`, size or `data` keys. It is only for sampler slots: assigning it to a texture slot or another resource (`ps-t0 = ResourceLinearClamp`, `ResourceCopy = ref ResourceLinearClamp`) is warned about when the ini is loaded and the line is ignored. `type = SamplerState` is not supported in [pool](../pools/declaration.md) (`[Pool...]`) sections.

The D3D11 sampler object is created the first time the resource is bound, for the device that binds it, and is made again after the ini is reloaded.

## Binding

### `<stage>-s<slot> = <resource>`

```ini
ps-s0 = ResourceLinearClamp
cs-s1 = ref ResourceLinearClamp
vs-s2 = ResourcePointWrap
ps-s0 = null
```

`<stage>` is one of `vs`, `hs`, `ds`, `gs`, `ps` or `cs`; `<slot>` goes from `0` to `15`. The value is a `type = SamplerState` resource, or `null` to unbind the slot. An optional `ref` is accepted; `copy` and the other resource copy options are not.

The lines can go anywhere a `ps-t0 = ...` line can: `[CustomShader]`, `[ShaderOverride]`, `[TextureOverride]`, `[CommandList]`, `[Present]` and so on, including `pre` / `post` and `if` blocks.

These lines are warned about when the ini is loaded, and ignored:

* a slot past `15` (`ps-s16 = ...`);
* a value that is not a `type = SamplerState` resource or `null`, such as a texture resource or a pool element;
* options other than `ref` (`ps-s0 = copy ResourceLinearClamp`);
* reading a sampler slot of the game (`ResourceFoo = ref ps-s0`). Sampler slots can only be bound over.

### In `[CustomShader]` sections

The sampler slots that the lines of a `[CustomShader]` section bind (its `post` lines and `if` blocks included) are put back the way the game had them once the section has run, like its shaders and blend, depth and rasterizer states. Only the slots the section names are saved and restored, so sections without sampler lines cost nothing extra.

Slots bound by a command list the section calls (`run = CommandListFoo`) are not tracked: bind the samplers in the custom shader section itself.

```ini
[CustomShaderRefraction]
ps = Refraction.hlsl
ps-t0 = ResourceSceneColor
ps-s0 = ResourceLinearClamp
ps-s1 = ResourcePointClamp
draw = 3, 0
; ps-s0 and ps-s1 have the game's samplers again from here on
```

Outside of `[CustomShader]` sections a sampler stays bound until something else binds that slot, like any other slot assignment.

### Legacy `sampler`

The `sampler = point_filter | linear_filter | anisotropic_filter` key of `[CustomShader]` sections still works as before: it binds a comparison sampler with `MaxLOD = 1` to `ps-s0` and restores `ps-s0`–`ps-s15` afterwards. If a section has both, a `ps-s0 = ...` line wins, as the command list runs after `sampler` was applied.

## Direct3D 12 and Vulkan

In Direct3D 12, a binding works for a sampler used by the mod's shader or a DXIL shader patch when the game's root signature has no sampler at that register. The root signature is extended with the requested state; changes between draws are supported. Existing game samplers, compute-stage bindings, and custom border colours other than transparent black, opaque black and opaque white are not supported by this path. An unsupported binding is ignored and noted in `dx12_report.txt` when `dx12_dump_hashes = 1`.

In Vulkan games, `<stage>-s<slot>` lines are parsed but ignored. The legacy `sampler` key behaves as before.

## Detecting Support

[`DLL_SAMPLER_SLOTS`](../parameters/README.md#dll_sampler_slots) reports full slot support on D3D11 (`1`). It returns `0` on D3D12 and Vulkan, including when a D3D12 shader can use an additional register.

DLLs without this feature do not know the identifier, so an expression that names it cannot be parsed: the line is dropped with an `Unrecognised entry` warning when the ini is loaded. Using it directly in an `if` would leave that block's `else` / `endif` without their `if`, so copy it into a variable instead, from a line that can be lost safely, and choose between two custom shaders with that:

```ini
[Constants]
global $sampler_slots = 0

[Present]
; Dropped by DLLs without sampler slots, which leaves $sampler_slots at 0
$sampler_slots = dll_sampler_slots

[CommandListFluid]
if $sampler_slots
    run = CustomShaderFluidSampled
else
    run = CustomShaderFluidLoad
endif

[CustomShaderFluidSampled]
ps = FluidSampled.hlsl
ps-s0 = ResourceLinearClamp
draw = 3, 0

[CustomShaderFluidLoad]
ps = FluidLoad.hlsl
draw = 3, 0
```

The variable is set in `[Present]` rather than `[Constants]` so that it is evaluated once the game's API is known.

Loading still logs a warning for every `type = SamplerState` and `<stage>-s<slot>` line on such DLLs (they are ignored there). A launcher that knows the DLL version can avoid the warnings by only installing the ini for versions with this feature.
