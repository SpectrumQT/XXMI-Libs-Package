# Native material compatibility across game updates

Design proposal for the explicit [material commands](ini-language-extensions/materials/README.md).
The starting point is the working tree based on `3e6e60b1`. No new INI
syntax or runtime behavior is available yet.

## Decision

Add a deterministic, shared data-flow analysis to the existing shader
pipeline. Use it to relocate a **known material role** in a new shader
when the operations that establish its use remain equivalent. Keep the
existing DXBC, DXIL and SPIR-V patch emitters and binding code.

The initial target is a mod that already calls `material` on the correct
draw. A game update can change which mesh triggers a command, how a later
pass interprets a buffer, or which provider command a mod calls. Those
dependencies remain outside this analysis. [Provider translation](unified-shader.md)
continues to execute its original rules. It does not opt a mod into this path.

## What establishes a role

The first version supports an opt-in layout with a verified reference
draw. An offline tool takes the original shader, the pass description
and an author-confirmed mapping of roles to sample sites. It extracts a
small, versioned description of the required data flows for each role.
Review the reference with distinct replacement textures and attachment
readbacks before shipping the description with the layout. The same
layout can serve multiple materials. Updating a game must never silently
replace the reference with the last inferred result.

The extractor and runtime share the same C++ graph builder. For a labeled
lookup, record the paths from its result components to the required
outputs and predicates, the coordinate source, and the types and sources
of side inputs along those paths. Represent texture registers as local
symbols and preserve equality between repeated uses. Keep the concrete
binding and instruction index only in the current shader's lookup table.
Match the recorded paths against the new graph, then check for additional
uses that would also change. No whole-shader similarity threshold is
needed. A new unrelated lookup can coexist with the recorded paths.

For example, the reference labels a sample as base color. Its RGB is
multiplied by a tint and written to the agreed linear color output. Its
alpha feeds a discard test. After an update a mask is sampled first and
the color texture moves from t0 to t6. The resolver follows both uses and
selects t6 if that sample alone satisfies the description. Two equivalent
color layers, or a missing alpha path, leave the role unresolved. A
similar texture format or a higher candidate score cannot settle the tie.

The reference supplies the meaning of the output. A float4 store alone
cannot identify linear color, packed material data or bloom. The initial
version fixes the output contract for each supported pass. Require
explicit verification of attachment use and encoding before moving an
effect to another target. An unchanged shader with changed downstream
interpretation is a real limit of local analysis.

## Execution and ownership

| Step | Owner | Result and lifetime |
| --- | --- | --- |
| Load | [Material.cpp](../DirectX11/Material.cpp) | Compile the opt-in layout into typed role requirements and pass conditions. Preserve explicit slot expressions and existing layout behavior. Keep legacy automatic policies unchanged on existing configs. |
| Analyze | Backend shader readers | Build immutable facts for the original shader and entry point, before provider edits. A worker owns intermediate graphs. Retain only the summaries and site identifiers needed for matching. |
| Resolve | Shared material resolver | Match each required role to a unique eligible site and validate the assignments together. Produce a plan containing physical bindings, per-sample edits, UV sources, output lanes and dynamic checks, or a rejection reason. |
| Specialize | Existing shader patch pipeline | Validate and emit any required edits for the plan. Publish the compiled variant and its binding requirements together. Texture-only plans need no injected code when a whole binding is safe. |
| Draw | `Material::resolve` and `MaterialCommand::run` | Check the live pass, resources and plan generation. Resolve replacement views before applying the command. Preserve existing restoration, nested draws, explicit overrides and callbacks. |

### Analyze original shader values

Extend [ShaderBindings](../DirectX11/ShaderRegex.h) with access to a
separate optional analysis result. Keep the original sample numbering
used by INI queries. Give each lookup a distinct identity even when
several share the same texture and sampler.

* For DXBC, extend [ByteCodeReader.cpp](../DirectX11/ByteCodeReader.cpp)
  to track the last definition of each register component, including
  write masks and swizzles. Reject an unresolved merge on a required path.
* For DXIL, reuse [PipelineRegistry.cpp](../DirectX11/dx12/PipelineRegistry.cpp)
  and the sample and output information in [DxilPatch.cpp](../DirectX11/dx12/DxilPatch.cpp).
  Track SSA values through component extraction and supported arithmetic.
* For SPIR-V, extend [Spirv.cpp](../DirectX11/vk/Spirv.cpp) and reuse
  [SpirvPatch.cpp](../DirectX11/vk/SpirvPatch.cpp) sample analysis.
  Preserve descriptor set, binding, entry point and component identity
  through loads, vector operations and stores.

