# Native materials

A material binds named textures for one draw and its explicit replacement draws.
It can adjust masked texture colors before lighting, discard masked pixels,
combine emission with a color target and write a separate bloom output.
The same INI syntax works on D3D11, D3D12 and Vulkan.

```ini
[ResourceCoat]
filename = coat.dds

[ResourceLights]
filename = lights.dds

[ResourceMask]
filename = mask.dds

[MaterialCoat]
diffuse = ResourceCoat
diffuse_slot = ps->srv_sampled(0)
cutout = ResourceMask
cutout_threshold = 0.5
emission = ResourceLights
brightness = 2
emission_b = 0.75

[CommandListDrawCoat]
material = MaterialCoat
drawindexed = auto
material = null
```

Call the command list from the mod's existing draw override. Scope the override
to the geometry and rendering passes for which the material is intended.
Resource names follow the usual INI namespace rules. A section can use
`condition = EXPRESSION` and global variables declared in `[Constants]`.

| Command | Replaces or clears |
| --- | --- |
| `material` | Textures, color adjustment, cutout and emission |
| `material_textures` | Texture bindings only |
| `material_effects` | Cutout and emission only |
| `material_color` | Masked texture color adjustment only |

The partial commands accept sections containing only the corresponding
fields. The value `null` restores the preceding bindings. The outer draw
restores any remaining material after its post commands. A subsequent explicit
`ps-tN` assignment to a different view takes precedence. A false condition,
invalid slot, duplicate destination or missing texture leaves the selected
part cleared. Validation occurs before binding the replacement views.

## Texture roles

Each source must resolve to a Texture2D shader resource view. The optional
`<role>_slot` expression specifies an integer pixel shader texture slot
from 0 to 127 declared as Texture2D by this shader. An explicit slot that
evaluates to `-1` omits just that role for this pass. Use explicit expressions
for a known layout, including `ps->srv_sampled(n)` for zero-based sample order
when available. Sample order can differ between compilers.

| Role | Without a slot expression |
| --- | --- |
| `diffuse` | First recorded texture access, if it is Texture2D |
| `lightmap` | First subsequent BC7_UNORM Texture2D |
| `normal` | First subsequent BC5_UNORM Texture2D, falling back to the second BC7_UNORM |
| `material_map`, `rain`, `special`, `discard_map`, `cutout_map`, `char_fx0`, `char_fx1` | An explicit slot is required |

Format selection stops at a change of descriptor set. These defaults are
heuristics. A shader can read a lookup table or a mask before its albedo.
Use explicit slots or conditions when that happens. On Vulkan the format
query uses the original game view. Other APIs use the current view.

Append `optional` to a texture role for a conditional resource, for example
`normal = ResourceSelectedNormal optional`. If the source is empty or automatic
selection finds no matching texture, other roles still apply. An invalid
explicit slot, an incompatible view or a conflict still rejects the binding.
This option is limited to texture roles.

Within a draw, `ps->material_slot(diffuse)` returns the first physical
destination chosen for the active diffuse role. It accepts any texture role
in the table. The result is -1 for an unbound role and after clearing the
texture bindings. A later manual assignment can change the view at this
destination. To override one selected slot in an existing command list, use

```ini
if ps->material_slot(diffuse) >= 0
    ps-t[ps->material_slot(diffuse)] = ref ResourceAlternate
endif
```

## Shared texture layouts

A profile can declare how texture roles map to pixel shader slots on
different passes. Include the profile INI once in the importer's mod
directory. Reference it from materials in any mod by namespace.

```ini
namespace = Surface

[TextureLayoutCharacter]
condition = ps->target_count >= 4 && ps->cb_size(1) == 4
match = ps-t0->format == 98 && ps-t1->format == 77 && ps-t2->format == 61 && ps-t3->format == 99
ps-t0 = normal
ps-t1 = lightmap
ps-t2 = material_map
ps-t3 = diffuse

match = ps-t0->format == 71 && ps-t1->format == 77 && ps-t2->format == 99
ps-t0 = lightmap
ps-t1 = lightmap
ps-t2 = diffuse
```

