# WebView2 menus in the XXMI importer

**Implemented as a v1 preview.** WebView2 with DirectComposition hosts an optional HTML/CSS menu in the existing XXMI DLL. The comparison baseline is `0f34d1af`. See the [authoring guide](webview2-mod-ui-authoring.md), [preview notes and game matrix](webview2-mod-ui-preview-v1.md) and [validation report](webview2-mod-ui-validation.md). The exit criteria below describe the intended coverage. The report and matrix record the checks actually completed.

## Scope and evidence

The first release supports one visible menu in a foreground windowed or borderless game. Hit testing requires a visible, movable system cursor. Panel lifetime is independent of cursor visibility. Each mod supplies its own layout and styles. XXMI owns activation, input, native state, validation and execution. Existing shader menus, `capture_mouse`, Desktop overlay rendering and the Desktop protocol retain their own contracts. There is no legacy menu importer or compatibility layer.

Defer persistent HUDs, arbitrary mod JavaScript, text input, IME, gamepad navigation, independent simultaneous WebViews, exclusive fullscreen and integration into the game's back buffer. A composition visual may be absent from a back-buffer capture. The compatibility check must include the actual window image.

| Measurement | Observed result | Design consequence |
|---|---|---|
| 180 Hz desktop, GPU-heavy 1600 × 900 standalone host, 420 × 704 panel, three runs per API | Median paired animated throughput cost of 4.74% DX11, 4.56% DX12 and 4.38% Vulkan. Static throughput stayed close to baseline. | Default to static content and changed values. Finite transitions are appropriate. A message rate limit cannot limit CSS repaint frequency. |
| Same host, private commit above baseline | About 157–158 MiB static, 249–250 MiB animated, 180–182 MiB suspended. | Allocate lazily, share one active controller and bound retention after close. |
| ZZMI D3D12, 2560 × 1440, 360 × 224 probe | 1,200 intervals per state. Closed / open averaged 78.14 / 80.02 FPS. P99 was 14.88 / 14.80 ms. Intervals over 33.333 ms numbered 1 / 2. Browser subprocesses used about 146–147 MiB private commit and exited on close. | Supports feasibility for a static panel. The sample cannot establish a speedup or rule out stutter. Subprocess totals exclude the game and compositor. A later camera change invalidates a direct post-close comparison. |
| Input | Three test hosts passed synthesized pointer cases. The ZZMI operator confirmed button, slider, wheel, close and no game response inside the panel. | Keep per-game acceptance separate. Live DX11 and Vulkan, focus return, window replacement and the production protocol remain unverified. |

The table above describes the initial probe with embedded HTML and a polling shortcut. See the [integrated importer results](webview2-mod-ui-validation.md) for measurements with mod files, permissions, persistence, the document protocol and idle teardown.

## Ownership and data flow

```text
INI loader -> panel definitions and resolved targets -> game input phase
DOM controls -> WebView2 STA -> bounded requests -----> game input phase
game input phase -> variables and CommandLists -> snapshots and results -> STA
window callback -> owned pointer events -> STA -> WebView2 -> DComp -> game HWND
```

| Owner | State and responsibilities | Forbidden work |
|---|---|---|
| Configuration and frame input, under existing engine synchronization | Namespaces, live variable and list handles, policy, visibility, request execution and numeric snapshots | Browser calls, HTML reads, JSON parsing, waiting for UI completion |
| Window callback and [WindowInput.cpp](../DirectX11/WindowInput.cpp) | Per-HWND rectangle, capture priority, button ownership, client coordinates, drag cancellation, focus and destruction | Reading INI pointers, running commands or calling COM |
| One lazily created STA with a Win32 message pump | WebView2 environment, controller, DirectComposition device/target/visual, navigation, document generation, bridge and input delivery | Dereferencing game state or waiting synchronously for a game frame |
| Content loader on the STA before navigation | Bounded file reads and immutable response bytes for the active root | Holding game or input locks, invoking WebView2 objects from a worker |

