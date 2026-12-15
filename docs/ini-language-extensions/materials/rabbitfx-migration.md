# Migrating a RabbitFX mod to native materials

If the goal is to run an existing mod, try [automatic compatibility](README.md#rabbitfx-compatibility)
first. Install the profile, policy and matching layout in an enabled mod
directory. The loader leaves the consumer INIs intact. Use this guide to publish or maintain a
mod that runs without RabbitFX on a DLL with [native materials](README.md).

## Trace one draw before editing

1. Save a copy of the whole mod outside the active include tree. Record the
   importer, backend, RabbitFX version and a reference scene with the original
   provider and `rabbitfx_compatibility = off` in `[Rendering]` of `d3dx.ini`.
2. Find `\RabbitFX\` references in enabled INIs, including files sharing a
   namespace. Follow `run` calls from each override through nested lists and
   post commands. Record which branch selects each map or parameter, which
   call uses it, which draws see it and where it is cleared. Check numeric
   pixel shader filters and direct `ps-tN` assignments too.
3. Edit the consumer files together. Preserve namespace, resource paths,
   toggles, conditions, pre/post timing, buffer bindings and draw order.
   Keep the provider and unrelated mods unchanged. If a required pass,
   resource source or helper cannot be identified, keep that dependent
   group intact and record the unresolved file, section and call.

## Replace a texture and glow on a WWMI draw

This example assumes the mod already declares `ResourceCoat`, `ResourceLights`
and global `$gain`. Its caller sets up the index buffer. The texture and
glow belong to one replacement draw. Install [WWMI.ini](WWMI.ini) once in
an enabled mod directory if its layout is absent.

### Before

```ini
[CommandListDrawCoat]
if ps == $\RabbitFX\RabbitFXID && $gain > 0
    Resource\RabbitFX\Diffuse = ref ResourceCoat
    run = CommandList\RabbitFX\SetTextures
    $\RabbitFX\brightness = $gain
    Resource\RabbitFX\GlowMap = ref ResourceLights
    run = CommandList\RabbitFX\Run
    drawindexed = auto
    run = CommandList\RabbitFX\Clear
    run = CommandList\RabbitFX\ClearTSR
endif
```

### After

```ini
[MaterialCoat]
layout = TextureLayout\WWMI_Materials\Character
diffuse = ResourceCoat

[MaterialCoatGlow]
layout = TextureLayout\WWMI_Materials\Character
emission = ResourceLights
brightness = $gain

[CommandListDrawCoat]
if ps->material_pass(TextureLayout\WWMI_Materials\Character) == 1718.1 && $gain > 0
    material_textures = MaterialCoat
    material_effects = MaterialCoatGlow
    drawindexed = auto
    material_effects = null
    material_textures = null
endif
```

Each partial command changes only its own bindings. On WWMI, `Clear`
ends the glow and `ClearTSR` restores the textures. Keep both commands
at their original positions if there are draws between them. If the
original override relies on the game's implicit draw, leave that draw
implicit and keep its cleanup in the post phase.

## Match the pass and the texture roles

Include the [shared layout](README.md#shared-texture-layouts) explicitly
when using a named profile. A native-only mod cannot rely on automatic
RabbitFX activation to supply it. Verify that the **matching rule** covers
each required role on the target shader. Check supplements for individual
sample overrides.

| Supplied profile | RabbitFX filter or equivalent numeric check | Layout passed to `ps->material_pass(...)` | Expected result |
| --- | --- | --- | --- |
| [WWMI](WWMI.ini) | `RabbitFXID` or `1718.1` | `TextureLayout\WWMI_Materials\Character` | `1718.1` |
| [EFMI](EFMI.ini) | `RabbitFXMain` or `1718.1` | `TextureLayout\EFMI_Materials\Character` | `1718.1` |
| [EFMI](EFMI.ini) | `RabbitFXShadow` or `1718.2` | `TextureLayout\EFMI_Materials\Character` | `1718.2` |
| [ZZMI](ZZMI.ini) | `RabbitFXFilter` or `172187.1` | `TextureLayout\ZZMI_Materials\Character` | `1` (unnumbered match) |

No match returns `0`. Keep `==` or `!=`, parentheses, `elif` and the
other operands of compound conditions. Only replace numeric comparisons
that belong to RabbitFX. Inspect custom layouts for different filter values.
Query the pass before overwriting its input textures.

| `Resource\RabbitFX\…` | Material field | Use |
| --- | --- | --- |
| `Diffuse`, `Lightmap`, `NormalMap`, `MaterialMap` | `diffuse`, `lightmap`, `normal`, `material_map` | Texture bindings |
| `CharFXMap0`, `CharFXMap1` | `char_fx0`, `char_fx1` | ZZMI shader inputs |
| `SpecialMap`, `CutoutMap` | `special`, `cutout_map` | WWMI shader inputs |
| `RainMap`, `DiscardMap` | `rain`, `discard_map` | EFMI shader inputs |
| `GlowMap` | `emission` | `Run` uses RGB and alpha |
| `FXMap` | `cutout` | `Run` tests alpha |
| `FXMap` | `color_mask` | `ColorShift` tests red |

Use the resource name on the right of `ref` directly in a static material.
The game's shader interprets `discard_map` and `cutout_map`. Native
`cutout` applies its own alpha threshold and can change the edges.

For a verified custom pass, use [individual slot expressions](README.md#texture-roles)
instead of a layout. For example, `material_map_slot = ps->srv_sampled(3)`
requires the fourth recorded access to be the material map. A resolver
command list must set every slot before each binding, using `-1` for an
absent role. Preserve any `condition` limiting the material to that pass.

After binding, replace `$\RabbitFX\vk_diffuse`, `$\RabbitFX\vk_lightmap`
and `$\RabbitFX\vk_normalmap` with `ps->material_slot(diffuse)`,
`ps->material_slot(lightmap)` and `ps->material_slot(normal)` respectively.
Guard dynamic writes with `>= 0`. An unbound role returns `-1`. Keep any
separate resolver needed to select a slot before binding.

## Preserve selection across branches and files

Use a mod-local resource for a choice made before the binding. In this
example, the selector and consumer may be in different INIs with the same
namespace. The mod already declares `$useNormal` and the two source textures.

```ini
[ResourcePendingNormal]

[MaterialBody]
layout = TextureLayout\WWMI_Materials\Character
diffuse = ResourceBody
normal = ResourcePendingNormal optional

[CommandListChooseNormal]
if $useNormal
    ResourcePendingNormal = ref ResourceNormal
endif

[CommandListBindBody]
material_textures = MaterialBody
ResourcePendingNormal = null
```

Call the selector where the mod assigns the map and the consumer where
it calls `SetTextures`. Clearing the pending resource consumes the choice.
`material_textures = null` would restore the actual binding. If a second
call can occur without selecting a diffuse map again, store that map in
a pending resource too and clear it at the same point.

| RabbitFX call | Native operation and lifetime |
| --- | --- |
| `SetTextures` | Apply `material_textures` and consume the pending textures only if the call executes. An empty selection restores the bindings. |
| `SetTexturesDX12` | Retain the selection for repeated calls. Verify the WWMI layout or every destination slot. |
| `SetTexturesVulkan` | Retain diffuse, lightmap and normal. For EFMI automatic mapping use `condition = ps->srv_set(ps->srv_sampled(0)) == 1` with the selectors in [TexturePolicy.ini](TexturePolicy.ini). |
| `Run` | Apply `material_effects` for the selected emission and/or cutout. Consume those inputs, leaving pending textures alone. |
| `ColorShift` | Apply `material_color` with `color_mask` and at least one HSV offset. Consume the mask and reset the adjustment parameters. |
| `ClearTSR`, `CleanTextures` | Restore textures with `material_textures = null`. |
| `Clean` | Clear the affected parts with `material_effects = null` and/or `material_color = null`. |
| `Clear` | Perform the effect and color cleanup. Also restore textures for EFMI, ZZMI and generic profiles. WWMI retains textures. |

If a conditional call is skipped, keep its pending inputs for the next
consumer. If a nested list consumes them, the caller sees only later
assignments. Put consumption in the shared list so every caller follows
the same rule. Preserve the original provider's reset timing for mutable
parameters. For example, WWMI can set brightness to zero after `Run` and
restore brightness and interpolation to one in post. WWMI `Clear` resets
both to one immediately.

## Map effect parameters

Copy the original expressions when their values are stable up to the
binding. If a variable can change in between, save its value in a mod-local
global at the original assignment and use that global in the material.

| RabbitFX parameter | Native field or expression |
| --- | --- |
| `h`, `s`, `v` | `hue` in degrees, `saturation` and `value` in percentage points |
| `interpolate`, `brightness` | `interpolate`, `brightness` |
| `BLENDMODE` | `emission_blend = ($mode != 0)` for an existing mode variable `$mode`. Nonzero selects maximum. Native mode 2 adds instead. |
| `syncBrightnessOnly` | `sync_brightness_only` with a verified `emission_source` |

Only texture roles support `optional`. If either effect map may be absent,
select a separate material for each combination at the original `Run`.
The following command list assumes the mod defines the two pending resources
and three materials referencing them. Use identical emission settings in
`MaterialBoth` and `MaterialGlow`.

```ini
[CommandListApplyEffects]
if ResourcePendingGlow !== null && ResourcePendingMask !== null
    material_effects = MaterialBoth
elif ResourcePendingGlow !== null
    material_effects = MaterialGlow
elif ResourcePendingMask !== null
    material_effects = MaterialCutout
else
    material_effects = null
endif
ResourcePendingGlow = null
ResourcePendingMask = null
```

Check [pixel effects](README.md#pixel-effects) for UVs, color sample index,
alpha threshold, blending and bloom output. Treat a direct `ps-tN` assignment
as an effect source only after verifying its role and all other reads.

For `ERun`, `SetFXBuffer`, `UpdateFXBuffer` or custom UAV writes, trace the
producer and consumer together. [Shared emission](README.md#sharing-emission-across-draws)
can capture a known constant or RGB expression with `capture_emission`,
use it through `emission_source` and expire it with `expire_emission`.
Per-pixel writes and intermediate shader colors cannot be inferred from
a buffer name. Keep the original flow if the input or timing is unknown.

## Verify the edited mod

1. Review the diff and search all enabled consumer INIs again. Account for
   remaining RabbitFX references, numeric guards and shared resources.
   Check that every referenced layout and material resolves exactly once.
2. Test the edited copy in isolation with automatic compatibility off and
   the provider absent. Start the game with the edited INIs so startup
   shaders include the effects. Check the log for unresolved references,
   then repeat after F10. Keep the provider available for other mods.
3. Compare the same camera, lighting and toggles on each supported backend.
   Inspect main and shadow passes, eyes, outlines, transparency, glow,
   bloom and the next unaffected draw. Exercise both sides of each branch.
4. Record the changed files, required profile, verified scenes and any
   untested paths. If a pass differs, restore the dependent group and
   provider together. Restore the previous compatibility setting after testing.

The [shader-scope harness](../../../tools/harness/shader-scope/README.md#material-rendering)
compares synthetic draws. A game-specific result still requires a scene check.