```ini
[MaterialCoat]
layout = TextureLayout\Surface\Character
diffuse = ResourceCoat
lightmap = ResourceLight
normal = ResourceNormal
material_map = ResourceMaterialMask
```

`ps->target_count` counts declared pixel shader color outputs. It does
not report the number of attachments currently bound. Each optional
`condition` starts a group of ordered `match` rules. A false condition
skips the group, including its texture queries. If no rule in a group
matches, evaluation continues at the next condition. Rules before the
first condition are unconditional at the group level. Each rule lists one
or more fixed or computed destinations. The first true rule selects the pass.
Each `ps-t` destination must be a declared Texture2D slot, even if a particular
mod omits that role. A repeated role binds one source to multiple slots.
Only roles present in both the rule and the material are bound.

A rule can specify a positive `filter_index` after `match`. The query
`ps->material_pass(TextureLayout\Surface\Character)` returns that number
for the first matching rule, 1 for an unnumbered match and 0 for no match.
While material textures are bound for the same layout and pixel shader,
the query returns the pass selected before the texture replacement.
Clearing the textures or ending the draw releases that selection.
Otherwise the query evaluates the layout against the current draw.
It does not bind textures, change the global shader filter or validate a
material's resources. Use `ps->material_slot(role)` to inspect an active
binding. Query the pass before manually replacing any input textures.

`ps->sample_bias(i)` returns the slot of the zero-based i-th biased
Texture2D sample in shader instruction order. Repeated samples count
individually. Loads and explicit LOD samples do not count.
`ps->sample_bias_run(n)` finds the first run of at least n consecutive
entries for the same slot in this sequence. Both queries return -1 for a
missing match.

### Separate reads of a shared texture

Use `ps-sampleN` for the N-th Texture2D lookup, including implicit LOD,
bias, explicit LOD and gradient samples. Loads, gathers and comparison
samples are excluded. The index follows `ps->sample_after_discard(0, N)`.
Use `ps-biasN` to count only biased samples as in `ps->sample_bias(N)`.
Both indices run from 0 to 31. In this
example the second and fourth biased reads share a register. Other reads
of that register keep the bound texture.

```ini
[TextureLayoutShared]
match = ps->sample_bias(1) >= 0 && ps->sample_bias(1) == ps->sample_bias(3)
ps-bias1 = lightmap
ps-bias3 = diffuse
```

An omitted role keeps the original lookup. Each used index reserves a
private texture slot and an IniParams entry. The lookup retains the
shader's sampler, coordinates and bias. `material_textures = null`
restores the previous bindings and disables the substitutions. Use
`ps-t` for whole-register changes to avoid extra shader instructions.
Keep the match specific to the intended pass and check each compiler's
sample order. A prior shader patch that removes the original instruction
can prevent substitution.

DXBC uses a uniform branch. DXIL and Vulkan select between two samples
and can increase texture traffic. DXIL requires float samples with
direct handles and component extraction. The Vulkan pattern requires
a separate sampler and a float4 implicit or explicit LOD sample. Coordinate
calculations may occur between the sampled image and the lookup. Check
the selected draws before distributing a profile.

### Supplemental sample rules

After all base groups, `supplement` starts an independent group of sample
overrides. It runs only for a selected base pass and a material that
supplies at least one role in this group. The first matching rule in each
supplement contributes its own lookups. It cannot change the pass index
or add whole-register assignments. An unmatched group leaves the base
mapping intact. Two active overrides selecting the same instruction
invalidate the binding, even if they use different index types.

```ini
[TextureLayoutBody]
match = ps->sample_after_discard(0, 0) == 0
ps-t0 = diffuse

supplement = ps->target_count >= 4
match = ps->branch_pair(3, 0) == 6
ps-sample6 = cutout_map
ps-sample7 = cutout_map
```