Use a bounded, component-level definition/use graph. Start at output
writes, discard conditions and coordinates of the requested samples.
Walk backwards once per reachable value with memoization. Track other
consumers before replacing an entire binding. Version one follows only
copies, swizzles, constant components, simple arithmetic and comparisons
with known operand types. Preserve operand order, precision, channel
masks, sampler method and control dependencies. Ignore register names
and unrelated instruction order. Unknown operations, unresolved resource
indices, loops or graph budget exhaustion on a required path return
unknown. Never turn a truncated analysis into a unique match.

Intern structural descriptions and compare the underlying fields after
a hash hit. Reuse [SampleKey and SampleContext](../DirectX11/ShaderPatch.h)
where representable. Keep the analysis separate from `ShaderPatch::Value`,
which describes code to emit. Provider candidate scores can inform
diagnostics but do not authorize a material edit.

### Resolve and apply

1. Check shader declarations during analysis. At draw time check the
   remaining pass conditions against live pipeline state, including
   attachment formats, active write masks and any required depth or blend
   conditions. Missing required evidence rejects the pass.
2. Apply explicit constraints first. Index candidates by their verified
   use and compare only compatible candidates. Require one match per
   required role. Reject conflicts between roles. Permit a missing optional
   texture under the existing material rules. Never fall back to sample
   order after an ambiguous semantic match.
3. Replace a whole view only if all its reads permit the replacement.
   For a shared view, use an existing per-sample patch only when the
   exact original site can be represented and verified. Otherwise reject
   that command. A provider rewrite that changes the selected site must
   invalidate the plan unless composition preserves its identity.
4. Keep configuration-time parameter and slot reservation in
   `RegisterMaterialEffects`. Resolve shader-specific values into a
   private `PixelMapPatch` before emission. Never mutate the shared group.
   Verify UV source, target channels, reserved slots and the accepted
   patch set before enabling the corresponding parameters.
5. Preserve the existing command boundary. A rejected `material` leaves
   the requested parts cleared after restoration. A rejected
   `material_effects` leaves independent texture bindings alone. Do not
   apply half a required plan or try a runner-up after emission fails.

### Cache and diagnostics

Use original bytecode identity, backend, entry point and analysis version
for static facts. Include the layout revision, pass requirements and
configuration generation in plan reuse. Include every code-affecting
selection in the backend variant key, including site, UV, channels and
provider composition. Keep resource pointers and live values out of
persisted plans. F10 replaces dependent plans and discards stale worker
results. A new shader must pass analysis even if its layout is familiar.

Cache static failures. A missing live view or pending compilation affects
only that draw. Do not permanently reject the shader. On a warm draw,
check only recorded dynamic dependencies and perform the usual bindings.
With diagnostics enabled, report the selected site or first reason for
rejection once per distinct decision. Measure cold analysis time, retained
bytes, variant count and warm CPU time against the existing path.

## Delivery and acceptance

Extend the [material harness](../tools/harness/shader-scope/README.md)
with paired shaders and known pixel values. Run the same cases on all
three backends. Keep existing material and provider checks passing.

| Stage | Change | Required observation |
| --- | --- | --- |
| 1 | Extract references and run the resolver without applying changes. | Compare with labeled draws including depth, shadow and unrelated draws. Report correct, incorrect and unresolved assignments separately. |
| 2 | Enable opt-in whole-view replacement for verified color roles. | Move slots, rename registers, insert a prior mask lookup and reorder independent reads. The intended pixels match the reference. Ambiguous layers and unsupported reads retain the baseline image. |
| 3 | Add per-sample replacement, verified normal decoding, UV selection, color adjustment and cutout. | Only the chosen read changes on a shared binding. Verify mask edges, UV transforms, provider ordering, nested restoration and the next unmodified draw. |
| 4 | Enable emission and bloom for verified output contracts. | Read every attachment. Verify color, alpha and bloom independently. Reject changed output layouts, slot collisions and unsupported control flow without leaking state. |
| 5 | Replay before/after game captures with a frozen reference. | Record coverage and false assignments per API and pass, cold and warm cache behavior, F10 during compilation and the cost of rejected draws. Block rollout on any observed wrong assignment. |

Synthetic pairs demonstrate the supported transformations. A claim about
a particular game update requires both versions of that game's draws,
including original shaders, pipeline state, bound views and independently
verified output images. Track changes to mod draw hashes separately.
