# XXMI web menu validation

## Decision

The integrated DLL displayed and operated the same local HTML fixture on all three graphics APIs in Windows test applications. The DX12 static workload exceeded the proposed 1% throughput budget. The native game and window mode matter, particularly when the game reads mouse state directly. An API result alone does not qualify a game for release.

## Measurement procedure

The comparison uses the unchanged x64 Release importer at `0f34d1af` and a normal x64 Release build with the WebView2 host. No test endpoint was linked into the timed DLL. The machine used an NVIDIA GeForce RTX 4070 SUPER, driver 32.0.16.2147, and Evergreen 159.0.4402.78. The Windows host used the existing GPU benchmark scene with 650 shader steps at 1600 × 900, windowed, uncapped. Each host rendered into its own window. Foreground, key state and an available cursor were supplied by the test fixture. The workload used an isolated mod directory, Desktop disabled, independent user INIs and a private browser profile. No game installation was changed.

Each API ran three rounds. Each round launched three processes in sequence, with the second round in reverse order. The first process used the original DLL, the second used the new DLL with the switch off, and the third used the new DLL with the switch on. Measurements exclude warmup and cover 30 seconds per state. All 72 intervals completed. The [per-run data](webview2-mod-ui-metrics.csv) contains 213,802 PresentMon intervals. Host and ETW frame counts were compared for each interval. Graphics capture ran separately during functional checks.

- **Closed** records an enabled importer before the first menu request. **Static** displays a 368 × 420 CSS pixel panel with the Wardrobe controls and a test stylesheet.
- **Interactive** alternates a choice and Reset four times per second. **Animated** uses a continuously repeating scale and opacity animation on a gradient. The final user INI confirmed the animation choice in each round.
- **Suspended** follows a close, warm reopen and second close. For this experiment the idle timer was 35 seconds to leave an uninterrupted 30-second measurement window. **Released** follows idle expiry and browser exit.
- The first usable control was timed by polling whether a move to the panel was consumed. Key simulation holds F6 for at least 85 ms. These are upper bounds on input readiness. Median first open and warm reopen took 268/125 ms on DX11, 265/125 ms on DX12 and 267/125 ms on Vulkan.

## Results

Absolute columns are medians of three runs. Deltas are medians of paired differences against the original DLL in the same round. Submitted FPS counts host frames. Displayed FPS counts presents for which PresentMon reported a display time. P99 is the 99th percentile of submission intervals. Memory columns include the WebView2 process tree only and use MiB at the end of the interval.

| API | State | Submitted FPS | Displayed FPS | Throughput Δ % | P99 Δ ms | Private commit | GPU local |
|---|---|---:|---:|---:|---:|---:|---:|
| DX11 | baseline | 103.40 | 103.33 | 0.00 | 0.00 | 0.00 | 0.00 |
| DX11 | off | 104.03 | 104.00 | 0.39 | -0.01 | 0.00 | 0.00 |
| DX11 | closed | 104.23 | 104.23 | 0.72 | 0.10 | 0.00 | 0.00 |
| DX11 | static | 103.12 | 103.12 | -0.24 | 0.14 | 158.11 | 21.37 |
| DX11 | interactive | 100.40 | 100.40 | -1.91 | 0.36 | 174.72 | 27.79 |
| DX11 | animated | 99.23 | 99.23 | -4.03 | 0.24 | 158.78 | 14.53 |
| DX11 | suspended | 101.69 | 101.69 | -1.37 | 0.16 | 159.43 | 21.10 |
| DX11 | released | 101.65 | 101.61 | -0.32 | 0.10 | 0.00 | 0.00 |
| DX12 | baseline | 99.71 | 99.51 | 0.00 | 0.00 | 0.00 | 0.00 |
| DX12 | off | 100.60 | 99.26 | -0.05 | 0.12 | 0.00 | 0.00 |
| DX12 | closed | 100.12 | 91.59 | -0.16 | 0.18 | 0.00 | 0.00 |
| DX12 | static | 99.49 | 90.49 | -1.27 | 0.37 | 158.62 | 21.36 |
| DX12 | interactive | 99.19 | 93.53 | -0.68 | 0.38 | 174.88 | 28.54 |
| DX12 | animated | 93.98 | 88.19 | -4.62 | 0.50 | 156.95 | 13.79 |
| DX12 | suspended | 99.32 | 91.06 | -0.39 | 0.30 | 158.70 | 20.97 |
| DX12 | released | 99.99 | 91.89 | -0.58 | 0.13 | 0.00 | 0.00 |
| Vulkan | baseline | 100.50 | 96.70 | 0.00 | 0.00 | 0.00 | 0.00 |
| Vulkan | off | 102.13 | 101.93 | 0.52 | -9.27 | 0.00 | 0.00 |
| Vulkan | closed | 99.66 | 99.70 | -0.03 | -2.06 | 0.00 | 0.00 |
| Vulkan | static | 100.79 | 100.79 | 0.29 | -8.95 | 158.62 | 21.37 |
| Vulkan | interactive | 99.65 | 99.65 | -0.79 | 0.20 | 174.50 | 28.54 |
| Vulkan | animated | 100.38 | 99.91 | -0.62 | -18.31 | 157.39 | 14.54 |
| Vulkan | suspended | 102.02 | 102.02 | -0.68 | -9.27 | 159.26 | 21.04 |
| Vulkan | released | 102.70 | 102.73 | -0.67 | -9.30 | 0.00 | 0.00 |