On DXBC, `ps->branch_pair(A, B)` returns the zero-based index of the
first pair of consecutive 2D samples inside control flow after a direct
write to output A and before the first direct write to output B.
It tracks static instruction order, including branches, loops and switches.
It returns -1 for no match, invalid targets, DXIL and SPIR-V. The
example changes the seventh and eighth lookups only when the pair starts
at that location. Other lookups continue using the base binding.

### Sample order around clipping

`ps->sample_after_discard(d, i)` selects the zero-based i-th Texture2D
sample following the d-th discard instruction. Use 0 for d to start at
the beginning of the shader. For example, the following rule assigns the
first sample after the last discard to the diffuse map.

```ini
[TextureLayoutClipped]
match = ps->discard_count > 0 && ps->sample_after_discard(ps->discard_count, 0) >= 0
ps-t[ps->sample_after_discard(ps->discard_count, 0)] = diffuse
```

This query includes repeated samples, explicit LODs, gradients and biased
samples. It excludes comparisons, gathers and loads. A missing sample or
an invalid index returns -1. `ps->discard_count` counts static discard instructions
(including kill, terminate and demote in SPIR-V). The counts describe the
shader code, regardless of which branches a particular pixel takes.

For DXBC shaders, `ps->sample_identity(i)` checks the resource operand
of the zero-based i-th Texture2D sample, in the same order as
`ps->sample_after_discard(0, i)`. It returns 1 for an explicit xyzw
swizzle, 0 for a different swizzle and -1 if the sample or operand
information is unavailable. DXIL and SPIR-V return -1. Test for an
explicit result when a channel permutation distinguishes two materials.

For shaders with varying register numbers, a destination can use a slot
expression. This rule checks the dimension of the first accessed texture.

```ini
[TextureLayoutSampled]
match = ps->srv_dimension(ps->srv_sampled(0)) == 4
ps-t[ps->srv_sampled(0)] = diffuse
```

Layout expressions resolve against the draw before binding any replacements.
Each result must be an integer from 0 to 127. Here a missing sample (-1)
invalidates the rule. In contrast, a material's individual `diffuse_slot = -1`
omits just the diffuse role.

An unknown layout, duplicate destination within a rule, missing required
slot or unmatched pass prevents application. A material can use either
`layout` or individual `_slot` expressions. The layout also gates effects.
While its texture bindings are active, a separate `material_effects`
command with the same layout and shader uses the pass selected before
texture replacement. Clearing the textures or ending the draw releases
that selection.

The [ZZMI profile](ZZMI.ini) covers observed one- and four-output character
passes. It uses constant buffer shapes and the order of distinct texture
accesses. The engine pass maps `char_fx0` to two slots and `char_fx1` to
the detail map. These rules only replace textures. A shared emission source
requires a separate, verified color input.

The [WWMI profile](WWMI.ini) uses filter 1718.1 for supported main,
eye, textured outline, transparent and single-output passes. It uses
texture formats, mip counts and dimensions for the main pass and shader
declarations and sample order for the other groups. The transparent rule
covers the first three maps. Some single-output variants need the DXBC
channel order. A single-output variant uses `ps-bias1` and `ps-bias3` for
lightmap and diffuse reads of the same register. Supplemental DXBC rules
route `cutout_map` and `special` only on recognized character passes.
They preserve reads of the same slot outside the selected instructions.
Shadow passes, glow attachments and unrecognized variants require
separate verification. Keep the original mod and RabbitFX if a required
sample is missing after conversion. Check the result again after game updates.

The [EFMI profile](EFMI.ini) selects observed indexed instanced character
draws (`DRAW_TYPE == 4`). It distinguishes two-output main passes (1718.1)
from one- and five-output shadow passes (1718.2) by buffer sizes, sample
order and discard instructions. It covers diffuse, lightmap, normal,
rain and discard maps where the corresponding roles can be identified.
The order of lookups relative to clipping distinguishes variants that
share the same biased sample sequence. Unknown layouts keep the original
textures. Retain the original INI and RabbitFX for unsupported passes.
Check the result on the target backend, particularly after shader updates.

