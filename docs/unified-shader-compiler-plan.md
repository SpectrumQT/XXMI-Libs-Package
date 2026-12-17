# Unified shader compiler and draw execution plan

The initial source review covers the working tree on `feat/unified-shader-compatibility` based on `3e6902fa`. The [compatibility guide](unified-shader.md) describes current behavior.

## Implementation status

Both backends index the rules, retain shader eligibility and reuse the base and last material variant. Vulkan builds the material-specific candidate list once per worker request. D3D12 filters preparation requests using stage availability and known base eligibility. Both shims cache the callback difference for the last pair of validated results. The configuration owns the decision lifetime. The backend caches still own the compiled programs and handle retries.

The existing bounded preparation queues and first-use behavior remain in place. Scheduling additional combinations requires evidence of recurring first-use delays on the same workload. The implementation does not predict combinations or broaden draw batching. The observations below describe the starting point.

## Decision

Compile rules at configuration load, specialize them when a game shader becomes known, and generate native variants on demand. A repeated draw with the same valid inputs should only check dynamic dependencies, run the required commands and bind the selected result. A pipeline proven ineligible for patches should incur no patch lookup. Its ordinary mod commands must still run.

Keep the original DX11 providers and the existing typed operations in [ShaderPatch.h](../DirectX11/ShaderPatch.h). Use the same selection and callback semantics for native backend rules, translated rules and explicit material commands. Keep DXIL and SPIR-V validation, pipeline creation and descriptor ownership in their respective backends. No provider name, game, shader hash or fixed slot determines eligibility.

## Evidence and limits

* The loader already classifies replacements. [Material.cpp](../DirectX11/Material.cpp) already compiles and caches some layout predicates. [DxilPatch.cpp](../DirectX11/dx12/DxilPatch.cpp) uses a cache and per-entry initialization. [VkDrawPath.cpp](../DirectX11/vk/VkDrawPath.cpp) queues work for missing programs. Heavy inference is not a per-draw operation on a warm hit.
* In the Vulkan patch worker, a disk lookup calls `SpirvPatchGroupsKey`. On a miss, `SpirvPatchShader` calls [the same candidate builder](../DirectX11/vk/SpirvPatch.cpp) again. A zero groups key can mean an uncacheable raw UAV write even when the list is nonempty. The duplicate work occurs on a worker.
* Vulkan's stage-wide `patching.always` includes translated, projected and inferred groups. It can lead to program lookups for unrelated shaders on the mod draw path. D3D12 already records base patch stages, but material variants can still require a map lookup under a mutex. Callback selection and the later binding step can each inspect the same material state. The commands in between can change it.
* The local RC3 replay inventory contained 730 distinct inputs across the three profiles. ZZMI had 26 patched inputs out of 229, WWMI 19 out of 170, EFMI 224 out of 331. These counts describe a selected shader corpus. They do not establish eligibility for other bindings, draw frequencies or costs. The [earlier pipeline study](shader-pipeline-plan.ko.md) also found speculative Vulkan preparation built unused variants. Avoid enumerating slot combinations or compiling every candidate.
* Perf1 and Perf2 both include the translator. The Vulkan index-only control slowed down in two sets of paired runs, while two cases with redundant buffer checks improved. Treat the index filter as a separate regression candidate. Measure it with no replacement rule before attributing any cost to translation.

## Ownership and execution

| Lifetime | Work and output | Invalidation |
| --- | --- | --- |
| Configuration | Build ordered stage lists from the finalized regex groups, projections, providers and material registration. Record group IDs, resource requirements, dynamic predicates and callback references. | Reload replaces the generation. IDs and command references belong to that generation. |
| Game shader | Use stage, entry point, declarations, reflection and relevant configuration to reject impossible candidates. Keep an ordered list with unresolved tests, required bindings and alias dependencies. | Shader identity, entry point, configuration or a changed link invalidates the affected decision. |
| Native variant | Resolve the relevant material combination, emit and validate the patch, and retain the result, binding requirements and matched groups. Keep pipeline compatibility separate from shader eligibility. | Preserve existing shader cache identities, compiler versions, layout compatibility and cached binary retry rules. |
| Draw or mod draw batch | Read only required live state. Select a ready variant or use the existing miss path. Run pre commands, revalidate affected inputs, issue or skip the draw and run post commands in the existing scope. | Resource writes, unbinds, restored state, variable changes and callbacks can invalidate selection within a draw. |

### Rules for specialization