## Interpretation

- No browser processes were observed before the first open or at the end of any released interval. Suspension retains most of the memory. The timer controls how long this cost persists.
- Comparing the static panel with the preceding closed state in the same process yields −1.07% on DX11, −1.11% on DX12 and +0.13% on Vulkan. The corresponding P99 differences are +0.25, +0.28 and −0.09 ms. On DX12 median GPU busy time increased by 0.04 to 0.08 ms across the three pairs. Render-thread CPU time did not consistently increase. Keep continuous animation optional and minimize large repainted areas.
- DX12 static throughput relative to the original build fell by 2.14%, 1.27% and 0.22% across the three rounds. All three comparisons with the same process before opening were negative as well. A static panel can exceed the target even without continuous animation. The sample is too small to establish a universal cost.
- Twelve intervals crossed Windows presentation modes. During the first Vulkan round the final released state ran over 12% faster than the original process. Changes in display composition and background load limit attribution, especially for Vulkan tail latency. The positive throughput differences do not establish a speedup.
- The timed build preceded the final notice resources, image container checks, timeout resynchronization and support for a linked mod library. Separate functional checks covered the final build. The rendering architecture and workload remained the same. These numbers characterize the measured build.

The CSV uses zero-based trial numbers. `low` is 1000 divided by the mean of the slowest 1% of intervals in milliseconds, `slow` counts intervals over 33.333 ms, `cpu` is render-thread CPU milliseconds per second and `gpu_ms` is median GPU busy time. `private` and `local` include the host and its browser tree. `browser` and `webgpu` isolate the browser contribution. `cold` and `warm` are recorded once on each static row. `mode` lists all observed presentation modes. `etw` counts matched timing samples.

## Functional checks

The [harness instructions](../tools/harness/webui/README.md) cover the engine, browser and input tests. The separate GPU test used a 960 × 540 no-activate window at 96 DPI and a private user INI per run. Each API passed 12 checks in each of three runs. They covered the initial marker, outside click, game drag ending inside, panel click suppression, changed DOM marker after acknowledgment, panel drag ending outside, capture release, wheel isolation, scroll marker, right button, keyboard and restoration after closing. All nine runs stored the expected outfit and intensity.

The final Release build repeated all 12 GPU checks on each API, including the persisted results. Both Release and Zip Release produced an 11,702,784-byte DLL. The original Release DLL measured 11,367,424 bytes. Both new packages retained the eight-file release inventory. The embedded SDK notices and bridge matched their source files byte for byte. Neither DLL exported the harness endpoint or depended on a separate WebView2Loader.dll.

The engine suite covered namespace isolation, binding validation, writes, actions, persistence, Desktop trials and DX12 frame boundaries. The existing Desktop checks passed 230 cases, 48 protocol vectors and the separate wheel suite passed nine cases. The local checks from the [build workflow](../.github/workflows/build.yml) passed. Request sequencing, resynchronization and overflow were checked separately from throughput. The timing trace does not count individual acknowledgments, dropped messages or timeouts. The custom GPU benchmark host was an external test fixture. The repository harness covers engine and composition behavior independently.

The browser-enabled WARP suite checked the visual marker, restricted content, invalid controls, oversized assets, a mislabeled image, an occupied DComp layer, missing runtime, browser startup interruption, real pointer commits and actions, closing during a drag, focus loss, capture loss and warm reopen. Two regression cases also verified that a junction at the mod library is supported while a junction redirecting the page directory is rejected. The original build rejected both cases. The packaged sample was extracted unchanged under a linked `Mods/Misc` layout. The unmodified slash key opened, closed, reopened and closed the menu on all three Windows GPU hosts. Browser processes exited after the idle period.

The initial stress run stopped on a revoked document before a successful reopen. The cause was not isolated. A diagnostic run and a second run before the directory resolution fix each completed 100 open, suspend, reopen, switch and F10 cycles. The browser tree had six processes at all 100 post-switch samples in each completed run, then exited after idle expiry. No active capture remained at the checked boundaries.

The x64 Debug importer built successfully with MSVC 14.52. Its RayTrace, VkDrawPath and IniHandler objects exceeded the standard COFF section limit. Debug uses `/bigobj` for MSVC. Naming the Vulkan patch state also resolved the Debug STL iterator definition conflict for its nested queue element.