## Pixel effects

| Field | Meaning |
| --- | --- |
| `color_mask` | Adjust the selected texture sample's RGB where the mask's red channel is nonzero |
| `cutout` | Discard when mask alpha is below `cutout_threshold` (default 1, range 0 to 1) |
| `emission` | For nonzero alpha, use map RGB times map alpha and brightness |
| `emission_blend` | 0 replaces RGB (default), 1 takes the maximum per channel, 2 adds to the original RGB |
| `brightness` | Emission intensity, default 1 |
| `bloom_scale` | Optional override for the bloom coefficient, evaluated once per material binding |
| `emission_r`, `emission_g`, `emission_b` | Independent multipliers applied to the emission channels, default 1 |
| `hue` | Hue rotation in degrees, default 0 |
| `saturation`, `value` | Additive HSV offsets in percentage points, default 0 |
| `interpolate` | Multiplier for the three HSV offsets, default 1 |

The numeric fields accept expressions. HSV adjustment precedes the channel
multipliers and brightness. It clamps value to 0–1 and saturation to a
minimum of zero. The shader omits this calculation when no material declares
an HSV offset. The primary alpha and all unselected targets are preserved.
Install the material before starting the game to include shaders
created at startup. Texture-only configs do not install pixel effects.

The built-in shader patches wrap UVs and read mip 0 without filtering.
For a different game layout, set the following options in the importer's
`d3dx.ini`. These settings apply to all materials in the profile.

```ini
[Rendering]
material_uv = -1
material_slot = 90
material_target = 0
material_bloom_target = -1
material_color_sample = 0
```

The default `material_uv = -1` resolves the xy components of the floating
point TEXCOORD0 input from each D3D pixel shader's signature. This works
even if the compiler moves the input between registers. On Vulkan the
default selects location 0. A missing compatible input leaves the shader
unchanged. DXBC accepts linear, sample and centroid interpolation.

To override the default, `material_uv = N` for N from 0 to 30 reads xy of
D3D input register v(N+1) or Vulkan location N. Check the input register
or location in the shader. The register can differ from the TEXCOORD index.
Vulkan accepts float2 and float4 inputs.
`material_slot` accepts 2–127. The DLL allocates pixel SRVs downwards from
this slot for the enabled effects, skipping the IniParams register and
texture slots declared by pixel ShaderRegex groups.
IniParams must be enabled. A conflict with a declared game texture or
an existing command-list binding prevents that material from applying.
`material_target` selects the primary color output from 0 to 7. Select the
target that stores linear color for this profile. DXBC emission expects one
return and full float4 output declarations. DXIL expects a single write per
primary RGB channel and per bloom RGBA channel. Vulkan expects float4 stores
at the selected locations. Unsupported shaders may retain the original output.
Verify UVs, auxiliary passes, alpha edges and bloom in the target game.

### Masked color adjustment

```ini
[MaterialRecolor]
color_mask = ResourceMask
hue = 120
interpolate = $weight

[CommandListRecolor]
material_color = MaterialRecolor
drawindexed = auto
material_color = null
```

Declare at least one of `hue`, `saturation` or `value`. The mask tests red
independently of alpha. The adjustment changes the sampled RGB before the
shader uses it, preserving sample alpha. A zero offset leaves the original
sample unchanged. A single material containing both `color_mask` and
`emission` shares the HSV settings. Use separate `material_color` and
`material_effects` commands for independent settings.

`material_color_sample` selects a zero-based ordinary floating-point sample
instruction (0–31, default 0) in the original shader. Repeated samples count
separately. Texture loads and samples inserted by ShaderRegex groups do not
count. The index is independent of the texture slot.
Check the shader for the intended diffuse sample before enabling this effect.
DXBC requires a Texture2D sample writing RGB to a temporary register.
DXIL requires separate extractions of all three RGB channels. Vulkan supports
float4 implicit and explicit LOD samples. A missing or unsupported sample can
leave the shader unchanged. The mask uses the configured material UV, which
may differ from the sampled texture's coordinates.

