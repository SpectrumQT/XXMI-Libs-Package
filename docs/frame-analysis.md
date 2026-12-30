# Hunting and frame analysis on D3D12 and Vulkan

> [!NOTE]
> **[Fork extension](ini-language-extensions/README.md)** — Upstream XXMI provides hunting and frame analysis on D3D11. The fork extends these bindings to D3D12 and Vulkan. [Desktop-controlled captures](#desktop-controlled-captures) use the optional desktop channel.

Use the existing `[Hunting]` bindings. Enable hunting before starting the game so resources created at startup can participate in capture. On Vulkan this also lets the wrapper request transfer source usage on eligible buffers and images.

```ini
[Hunting]
hunting = 1
analyse_frame = VK_F8
analyse_directory = .\FrameAnalysis
analyse_options = dump_ib dump_vb dump_cb dump_tex buf txt dds
marking_mode = pink
marking_actions = asm mono_snapshot
```

Add `dump_rt` for color targets and writable shader resources, or `dump_depth` for depth. These options can produce a large amount of data per draw. Use `hold` for successive frames while the key is down. For a particular override, `analyse_options = dump_ib buf` selects binary indices for the next call. `dump = buf vb0` requests the currently bound vertex buffer separately. Both commands require an active analysis.

The capture directory contains `log.txt` and the requested files. The numeric prefix follows command recording order. Multiple queues can execute commands in a different order. A recorded indirect call describes the command that the CPU submitted. GPU-generated arguments and the individual draws they produce are not expanded. Mod draws are logged separately with the calling pipeline's shader hashes. Resource files describe bindings that the backend can resolve on the game command list.

## Capture location

On D3D11, D3D12 and Vulkan, `[Hunting] analyse_directory` sets the parent of each new capture. Missing and empty values default to `.\FrameAnalysis`. Relative paths use the DLL folder as their base. Use `.` to save beside the DLL or an absolute path such as `D:\Captures` to use another drive. Both slash styles work.

The first capture creates missing parent folders. A hotkey capture writes to `FrameAnalysis-YYYY-MM-DD-HHMMSS` under that parent. Desktop requests append a 16-digit hexadecimal ID. If the folder already exists or cannot be created, the capture fails. Existing captures stay in place.

On D3D11, `share_dupes` puts `FrameAnalysisDeduped` next to the capture folders so the shared files and their hard links are on the same volume. Each parent has its own shared files. Without this option, deduplicated files stay in the capture's `deduped` folder.

## Reading the results

* Index and vertex buffer names use the hashes available to hunting. Enable `track_region_hashes` under `[Rendering]` for meshes that share an allocation. A missing hash means the wrapper could not identify the data at that binding.
* Binary files contain the readable bound range. Indexed vertex text uses the largest referenced index to limit the number of vertices. Input elements are available when the pipeline layout was retained.
* The capture session reserves up to 512 MiB for readback pages and CPU snapshots per frame. GPU resources can outlive a frame until the corresponding command lists are reset or released. Reduce the selected bindings if the log reports that the budget was exceeded.
* D3D12 records copies on the game list when the resource state is known and the list permits copying. The log lists sampled textures copied at presentation separately. Those files can contain later writes to the texture. Output attachments require a valid state at the draw.
* Vulkan graphics copies require an inline render pass that can preserve and reload its attachments. Active queries, transient attachments, multiple subpasses, dynamic rendering and unsupported layouts can prevent a copy. Compute transfers run after dispatch. A transfer requires a readable resource and a known binding. The capture skips mutable descriptors and descriptor arrays when the element cannot be established safely.
* Image capture covers a single 2D subresource. Multisample resolve, complete mip chains, arrays, stencil data and arbitrary bindless indexing are outside this path. A depth file contains the depth plane.
* `mono_snapshot` saves the presented image as JPEG before the wrapper overlay when the back buffer is readable. Pink highlighting requires a compatible pixel shader variant. A pipeline whose creation data was retired can still be visited without rebuilding it.

## Desktop-controlled captures

Use a DLL advertising [HUNTING and ANALYSIS](desktop-channel.md#hunting-and-frame-analysis) with `[Desktop] channel=1`. Start with `[Hunting] hunting=1` for startup tracking. A D3D11 device created without a frame analysis context requires a restart. D3D12 and both Vulkan paths use the shared capture queue. Selection and Mark reuse the runtime hunting functions. Desktop Mark excludes clipboard and screenshot actions.

Start with a log-only frame to locate a shader or draw, then request just the relevant bindings. Desktop captures use the configured parent when both sides support the directory option. Otherwise they go directly into the importer folder. The limits cover capture attempts and readback reservations. Text formatting, deduplication, log files and existing driver allocations can make disk and memory use differ from the readback budget. Avoid captures during timing measurements.

The initial reply confirms recording has started. Wait through saving for GPU work, deferred hashes and log closure before opening files. D3D11 collects immediate-context draws. Binding availability on D3D12 and Vulkan depends on tracked views and descriptor layouts. A matching draw with a missing descriptor may produce a partial capture. Check the detail and log before interpreting missing files. A capture with no draws fails. Cancelling does not delete files already written.

### Pass metadata

Desktop captures include `passes.jsonl` when the runtime can record pass metadata. A log-only capture needs no image or buffer readback for this file. Saving includes the asynchronous metadata write. The normal analysis log remains usable if the file is missing or incomplete.

Version 1 starts with `{"version":1}`, followed by an INI dictionary, view definitions and draw records. Each view references a capture-local resource ID. Image views describe the slot, dimensions, DXGI format, sample count and subresource. Buffer views describe byte ranges. The IDs cannot be compared across captures or used as resource hashes.

Draws use the frame and draw numbers from the capture log. An omitted `views` field reuses the previous view list. An empty list clears it. The `inis` array identifies distinct command hits in the draw scope. An empty array means no hits were observed. A missing array or a zero entry means the complete set is unavailable. A `fallback` record means the runtime issued the original draw after a failed replacement, superseding the preliminary skip in the log. A `partial` record indicates missing view information, for example an unsupported array view. Consumers should treat dependencies as observations in recording order. Command lists can execute in a different order.

## Verification

Build the x64 Release DLL, then build both GPU harnesses and run the following checks from the repository root.

```powershell
.\tools\harness\dx12\build.bat
.\tools\harness\vk\build.bat
python tools/harness/shader-scope/check_mark.py
python tools/harness/shader-scope/check_hunting.py
```