The x64 Release DLL used in the live startup investigation had SHA-256 `E54700E528837AC599BE16FB7C5CB3724E5053F9DBA7CAD6D97A1B8305F2F8F0`. The earlier live ZZMI demonstration only tested the embedded prototype page. See the [game matrix](webview2-mod-ui-preview-v1.md#game-and-window-mode-matrix) for the integrated importer's qualification status.

## Position persistence

The x64 Release build for [saved positions](webview2-mod-ui-authoring.md#remembering-panel-positions) has SHA-256 `B1A670EF3BFC7C5241000CFFD44F3D12637551BAB132E0D69B8742A95EA396A0`. The fixture explicitly enabled WebUI. The previous implementation reopened at the initial anchor after F10. With `persist_position = 1`, Windows Graphics Capture confirmed the moved position after F10 and another move after restarting the D3D11 WARP harness. Disabling storage restored the original anchor after reload. Re-enabling it restored the previous saved position.

The normal Release DLL stored two copies of the same panel under different mod namespaces. In fresh processes the copies reopened at their respective positions and fell back to their configured anchors after their test records were damaged. Moving the first panel created no file until release and left the user INI untouched. The composition suite and the separate Release checks passed on rerun after startup and capture timeouts during concurrent builds. Live game restarts remain untested.

## Draggable panels

The x64 Release build for [CSS drag regions](webview2-mod-ui-authoring.md#draggable-areas) has SHA-256 `8D8A37AC17BD4DE5C3731CAD99049BDEA90322130DE316FD5ACE832A8364133D`. The D3D11 WARP fixture used a simulated cursor at 96 DPI and Windows Graphics Capture. The new `drag` case failed to find the panel at the destination with the previous implementation. All 16 composition cases passed with the new host, including movement during capture, clicking at the new position, confinement, edge clamping, reopening and F10 reset.

The pointer test sometimes committed the initial slider track press at 0.15 on both builds when the press, move and release arrived in quick succession. The fixture starts on the thumb at 0.75 and advances a frame between events to isolate dragging. All 12 alternating runs passed with this gesture. The test still requires the final value to be zero and exactly one change callback.

The normal Release DLL also passed a separate check using the Wardrobe stylesheet with a capture marker. Dragging the title moved the panel, the old location passed input through, Close worked and the panel reopened at its new location. A second stylesheet excluded the title text, added a footer handle and verified bottom-right clamping and hit testing after resizing the client from 1280 × 720 to 1040 × 640. These checks do not cover live game input or a monitor DPI change.

## Cursor visibility and interaction

The x64 Release build with independent cursor handling has SHA-256 `165569A5D9F93A0235FE4C9C9E1F592239E0469A6B1E3D72CAB4106E5BD13397`. The timing results and live session below used earlier builds.

The earlier host revoked the document when the simulated game opened it with a hidden cursor. The new [composition cases](../tools/harness/webui/README.md#interactive-composition-checks) checked the rendered marker with a hidden cursor, pass-through for a hidden or confined cursor, editing when the cursor became available and matching releases after cursor changes. The document generation stayed the same.

A separate run using the normal Release DLL and the pointer test stylesheet also verified that the marker was visible before enabling interaction, changed on selection and stayed changed after hiding the cursor again. The slash key closed the panel with the cursor hidden. The host used D3D11 WARP and simulated system cursor state. This specific cursor transition has not been verified in a live game.

## Live startup investigation

An initial ZZMI DirectX 12 launch stopped responding before a menu opened. Windows reported an application hang. The game process had one busy thread, but Windows denied access to its wait chain. To investigate, a separate DX12 harness loaded the installed mod set using private configuration copies, with shader disk caching and Desktop disabled. The original importer exceeded 120 seconds and the preview with web menus disabled exceeded 180 seconds. Both were sampled in FXC. The preview harness stack identified a compute shader in a physics mod during configuration reload. An independent compile of the same source exceeded 40 seconds under each of four compiler settings. These timeouts bound observed latency and do not prove a permanent deadlock.

With that mod excluded and the Web UI enabled, the isolated harness registered Wardrobe with three variables and one action. A logging-disabled run completed 130 frames. Independently, the first preview rejected the launcher's linked mod library. A regression fixture reproduced the rejection before browser startup. The corrected DLL resolves the physical owner directory and keeps the page and its assets below that directory.

With the corrected DLL and the physics mod disabled, the live ZZMI DirectX 12 session connected in a 2560 × 1440 borderless window at 96 DPI. The importer reported 248 loaded INIs in 1,313 ms with zero errors and 256 warnings. No diagnostics matched Wardrobe or WebUI. The session exposed the four sample variables. The game and isolated harness have different workloads. The original game thread's stack was unavailable, so the exact live stall location remains unconfirmed.

During manual input the sample revision reached eight. Both the outfit and intensity changed, and the visibility flag returned to zero. The initial sample used F6, which also toggles mods in ZZMI. The distributed example uses `no_modifiers /`. Reloading the revised binding in the running session took 1,016 ms with zero errors. The session reported the slash key and retained outfit 2 and intensity 0.8. The automated host tests covered the new shortcut, including a regression check that F6 alone leaves the menu closed. Full game acceptance still needs input isolation, focus changes, resize and restart checks.