### Two color outputs

Enable `material_bloom_target` only when the game uses a separate bloom
attachment with this encoding. For example, a pass with color at target 0
and bloom at target 1 can use the following settings.

```ini
[Rendering]
material_target = 0
material_bloom_target = 1
```

The bloom target must be different from the primary target. The default
`-1` disables the second output and its extra IniParams row. With bloom
enabled, the shader must declare both outputs for emission to apply.
Cutout remains independent. Selecting the wrong attachment can corrupt
other information in a deferred renderer, such as normals and motion.

Both outputs share one emission sample and one HSV calculation. Let
`C` be the adjusted RGB multiplied by map alpha and the channel multipliers,
and `B` the brightness. The default coefficient `S = 1 + exp2(-0.138346 * B)`
matches the ZZMI RabbitFX soft cap. A material can set `bloom_scale` to
replace this curve. Before blending, primary RGB is `C * B`, bloom RGB is
`C * S` and bloom alpha is `B * S`. Maximum and additive blending include
the bloom alpha. A zero map alpha preserves both original outputs.

D3D12 (DXBC and DXIL) and Vulkan select the pixel shader variant from
the effect and sample override views still bound by Material at draw time.
A later explicit assignment of a different view disables the corresponding
patch for that draw. Ordinary texture replacements need no Material shader
variant. Independent ShaderRegex patches keep their own matching rules.
The first use of each distinct combination may require compilation.
Vulkan builds variants asynchronously and can draw the original shader
while a variant is pending.

On Vulkan, emission texture fetches and HSV calculations are conditional
on the draw's enable flag. D3D12 DXIL uses the same optimization on shaders
without phi or alloca instructions. Shaders with these instructions use
predicated output selection to preserve their original control flow.

### Sharing emission across draws

Capture a color in a producer draw and read it in one or more later
draws on the same rendering context. Each source has its own state.
The following example uses the second float4 of pixel constant buffer 0.
The slot and vector are examples. Verify both against the producer shader.

```ini
[EmissionSourceLight]
constant = ps-cb0
vector = 1
brightness = 1
response = 1
damping = 1

[CommandListProducer]
capture_emission = EmissionSourceLight

[MaterialLamp]
emission = ResourceLampMask
emission_source = EmissionSourceLight
sync_brightness_only = 0

[CommandListConsumer]
material_effects = MaterialLamp

[CommandListReset]
clear_emission = EmissionSourceLight
```

For an INI-driven light, replace both `constant` and `vector` with three
expressions named `red`, `green` and `blue`. RGB values must be finite
and nonnegative. The source accepts a `condition`, HSV adjustments,
`interpolate` and a nonnegative `brightness`. The length of RGB times
brightness gives the intensity. HSV adjustments operate on the normalized
color. Each successful capture interpolates the previous color and
intensity toward the new values by `response`, then multiplies intensity
by `damping`. Both factors range from 0 to 1 and default to 1. They operate
per capture. They cannot reproduce the order of writes by individual pixels.

By default, the material uses the captured RGB, scales its largest channel
down to 1 if necessary and keeps the map alpha. For blend modes 1 and 2,
it takes the higher of map and source RGB per channel before applying the
material's HSV adjustment and output blending. Use `sync_brightness_only = 1`
to keep the map RGB. With material brightness 1, the captured intensity
controls the gain. Other brightness values use the RabbitFX logarithmic
intensity curve. An empty or black source suppresses emission only.

`material_effects = null` restores the draw's bindings. The captured color
survives until the next successful capture, a configuration reload, or
`clear_emission`. Use `expire_emission` to clear a source when neither the
current nor previous frame has a capture or pending read. A failed lookup
leaves the previous sample intact.

D3D12 reads CPU-accessible upload buffers. Vulkan uses mapped memory and
applies the descriptor's dynamic offset. Both check the shader's declared
range. D3D11 immediate contexts queue one staging copy per source per
frame for buffers up to 64 KiB. A later capture reads a completed copy
without waiting. The first capture has no result and a busy GPU can
increase the delay. Deferred contexts cannot capture a D3D11 constant.