1. Unknown inputs retain the existing check. An unconditional patch may require no texture. A base variant with no match can have a matching alias variant. A pipeline can require callbacks without emitting a replacement shader, or a replacement shader without callbacks. Track those decisions independently.
2. Reuse `ShaderRegexGroup`, `SpirvGroupMatches`, DXIL declaration checks and `TextureLayoutGroup::compile`. Preserve the backend's candidate order, including provider expansion, original ordinals and DXIL's explicit and inferred partitions. Preserve INI execution order separately. Do not duplicate rule interpretation in a second classifier.
3. Keep exact `MaterialSlots` identity initially. Include alias source, destination and lane. Discard an input from a key only after proving that it cannot affect matching, code generation, required bindings or callbacks. Never identify a variant by a shader hash alone.
4. Cache the ordered callback difference between the validated variant and its base once both outcomes are known. Retain existing filter priority, nested draws, skip behavior and pre/post restoration. A callback can change inputs to the later patch selection. If no reliable change signal exists, reread those inputs. Preserve the batching guard in `CommandProgram::try_draw_batch` until exact callback absence is proven for the entire batch.
5. Reuse compiled decisions across draws. Keep actual views, descriptor writes, buffer values, offsets and frame parameters live. [D3D12 volatile descriptors](https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1) and [Vulkan descriptor updates after binding](https://docs.vulkan.org/spec/latest/chapters/descriptorsets.html#VkDescriptorBindingFlagBits) preclude assuming that unchanged table or set handles guarantee unchanged contents.
6. Keep pending, ready, proven no match and failure distinct. An empty variant candidate list is a negative result for that key. A queue rejection, validation failure or unavailable layout is not. Keep the current fallback, retry and wait behavior until separately tested. Workers may publish validated data for their generation. The shim owns live command links. Stale results must never attach to a new configuration.

## Implementation order

### 1. Establish comparable measurements

Use three pinned binaries where applicable. Compare master and the branch on shared behavior, then compare the same branch before and after each change on the full translation workload. Record build hashes, compiler options, provider settings and cache state. A master run that lacks an effect is useful for estimating total feature cost but cannot isolate translator overhead. For such cases use the branch with equivalent direct bindings as the rendering control and require matching output.

Run separate workloads for no provider, an installed provider with unrelated draws, a matching shader with inactive inputs, repeated matching draws, alternating bindings on the same pipeline, and cold first use or reload. Include an index-only Vulkan control with no patch groups. Compare Perf1 and Perf2 there, then isolate the filter change on identical sources if the regression persists.

Use [ShaderStats](../DirectX11/ShaderStats.h) with `shader_cache_stats` in diagnostic runs. Record deltas after warmup. Add opt-in counts for candidate enumeration, per-shader rejection, patch map probes, callback evaluation and selected variants. Count game draws and mod batches separately. Run timing passes without diagnostic counters, hash dumps or command detail logging. Use paired process runs with the [lockstep harness](../tools/harness/README.md), alternating order. Report median and tail CPU times, first-use waits, load time, peak memory and variant count separately. Repeat small differences under low contention.

### 2. Share candidate selection and reject impossible shaders

Start in the Vulkan worker. Build one ordered candidate list per request and pass it to both the disk key builder and the emitter. Test empty lists, cache hits, misses, non-cacheable groups, projections and original ordinals. Keep the disk format unchanged if the exact key and semantics are unchanged.

Then split invariant eligibility from material checks in both backends. Attach the result to existing shader or pipeline records for the active generation. Carry the eligible subset to the worker. Use it to avoid stage-wide Vulkan probes and unnecessary DXIL preparation or lookup. Skip only translation work. Preserve ordinary ShaderOverride, TextureOverride, hunting, analysis and skinning.

### 3. Reuse ready decisions

Keep a direct reference to the ready base result where lifetime permits. Use a bounded last-variant lookup for repeated combinations if map probes are material in step 1. Retain the existing backend caches as the authoritative owner. Invalidate on relink, retry, pipeline destruction and configuration change. Keep transient and pending results refreshable. Measure repeated and alternating combinations to catch collisions or thrashing.

### 4. Specialize callbacks and schedule first use selectively

Only prioritize callback differences if the counters show actual use. Do not hoist command execution. Preserve explicit material support and the existing D3D11 path. Use the D3D12 preparation queue and Vulkan worker for observed, expensive combinations if first-use waits remain significant. Bound work and memory, deduplicate requests, and discard obsolete jobs. Keep driver pipeline creation separate from translation as described in [Khronos pipeline management](https://docs.vulkan.org/samples/latest/samples/performance/pipeline_cache/README.html).

## Acceptance and stopping point

* A proven unrelated shader incurs zero patch map probes and patch jobs after classification. Repeating a ready key performs no rule enumeration, inference, compilation or new pipeline creation for an identical pipeline state. A Vulkan disk miss enumerates its candidates once.
* Preserve the [material and callback fixtures](../tools/harness/shader-scope/README.md), including negative controls, draw order, before/after state, occupied slots, switching aliases, F10, pending jobs and stale-cache retries. Compare matching groups and output on the same replay inputs. Unsupported edits must remain rejected.
* Compare CPU timings only for equivalent draws. A reproducible steady-state regression in an unaffected control blocks that optimization. Retain the baseline path if a proposed cache increases cost, causes unbounded growth or changes rendering.
* The first release candidate can stop after steps 1 and 2 if the checks pass and the measurements do not justify further changes. Changes to render-pass compatibility, simulation support and removal of explicit material commands are outside this plan.