The implementation lives under [DirectX11/webui](../DirectX11/webui). Keep engine-facing definitions in `Config` and `Runtime`, Windows/COM ownership in `Host`, local response policy in `Content` and typed message validation in `Bridge`. Embed the fixed bridge as a DLL resource. The graphics API adapters supply window and frame boundaries only. No per-backend renderer, GPU texture upload, Desktop connection or mod-specific hook is needed.

Use a configuration generation, a window epoch and a document generation. A fresh document receives a new identity on every navigation or reopen, even when the browser environment is still warm. Copy value records across threads. Keep pointers into `command_list_globals`, command objects and `IniSection` exclusively on the engine side within their generation. Reject stale work at enqueue and execution. An HWND value alone is insufficient after reuse.

## 1. Configuration and resolution

1. Add `enable_web_ui = 1` under `[System]` in [Dependencies/d3dx.ini](../Dependencies/d3dx.ini). Use the same default when the key is absent. Read the setting from the primary importer configuration before processing included files. If disabled, recognize the section syntax, skip binding and host creation, and leave the ordinary mod operational.
2. Add `{L"WebUI", true}` to `RegularSections` in [IniHandler.cpp](../DirectX11/IniHandler.cpp). Use the existing prefix and namespace machinery. Collect source ownership during `ParseIniSectionLine` and global declaration parsing. Record duplicate sections and keys before the parser discards them. Mark affected panels invalid. Require a nonempty namespace and an unambiguous included-file owner. Reject conflicting owners even if both files specify the same namespace.
3. In `LoadConfigFile`, resolve definitions after `ParseConstantsSection` and `ParseExplicitCommandListSections`, while section metadata is available. Iterate with `IniSectionScope`. Use `ini_section_path` and `ini_section_directory` for physical ownership. An overridden namespace is a logical name and must never become an asset path. Keep the normal case folding and `get_namespaced_var_name_lower` / `get_namespaced_section_name_lower` conventions. Require exact local global and explicit section matches, with no unqualified fallback, foreign namespace or persistence-key alias.
4. Validate the [declaration schema](webview2-mod-ui-authoring.md#panel-declaration). Reject duplicate aliases, missing targets, unknown keys, invalid numbers, duplicate visibility owners or contradictory roles. Record immutable control domains and the resolved local action graph. Capture source restrictions before optimization. Finalize eligibility after `optimise_command_lists` in initial device setup and reload. Publish only after constants and saved values are initialized. No browser or asset traversal at F10.
5. Enable a panel only after complete validation. Report source INI, section, alias and first failing dependency through the existing INI diagnostics. Errors affect one panel. Preserve all ordinary keys and render lists. Never change an existing mod's CommandList semantics to make it eligible for the UI.

Use a dedicated non-persistent global initialized to zero for visibility. Evaluate final flags once per input phase. A value of 1 on an inactive panel requests activation. A different value closes the panel. For multiple rising edges in a single phase choose the first canonical source path and section in ordinal case-insensitive order, and clear other requests. Switch by revoking the previous panel before activating the winner. A close, failure or loss of focus clears the corresponding flag at the next safe input phase. Never clear a newer generation's flag. No automatic reopen on focus return.

Precompute a contiguous list of visibility handles in deterministic order. With no registered panels the frame hook returns immediately. With P registered panels and B bindings on the active panel, the normal observation cost is O(P + B) per input phase, independent of the total number of mod variables. While closed, scan only the P flags. Avoid string lookups, allocation and serialization on unchanged frames. Measure the closed path with many installed mods before considering any additional tracking on global writes.

## 2. Frame input and command semantics

### Integration points

| Path | Integration |
|---|---|
| DX11 | [HackerDXGI.cpp](../DirectX11/HackerDXGI.cpp), `HackerSwapChain::RunFrameActions` for both Present variants. Use the selected `mPresentWindow.hwnd`. Preserve the existing `[Present]` order, shim lock and critical section. Ignore test presents and secondary chains. |
| DX12 and Vulkan | [dx12/FrameDriver.cpp](../DirectX11/dx12/FrameDriver.cpp), `frame_input_actions` for ordinary and external boundary frames. Publish the selected presenter window separately via `FramePresentBegin`. Do not drain from `presentation_pass`, repeat/skip list paths, post-present replay or a second time from `frame_actions(external=true)`. |
| Common | Join the same input phase as `DispatchInputEvents` and `DesktopChannelInput` even when the Desktop channel is off. Check the primary owner and current epoch. Sample visibility after transitions. Dispatch browser work after releasing engine locks through asynchronous notification. |

Use this order within the existing input phase.

1. Run ordinary key dispatch, Desktop input, preset and transition updates in their original order. Handle queued shutdown, invalidation, modal Desktop capture and pending reload before any web edit. Apply the same foreground, mod-disable, input scope and directory toggle-lock rules as [input.cpp](../DirectX11/input.cpp). Closing is always possible.
2. Reconcile visibility and observed external writes. Drain a bounded FIFO of already validated requests for the active document. Validate again against live state. Execute each accepted request once. Recheck visibility after each action and stop on close or invalidation. Include successful input in the existing input-event result.
3. Capture the resulting values before leaving the protected phase. Send results immediately and coalesce unchanged background observations. Subsequent changes by `[Present]`, post commands, the Desktop channel or draw overrides appear on the next observation. Do not promise that a draw already submitted will reflect a new value.

The external boundary path can run input **before** its logical `[Present]`. The ordinary path runs it **after**. Preserve this distinction. The guarantee is one invocation per accepted request and visibility to subsequent readers. Check the no-present and pending-boundary paths in fixtures. Avoid deriving an input tick from swap-chain presentation count.

### Direct writes

- A writable binding resolves to a local `CommandListVariable` with `GLOBAL` and without `LOCKED`. Keep `PERSIST`, `persist_path_name` and the existing autosave/F10 behavior. UI state has no parallel settings file.
- For each commit validate the document, increasing request ID, binding revision, writable state and domain. Choices must be exactly representable integers. Validate ranges using an integer tick index and the declared step. Reject non-finite input, invalid step grids, ambiguous float32 ticks, off-grid values and overflow. Convert once to the canonical float. A no-op returns the current value without dirtying settings or invoking a callback.
- Check the complete potential write set before changing state. Reject edits during an active transition, saved hold/override, conflicting Desktop trial or lock. Use the trial query from [desktop/Channel.cpp](../DirectX11/desktop/Channel.cpp) and the transition and hold maps from [Override.h](../DirectX11/Override.h). Keep existing Desktop trial supersession rules intact. An invalid external numeric value is represented as an unavailable or out-of-domain state, never silently clipped or written back.
- For a changed value use `LogVariableWrite(&var->fval)`, assign `fval` and set `G->user_config_dirty` only for a changed persistent value, consistent with [VariableAssignment::run](../DirectX11/CommandList.cpp). Share the minimal mutation primitive where appropriate. Preserve existing watcher notifications without mislabeling the source as Desktop. Keep the normal serializer and saved-value rules.

### Buttons and commit callbacks

Resolve each alias once. A button calls the target's pre list once. A commit executes its callback after writing the accepted value, in the same input phase. Use the normal engine execution path through `CurrentTransition.RunCommands(device, list, false)` for a proven state-only list. No synthetic key, GPU queue, delayed post on release or raw INI sent from HTML. Treat a callback and its direct edit as one ordered request. Report the actual final values, including changes to other aliases. No recursive callbacks from snapshots.

`CommandListIsFrameStateOnly` is a necessary first screen, but it admits some presets and resource operations. Apply a narrower eligibility check to the original parsed graph and verify its optimized equivalents. Traverse both branches of each conditional and each statically resolved nested `run`. Collect local scalar reads and writes and reject cycles, excessive expansion, mutable targets, runtime-populated lists, unproven expressions, explicit post effects, draw-dependent values, foreign globals, presets, pools, shaders, resources and input capture. Account for shared pre/post wrapper nodes by examining effective work. Reuse the command parser and execution engine. Do not build another INI interpreter.

For v1 accept assignments, scalar arithmetic/comparison, branches and static local calls only. Require a fixed target graph. Invalidate an affected action before any runtime relink or replacement, even after optimization. Bound worst-case expanded work at registration, including repeated calls to a shared child. Preflight all conflicts before running. Execution uses ordinary INI semantics without a general rollback guarantee. An invalid result disables that control and reports a diagnostic. Never retry an action automatically.

## 3. Document protocol

Keep the bridge private and versioned. The host injects a fixed script after a successful, checked top-level navigation. It scans declarative attributes with DOM APIs and checks the controls against the published schema. Validate element kinds, radio coverage, one status area and one close control. Acknowledge readiness only after binding and applying the initial snapshot. Only then enable hit testing. Use the existing [JSON library](../ThirdPartyLibs/nlohmann/json.hpp) and WebView2 JSON messages. Render text with `textContent` and set input properties directly.

| Message | Sender | Payload and behavior |
|---|---|---|
| `init` | Host | Version, opaque document token, numeric alias IDs, domains, current values, per-value revisions and editability. No pointers, filesystem paths or command strings. |
| `ready` | Bridge | Echo the document token after validation and initial value application. The host commits geometry before enabling input. |
| `commit` | Bridge | Request sequence, alias ID, last observed revision and choice value or integer range tick. One outstanding edit per control. |
| `invoke` | Bridge | Request sequence and action ID. Disable the button until result. |
| `invalid` | Bridge | Abort initialization on incompatible controls. The host treats this as a failed handshake. |
| `sync` | Bridge | Request a full snapshot after five seconds without a result. Close after another five seconds without resynchronization. |
| `close` | Bridge | Revoke input immediately. Cancel unexecuted edits and pending drags. Do not wait for another rendered frame to stop capture. |
| `result` | Host | Request sequence, status and a full snapshot. Status is applied, unchanged, conflict, locked, invalid or resync. |
| `patch` | Host | Changed values and editability only. Ignore older revisions. Update without dispatching input events. |

Every message carries a version and document token. Bind the token to the native generation tuple and source URL. Validate direction, size, shape, fields, finite numeric values and ID bounds on the STA. The engine accepts only typed records. Assign strictly increasing sequences within one document. Retain the last processed sequence and result, including rejected edits, to identify duplicates. Reject older operations and refresh state on gaps. A timeout triggers resynchronization, never replay.

Increment a binding's revision when its observed value, validity or write permission changes. Check the current engine value before each edit, including edits in the same batch. A pending drag retains the revision at pointer-down. If that revision changes, cancel the edit and display the authoritative value. A close or F10 revokes pending work. An action already executed stays applied even if its acknowledgment arrives after revocation.

Example request and result for a slider at tick 10 on a 0–1 range with step 0.05. IDs are private to the initialized document.

```json
{"v":1,"doc":"example","seq":7,"op":"commit","id":2,"rev":3,"tick":10}
```

```json
{"v":1,"doc":"example","seq":7,"op":"result","status":"applied","values":[{"id":2,"rev":4,"value":0.5,"valid":true,"writable":true},{"id":3,"rev":2,"value":1,"valid":true,"writable":false}]}
```

The preview limits are 128 bindings, 32 exposed actions per panel, 256 expanded command nodes per action, 4 KiB per inbound message, 64 queued requests and 8 executions per input phase. Keep close and failure signals independently deliverable. Publish a full snapshot on attach or resync and changed observations at up to 30 Hz. Immediate acknowledgments bypass the rate limit. Sample background changes every 33 ms. Revoke a session on request or update queue overflow. Require bounded nonblocking transfers, with no input lock held during engine, COM or file work.

## 4. Hosting, composition and input

### Window selection and coordinates

Accept an eligible foreground game HWND associated with the active presenter. Keep that owner stable while secondary swap chains present. Use presenter teardown and window destruction to invalidate it. Track the physical client area, DPI, window epoch, minimized state and actual window mode independently of internal render resolution. Never change process-wide DPI awareness. If ownership, visibility or mode is uncertain, close the panel and pass input through.

On the STA create an `IDCompositionDevice`, a [topmost target for the chosen HWND](https://learn.microsoft.com/en-us/windows/win32/api/dcomp/nf-dcomp-idcompositiondevice-createtargetforhwnd) and a root visual. An occupied layer can make this fail. Leave an existing target alone. Create a [composition controller](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2compositioncontroller), set a transparent default background, attach the visual as `RootVisualTarget` and commit. Keep controller bounds local to (0, 0) and position the visual with a single offset. Commit geometry changes only when needed. WebView2 presents its content independently.

Compute size and insets as rounded logical units times window DPI divided by 96. Clamp each inset and extent to the client. Subtract right or bottom insets and clamped dimensions from the corresponding client edge for far anchors. Center with integer division. Use one physical rectangle for rendering and input. Configure controller rasterization scale consistently with DPI and physical bounds. Convert input to the same physical client space first, then subtract the visual origin once. Test under DPI virtualization and upscaling. Invalidate capture during scale or size changes until the matching geometry is committed. Notify the controller when the parent moves. Hide on minimize.

### Routing

Queue pointer coordinates relative to the game client. On the WebView2 STA, use [GetNonClientRegionAtPoint](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2compositioncontroller4#getnonclientregionatpoint) on a left press in panel coordinates. A CSS drag region starts a panel move. Preserve the grab offset until release and ignore positions from hidden or confined cursors. Move the DirectComposition visual and publish the matching input rectangle after commit. Ordinary controls use the WebView2 mouse path below.

Keep the relative position in memory per panel until configuration reload. For `persist_position = 1`, snapshot the path and a key derived from the case-folded namespaced section at configuration time. The STA restores the position before initial layout and writes a changed position on release or teardown. Use a separate `<user_config>.webui` profile so position writes cannot save unrelated mod variables. Store a pair of fractions in `PanelPositions.v1` using [WritePrivateProfileStructW](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-writeprivateprofilestructw). The value -1 preserves the configured anchor on that axis. Ignore records that fail the checksum or range check.

Extend [WindowInput.h](../DirectX11/WindowInput.h) and [MouseCapture.h](../DirectX11/MouseCapture.h) with independent web registration. A `PresentWindow::publish` or repeat that replaces shader regions must leave web ownership intact. Reuse window subclass lifetime, raw filtering and drag tracking. Keep the hook alive through owned releases. Never feed web wheel deltas to `PresentWindow::take_wheel`.

1. Route new presses in priority order of Desktop modal capture, active panel, existing mod regions, then game. Keep the original owner of each button until release, even across rectangle edges. A game press released over the panel must reach the game. A web press released outside must finish the web drag. When closing mid-drag cancel the DOM gesture and consume that matching release, then remove capture.
2. Deliver motion, left button, leave and signed vertical wheel via `SendMouseInput`. Translate screen-space wheel coordinates. Send leave on exit when no drag is active. Preserve right and auxiliary buttons and keyboard input for existing consumers. Check XXMI's own polled mouse bindings independently of Win32 message suppression.
3. In the supported legacy path deliver each event once and filter matching raw events. Do not synthesize a second DOM event from a raw duplicate. Test cursor visibility and confinement when hit testing both input streams. A hidden or pinned cursor leaves new gestures with the game. Keep the owner of an existing drag through release. Raw-only registration and unsupported mixed packets can prevent activation or close a panel. Do not force cursor visibility, mouse capture outside a gesture or global input suppression.
4. Use a bounded ordered pointer queue, initially 512 events. Merge only adjacent moves with the same owner and button state. Signal the STA when work becomes available. If enqueue or wake fails, revoke capture, cancel gestures and request close. Never discard an isolated release while leaving a button held.
5. Separate `WM_CAPTURECHANGED`, internal focus movement, `WM_ACTIVATEAPP(FALSE)` and `WM_NCDESTROY`. Cancel gestures immediately on lost capture. Close on app deactivation or owner destruction. Ensure the existing focus-reset branch cannot leave an invisible but interactive menu. Return to closed state when the game regains focus.

### Lifetime and reload

| Transition | Required behavior |
|---|---|
| Disabled or idle → starting | No WebView2 initialization until a valid open request. Acquire a DLL lifetime reference before starting work. Start one [STA message pump](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/threading-model). Register failure and navigation handlers before loading content. |
| Starting → active | Require current identities, successful document load, bridge handshake, initial state and committed geometry. Keep capture off while loading. Cancel after a 10-second startup deadline. Late callbacks release their own objects. |
| Active → hidden | Revoke ownership and requests immediately. Set visibility false. Attempt asynchronous suspension. Start a configurable idle timer, initially 30 seconds. If suspension fails, release promptly. |
| Hidden → active | Reuse a warm environment when available. Create a new controller with fresh navigation, token and state. On a mod change, destroy the previous controller and create one for the next origin. Ignore completions from old timers and suspension requests. |
| Hidden → idle | Remove handlers, detach and commit the visual, close the controller, release environment and DComp objects on the STA, stop the pump and drop the module reference after outstanding work is safe. Track actual browser exit separately. |
| Any → revoked | On F10 invalidate generations before the first destructive registry change, remove input registration, discard queued operations and request asynchronous teardown. Rebuild definitions against the new configuration. Leave all menus closed. Handle early reload failure without publishing dangling handles. |
| Any → failed | Revoke capture and clear the open request on browser failure, invalid content, unsupported interfaces or window loss. Log one actionable reason. Permit a deliberate later retry. No automatic restart loop. |

Follow the DLL lifetime practices in [ResourceLoading.cpp](../DirectX11/ResourceLoading.cpp) and [DLLMainHook.cpp](../DirectX11/DLLMainHook.cpp). Use a worker-held module reference and generation-safe callback state. No thread creation, COM cleanup, joins or browser calls in `DllMain`. At process termination stop accepting work without blocking under loader lock. Require explicit asynchronous quiescence before any supported live unload. Keep live unload outside v1 until callbacks, window subclass lifetime and module release have been exercised together.

## 5. Content policy and packaging

- Use a fresh reserved HTTPS origin per document, for example `https://p-<opaque-id>.invalid/index.html`, without opening a server. Intercept requests before navigation through [WebResourceRequested](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/working-with-local-content#loading-local-content-by-handling-the-webresourcerequested-event). Supply only the declared document and its permitted assets from memory or an asynchronous deferral. Never fall through to the network. Complete all deferrals on success, revocation or error.
- Parse URLs with a platform URL parser. Match scheme, host, port, method and resource kind. Resolve beneath the physical entry directory, opened under the declaring file's directory. Reject absolute paths, traversal, alternate streams, ambiguous encodings and reparse-point escapes. Check the final opened handle and serve bytes from that handle. No DLL-directory fallback. Allow UTF-8 HTML and CSS, PNG, JPEG, WebP and WOFF2 with explicit MIME types. Limit the HTML to 1 MiB, each other asset to 8 MiB and the combined snapshot to 32 MiB. Reject more than 1,024 directory entries and images exceeding 8,192 pixels on one side or 16,777,216 pixels total.
- Apply response headers for `nosniff`, no storage in HTTP cache and a restrictive content security policy. Start with `default-src 'none'`, same-origin external styles, fonts and images only, and explicit prohibitions on base URLs, frames, forms, connections, objects and workers. Cancel external navigation, additional top-level documents, popups, downloads, external protocols, permissions and dialogs. Disable DevTools, context menus, host objects and browser accelerator keys in release builds.
- Forbid page scripts and event attributes in the host-supplied CSP. Keep the JavaScript engine enabled. With [IsScriptEnabled](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2settings#get_isscriptenabled) set to false the Windows composition test executed the injected script but did not deliver the initialization message. Inject the constant bundled bridge with `ExecuteScript` only for the approved top-level document. Check message source and schema and never interpolate mod text into executable code. Follow [Microsoft's host security guidance](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/security). The policy limits the UI bridge and does not sandbox the rest of the mod's INI.
- Pin the Microsoft.Web.WebView2 SDK and checksum in dependency restoration. The probe used `1.0.4443.33`. Verify static loader compatibility with each build configuration. Update [DirectX11.vcxproj](../DirectX11/DirectX11.vcxproj), filters and [DirectX11.rc](../DirectX11/DirectX11.rc). Link the x64 static loader and system composition libraries. Verify Release and Zip Release dependency inventories, notices and size deltas. The [Evergreen Runtime](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/distribution) remains a separate prerequisite. On missing runtime, disable menus with a diagnostic and continue normal rendering. Never install software from the DLL.
- Use an importer-specific writable WebView2 user-data directory under LocalAppData, isolated from Desktop and other games. Separate concurrent hosts and use a temporary test profile in harnesses. Keep persisted mod values in XXMI. Document runtime cache retention and safe removal after all owning processes exit.

## 6. Delivery sequence and exit criteria

| Stage | Implementation | Required evidence before proceeding |
|---|---|---|
| 1. Author contract | Add the feature switch, regular section parser, provenance, domain validation and diagnostics. Turn the authoring example into a shared fixture. | Two mods with identical short names resolve independently. Ambiguous owners, missing variables, bad domains and foreign targets disable only the affected UI. Existing configurations load without starting a browser until a panel opens. |
| 2. Engine execution | Add typed requests, revision tracking, direct writes, action graph validation and frame integration using a fake document endpoint. | Unchanged writes, rejected trials, holds, locked variables, nested actions, stale F10 events, repeat presents and external boundaries produce the exact expected variable values and invocation counts. Verify persistence with an isolated user INI. |
| 3. Host and content | Restore SDK, embed bridge, implement STA, DComp, request policy, origin isolation, handshake and teardown. Start with a bundled test document. | A missing runtime or occupied target leaves game input usable. Only approved assets load. Test blocked scripts, links, wrong origins, malformed IDs, canceled navigation and browser exit during startup. |
| 4. Pointer integration | Implement registration, DPI conversion, routing, raw suppression, cancellation, focus and window replacement. Enable the mod fixture end to end. | Run the existing mouse regression suite and the probe scenarios on DX11, DX12 and Vulkan. Verify a changed DOM marker through window capture, matching game event counts and correct release ownership. |
| 5. Lifecycle and performance | Exercise reload, switch, close, suspend, repeated reopen, runtime failure, memory release and packaging. | Across 100 open/close and F10 cycles no stale write, orphaned capture, accumulating controller or sustained process-count growth. Verify clean game exit, relaunch and identical behavior with Desktop disabled. |
| 6. V1 preview | Publish the author guide and example with versioned release notes and runtime requirements. | Collect a per-game/API/window-mode matrix with the integrated DLL. Keep unverified combinations explicitly experimental. Revert availability with the primary switch if a regression appears. |

Build using the [repository instructions](BUILDING.md). Run the existing [CI checks](../.github/workflows/build.yml) and extend the [harnesses](../tools/harness/README.md) at the relevant stages. Keep deterministic engine tests independent of installed software. Run real composition checks in a separate interactive Windows job with a declared runtime and GPU. A missing prerequisite is an untested combination. Never convert it into a pass.

For performance acceptance, compare the unchanged importer with feature off, enabled but closed, static, interactive, animated, suspended and released states. Use identical content, camera, resolution, cap and display mode. Alternate baseline and panel order for at least three 30-second runs per backend after warmup. Separate desktop capture from timing. Record displayed and submitted rates, median/P95/P99, 1% low, intervals over 33.333 ms, render-thread CPU, browser process tree private commit, GPU local usage and cold/warm time to first usable control. Track acks, queue overflows and timeouts.

Proposed review thresholds for the reference workload are no browser before first open, no per-frame allocation on the disabled path, under 1% median throughput loss for a static panel, under 0.5 ms P99 regression, and no sustained memory growth after teardown. Investigate results outside the measurement noise before rollout. These are targets for the production build. The short probe runs do not certify them.