## RabbitFX compatibility

The DLL can resolve existing RabbitFX calls at startup and on F10 without
editing mod files or running Python. Keep the original mod INIs. No profile
file is required with a recognized Core. These are the defaults in `d3dx.ini`:

```ini
[Rendering]
rabbitfx_compatibility = auto
material_profile = auto
```

| Setting | Behavior |
| --- | --- |
| `auto` | Translate supported calls after includes are resolved and before resources, commands and ShaderRegex groups are registered. |
| `audit` | Report eligibility to the info log, leaving the original commands active. An original provider is needed to render its calls. |
| `off` | Skip compatibility processing, including the virtual namespace. Explicit native materials still work. |

Automatic profile selection recognizes the active `ZZMIv1`, `WWMIv1` and
`EFMIv1` Core namespaces and reviewed RabbitFX packages. Multiple conflicting
signals prevent activation. Set `material_profile` to `ZZMI`, `WWMI` or
`EFMI` to choose explicitly. The optional `generic` setting uses the
default texture heuristics below for mods without a provider. It has no
game-specific pass mapping. An enabled `TextureLayout\<game>_Materials\Character`
section overrides the corresponding built-in layout. Check its rules and
filter indices when updating it.

When the RabbitFX namespace is absent, the loader supplies the required
resources, parameters and entry points in memory. With an installed provider,
the loader checks the contents of the provider INI before substituting
commands and removing the corresponding legacy material ShaderRegex groups.
The reviewed files are ZZMI 7.9 and 7.10, WWMI 8.5 and the tested DX11+DX12
package, and EFMI 2.8 and the tested Vulkan package. The file check ignores
a UTF-8 BOM and CRLF differences. Other edits, even to comments, can require
revalidation. Independent auxiliary sections of a recognized provider can
remain active. No provider files are renamed or written.

Supported calls include `SetTextures`, WWMI `SetTexturesDX12`, EFMI
`SetTexturesVulkan`, `Run`, `ColorShift`, `Clear`, `ClearTSR`, `Clean`
and `CleanTextures`. When all texture selections are immediate references
followed by ordinary SetTextures calls, the loader can bind the materials
directly. Conditional selection, shared command lists and cross-file references
use the same resources until SetTextures consumes them. The API-specific
helpers retain the selection. Reads of `vk_diffuse`, `vk_lightmap` and
`vk_normalmap` refer to the current material binding. Comparisons such as
`ps == $\RabbitFX\RabbitFXMain` and `ps != $\RabbitFX\RabbitFXShadow`
use the selected layout, including inside compound `if` and `elif`
conditions. The corresponding numeric filters are translated
only within consumer namespaces. Avoid reusing those filter values for
unrelated comparisons there.

An unknown or duplicated provider, unsupported shared reference (including
ERun and custom FXBuffer flows), or unresolved profile keeps the original
configuration. The decision covers the shared namespace because legacy
shader groups affect multiple mods. Without a provider, unsupported references
still require the original RabbitFX. Check the `RabbitFX:` entries in the
info log before removing a provider. Activation verifies the command
interface only. It cannot guarantee matching shader variants or identical
game-specific shadows, glow, menu state or other effects. Use `off` and the
original provider to compare the same scene.

## Migrating RabbitFX

Run from the repository root with Python 3.12 or later. The script imports
`tools/harness/cpu/ini.py` to read the INI in command order.

```powershell
python -B tools/migrate_rabbitfx.py "C:\Mods\Example"
python -B tools/migrate_rabbitfx.py --summary "C:\Mods\Example"
python -B tools/migrate_rabbitfx.py --apply "C:\Mods\Example"
```

The default prints a unified diff. `--summary` suppresses the diff.
`--apply` groups files in one directory that share an explicit namespace,
including separate files that apply and clear an effect. It writes sibling
`.ini.bak` files before replacing the originals. A conversion error or
existing backup prevents replacement of that group. If writing fails, the
converter attempts to restore earlier replacements while preserving any
concurrent edits. Restore manually by copying the backup over
the converted INI. Directory scans ignore names starting with `DISABLED`.
A skipped file gives exit status 1, even if other files were converted.

The converter maps `SetTextures`, `Run` and `ColorShift` separately. It supports direct
resource references, conditional resource selection, GlowMap, brightness,
HSV adjustments, interpolation, BLENDMODE and FXMap alpha cutout.
When a branch selects only one of GlowMap and FXMap, `Run` applies
the available effect. If a conditional `Run` is skipped, a later `Run` can
consume the selected maps and parameters in another command list or sibling
INI in the same namespace. The converter skips groups that combine this
shared selection with `ERun`. Only an executed `SetTextures` consumes the
texture selection.
Direct `SetTexturesDX12` and `SetTexturesVulkan` calls preserve the selected
resources across calls. The regular `SetTextures` entry point consumes
and clears the selection. Supply a matching layout or explicit slots for
every selected role when converting a direct `SetTexturesDX12` call.
The direct Vulkan helper accepts diffuse, lightmap and normal textures.
With automatic selection it requires the first sampled texture to belong
to descriptor set 1. An explicit layout or slot mapping replaces this rule.
Groups with missing or unsupported helper inputs are left unchanged.

For `ColorShift`, FXMap supplies the red mask and the HSV parameters apply
to the selected sample. Verify the sample index and mask boundaries. The
native mask lookup does not reproduce a texel offset or filtered fallback.
Nonzero BLENDMODE selects the per-channel maximum. DiscardMap and CutoutMap
are passed to the game's own shader as `discard_map` and `cutout_map`.
Their channels and thresholds depend on that shader.
Use a verified destination for ambiguous roles, for example
`--slot "material_map=ps->srv_sampled(3)"` when that shader reads the
material map fourth. Slot options apply to all selected files.

For a shared profile, pass the path to its INI. This example previews
conversion against the supplied WWMI and ZZMI layouts.

```powershell
python -B tools/migrate_rabbitfx.py --layout docs/ini-language-extensions/materials/WWMI.ini --pass RabbitFXID=1718.1 "C:\Mods\Example"
python -B tools/migrate_rabbitfx.py --layout docs/ini-language-extensions/materials/ZZMI.ini "C:\Mods\Example"
```

The profile needs an explicit namespace and a single `TextureLayout`
section. The converter checks that each referenced texture role appears
in at least one rule. This includes supplemental mappings and does not
prove a particular shader will match. It leaves groups with unsupported
roles unchanged.
The converted INIs refer to the layout by name. Keep a copy of the
profile INI in an enabled mod directory. The converter does not install it.
Use `--layout` and `--slot` separately.

For EFMI character mods, the following command previews pass checks and
texture assignments together.

```powershell
python -B tools/migrate_rabbitfx.py --layout docs/ini-language-extensions/materials/EFMI.ini --pass RabbitFXMain=1718.1 --pass RabbitFXShadow=1718.2 "C:\Mods\Example"
```

Each `--pass NAME=INDEX` requires an explicit matching `filter_index`
in the layout. It rewrites leading `if` and `elif` comparisons such as
`ps == $\RabbitFX\RabbitFXMain` and `ps != 1718.2` to query this layout.
A following `&&` or `||` condition is preserved. Numeric comparisons also
apply to sibling INIs in the same directory and explicit namespace as a
RabbitFX consumer. Check numeric comparisons
in the preview since the same index could be used by another shader filter.
Other numbers are left as written.

To limit the generated materials to selected passes, supply
`--condition 'ps->cb_size(1) == 4'` after confirming that the pass uses
that constant buffer size. A profile can calculate the destinations in an
existing command list immediately before each texture binding. For example,
the following PowerShell invocation uses a profile that sets four globals.
It can set a slot to `-1` for a texture absent from this pass.

```powershell
python -B tools/migrate_rabbitfx.py 'C:\Mods\Example' `
    --prepare 'CommandList\Surface\Resolve' `
    --slot 'diffuse=$\Surface\diffuse' --slot 'normal=$\Surface\normal' `
    --slot 'lightmap=$\Surface\light' --slot 'material_map=$\Surface\material'
```

The converter assumes that the named command list and variables are defined
by the profile. Use `--prepare` only with a resolver that sets every requested
slot on each call. The command runs before the material condition is tested.

The following example covers two layouts observed in WWMI D3D12 draws.
Use it only on a verified character pass. A constant buffer size alone cannot
identify that pass. The first branch expects BC7, BC3, R8_UNORM and BC7 in
order. The second expects BC1 and BC7. The resolver deliberately leaves
unrecognized textures unchanged. Other passes, LODs and masks need their
own rules. The format ranges include typeless, UNORM and sRGB views.

```ini
namespace = Surface

[Constants]
global $diffuse = -1
global $normal = -1
global $light = -1
global $material = -1

[CommandListResolve]
$diffuse = -1
$normal = -1
$light = -1
$material = -1
if ps->cb_size(1) == 4
    local $a = ps-t0->format
    local $b = ps-t1->format
    if $a >= 97 && $a <= 99 && $b >= 76 && $b <= 78 && ps-t2->format == 61 && ps-t3->format >= 97 && ps-t3->format <= 99
        $normal = 0
        $light = 1
        $material = 2
        $diffuse = 3
    elif $a >= 70 && $a <= 72 && $b >= 97 && $b <= 99 && ps->srv_dimension(2) < 0
        $light = 0
        $diffuse = 1
    endif
endif
```

When a group contains `SetTextures`, reads of `vk_diffuse`, `vk_lightmap`
and `vk_normalmap` use the corresponding active material slots. These reads
do not carry a previous draw's stale slot into a new draw. Explicit variable
overrides take precedence. Texture assignments can be made in a separate
command list or a sibling INI in the same namespace. In this case the converter
retains the selected resources until `SetTextures` consumes and clears them.
Convert the entire group together.

For mods that read a RabbitFX variable in an `if`, `elif` or a dynamic
`ps-t[$variable]` destination, supply an existing equivalent variable with
`--variable 'vk_diffuse=$\Surface\diffuse'`. Verify that the profile sets it
before the read. This option only renames references. It cannot reproduce
the shader filter that assigned a value to the old variable.

For an older mod that assigns an effect map directly to a pixel shader
slot before `Run`, use `--source emission=ps-t17` or
`--source cutout=ps-t18` only after checking the role of that slot.
These examples consume the selected assignments and redirect them to the
material. Limit each invocation to files with the verified layout.

For a direct shared FX buffer, specify the buffer resource and the RGB
input of the producer. This example previews a file that binds its glow
map to t17 and stores its color in the second float4 of b0.

```powershell
python -B tools/migrate_rabbitfx.py --source emission=ps-t17 --fx-buffer 'ResourceFXBuffer=ps-cb0[1]' "C:\Mods\Example\Textures.ini"
```

This option requires a matching `ERun` producer and `Run` consumer in
one file. It recognizes direct pixel UAV assignments or `SetFXBuffer`,
a copy of RabbitFX's initial FXBuffer, `syncBrightnessOnly` and a direct
`UpdateFXBuffer`. The latter expires the source based on capture history
and ends the binding. The converter rejects conditional buffer binding
sequences it cannot follow. It cannot infer a pixel shader's intermediate
color, change its original effect pass or reproduce its per-pixel UAV
writes. Use the option only when the chosen constant is the intended
input and the per-capture behavior is acceptable.

Keep RabbitFX installed for files that still call it. Unrecognized calls,
unresolved sources and effect parameters spanning sections skip the group.
Preview and test on a copy of the mod first.
Without a profile, the converter does not infer pass filters. It cannot infer color buffers,
shadow behavior, menu switches, bloom target selection or extra FXMap channels.

For rendering checks see the [shader-scope harness](../../../tools/harness/shader-scope/README.md).
