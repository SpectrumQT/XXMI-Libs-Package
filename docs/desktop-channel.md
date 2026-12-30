# Desktop channel protocol, version 1

> [!NOTE]
> **[Fork extension](../README.md#nahida-desktop-integration)** — The desktop channel requires XXMI-Libs-Package-Forked. Upstream XXMI does not provide this protocol.

The channel connects Nahida Desktop to the forked 3DMigoto DLL running inside a
game. The DLL is the server and the desktop is its only client. This repository
keeps the v1 codec test vectors in `testdata/desktop-channel/v1`.

## Transport

- Pipe: `\\.\pipe\nahida-migoto-<pid>`, where `<pid>` is the game process ID in
  decimal.
- The DLL creates it after the first `Present` when `[Desktop] channel = 1`, with
  `PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED`,
  `PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS`, and one
  instance.
- The pipe's security descriptor is `D:P(A;;GRGW;;;<user SID>)S:(ML;;NW;;;ME)`.
  This lets the medium-integrity desktop connect to a game that runs elevated.
- The client checks that `GetNamedPipeServerProcessId` equals `<pid>` before it
  sends anything. If it differs, the client closes the connection.
- A second client is refused until the first one disconnects. After a
  disconnect, the server listens again.
- Each reply goes to the connection that sent the request. Replies for a
  disconnected client are discarded.

## Frames

All integers are little-endian. A frame is:

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 4 | `length` | Bytes after this field: 8 plus the payload size |
| 4 | 2 | `type` | Message type |
| 6 | 2 | `flags` | Reserved, must be 0 |
| 8 | 4 | `request_id` | See below |
| 12 | `length - 8` | payload | Message body |

- A frame is at most 4 MiB including the length field. A receiver closes the
  connection on a larger `length`, a `length` below 8, or nonzero flags.
- `request_id` rules:
  - A client request carries a nonzero ID.
  - The reply to it carries the same ID.
  - Messages the server sends on its own carry 0.
- Receivers skip frames whose `type` they do not know, so later revisions can
  add messages without a version change.
- A payload must be consumed exactly. Missing or trailing bytes make the frame
  malformed, and the receiver closes the connection.

## Payload encoding

| Notation | Encoding |
|---|---|
| `u8` `u16` `u32` `u64` `i32` | Little-endian integers |
| `f32` | IEEE 754 binary32 |
| `bool` | `u8`, 0 or 1; any other value is malformed |
| `str` | `u16` byte length, then that many bytes of UTF-8, no terminator; invalid UTF-8 is malformed |
| `T[u8]`, `T[u16]`, `T[u32]` | Element count of the given width, then the elements |

## Messages

### Session

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0001` | Hello | client to server | `str client`, `u16 min_version`, `u16 max_version` |
| `0x0002` | HelloReply | server to client | `u16 version`, `str dll_version`, `u32 pid`, `str exe_path`, `str importer_folder`, `u8 render_api`, `u64 capabilities` |
| `0x0003` | Ping | either | `u64 nonce` |
| `0x0004` | Pong | either | `u64 nonce`, copied from the Ping |
| `0x00FF` | Error | either | `str code`, `str detail` |

- **Handshake.** Hello is the first frame on a connection. Before it, the server
  answers any other request with Error `NOT_READY` and sends nothing on its own.
  - If the version ranges overlap, the server answers HelloReply with the highest
    common version.
  - Otherwise it answers Error `UNSUPPORTED_VERSION`, with the detail
    `<min>-<max>` of its own range, and closes the connection.
- **`render_api`:** 1 D3D11, 2 D3D12, 3 Vulkan.
- **`capabilities` bits:**
  - bit 0 `VARS`: GetVars and SetVars.
  - bit 1: reserved for D3D11 picking.
  - bit 2 `OVERLAY`: the overlay messages, D3D11 only.
  - bit 3 `TOGGLE_LOCK`: per-game-session toggle lock requests.
  - bit 4 `ACTIVE_MODS`: active on-screen mods and runtime hash conflict queries.
  - bit 5 `KEY_BINDINGS`: key binding queries and variable change notifications.
  - bit 6 `RELOAD`: protocol-native config reload and INI load diagnostics.
  - bit 7 `TRIAL` supports temporary variable changes.
  - bit 8 `SHARED_WATCH` supports an additional set of watched variables.
  - bit 9 `HUNTING` supports target queries and temporary selection.
  - bit 10 `ANALYSIS` supports bounded frame captures. Query readiness separately.
  - bit 11 `PROFILE` supports bounded Present interval measurements.
  - bit 12 `TRIGGER_BINDING` supports logical INI key actions on D3D11, D3D12 and Vulkan.
  - bit 13 `SWEEP_BINDINGS` identifies conditional bindings and incomplete cycle values.
  - bit 14 `BINDING_RESULT` allows lookup of completed binding operations.
  - bit 15 is reserved for the unpaged development protocol.
  - bit 16 `RENDER_DIAGNOSTICS` enables paged D3D12 render failure and queue history.
  - bit 17 `SHADER_ANALYSIS` supports live shader lookup, comparison and selector generation.
  - bit 18 `LOD_DIAGNOSTICS` enables [LOD decisions](common-lod.md) on D3D11, D3D12 and Vulkan.
  - Other bits are reserved.
- **Error** answers the request with the same `request_id`. Codes used in
  version 1:
  - `UNSUPPORTED_VERSION`
  - `MALFORMED`
  - `NOT_READY` (sent before Hello)
  - `UNSUPPORTED` (capability missing)
  - `BUSY`
  - `RESPONSE_TOO_LARGE` (the reply would exceed the protocol limits)
  - `INVALID_DIRECTORY` (the toggle lock directory is invalid)
  - `OVERLAY_OPEN_FAILED` (OverlaySetTexture)

### INI variables

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0010` | GetVars | client to server | `str[u16] names` |
| `0x0011` | VarsReply | server to client | `Var[u16] values` |
| `0x0012` | SetVars | client to server | `Assign[u16] vars` |
| `0x0013` | VarsApplied | server to client | `u64 frame`, `Var[u16] values` |
| `0x0014` | BeginTrial | client to server | `u64 id`, `u32 durationMs`, `Assign[u16] vars` |
| `0x0015` | EndTrial | client to server | `u64 id` |
| `0x0016` | TrialState | server to client | `u64 id`, `u64 frame`, `u8 status`, `str[u16] preserved` |

- `Var` is `str name`, `bool exists`, `f32 value`.
- `Assign` is `str name`, `f32 value`.
- A name is a global INI variable spelled as in an INI file, with its namespace,
  for example `$\Mods\Foo\foo.ini\enabled`.
- The server reads GetVars values on the render thread at the next `Present`.
- SetVars is applied there too. VarsApplied then reports the frame and each
  variable's resulting value. A variable that does not exist is reported with
  `exists = 0` and is not created. A variable declared `locked` is not changed
  and is reported with `exists = 1` and its current value.
- If the request or reply queue is full, the server rejects the request with
  Error `BUSY` and the same `request_id` before processing it. A rejected SetVars
  changes no variables.
- A request whose response would exceed 4 MiB is rejected with Error
  `RESPONSE_TOO_LARGE` and the same `request_id`. A rejected SetVars changes no
  variables. The client can retry with fewer variables on the same connection.

#### Temporary changes

Require `TRIAL`. Use a unique nonzero ID per trial. The DLL accepts one trial
at a time, with 1–128 distinct globals, names of 1–1024 bytes, finite values
and a deadline of 100–300000 ms measured from receipt. `BUSY`, `EXPIRED` and
`INVALID_VARIABLE` reject the whole batch. Locked variables, active overrides
and transitions cannot start a trial. `TrialState` status 1 confirms application.

The DLL excludes temporary values from persistent saves and restores the
originals on the render thread at explicit end (2), expiry (3), configuration
reload (4) or pipe loss. When rendering is paused, expiry and disconnect take
effect on the next channel frame. Later writes by Desktop, key transitions
and observed changes take precedence. `preserved` lists these exceptions.
`EndTrial` returns the last result until another trial starts or the connection
changes. A different ID returns `UNKNOWN_TRIAL`.

### Toggle locks

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0030` | GetToggleLocks | client to server | empty |
| `0x0031` | ToggleLocks | server to client | `u16 count`, then `str directory` per entry |
| `0x0032` | SetToggleLock | client to server | `str directory`, `bool locked` |
| `0x0033` | ToggleLockApplied | server to client | `str directory`, `bool locked` |

- Use these messages when HelloReply advertises `TOGGLE_LOCK`. Requests are applied at the existing GameLink `Present` step. The reply confirms the state used by subsequent input dispatches.
- A directory is relative to HelloReply's importer folder. Use backslashes and omit leading or trailing separators. Empty components, absolute paths, and `.` or `..` components receive `INVALID_DIRECTORY`. Matching is Windows ordinal case-insensitive and applies to key bindings in that directory and its descendants.
- Locks are specific to the game process and survive disconnects and INI reloads. After reconnecting, use GetToggleLocks to obtain the current state. Each SetToggleLock sets the requested state explicitly. If adding a directory would exceed the snapshot's wire bounds, the server returns `RESPONSE_TOO_LARGE` before applying it.
- On reload, the server follows a renamed or moved directory when its Windows volume and file ID identify a unique directory containing loaded key bindings within the same importer. Otherwise the lock stays at its previous path, including when an update replaces the directory. Refresh with GetToggleLocks after `RELOADED` or `QUEUE_OVERFLOW`.

### Active mods and conflicts

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0040` | GetActiveMods | client to server | `u32 window_frames` |
| `0x0041` | ActiveModsReply | server to client | `u64 frame`, `ActiveMod[u16] mods`, `ActiveConflict[u16] conflicts` |

- Use these messages when HelloReply advertises `ACTIVE_MODS`.
- `window_frames` selects how many recent frames count as active (0 defaults to 60, clamped to 600).
- `ActiveMod` is `str ini_path`, `u64 last_frame`, `u32 hit_count`.
- `ActiveConflict` is `u8 kind` (1 TextureOverride, 2 ShaderOverride), `u64 hash`, `u64 last_frame`, `str[u16] ini_paths` (in execution order; the last entry wins).
- `ini_path` is relative to HelloReply's importer folder when under it, using backslashes.

### Key bindings and variable watch

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0050` | GetKeyBindings | client to server | `bool active_only`, `u32 window_frames` |
| `0x0051` | KeyBindingsReply | server to client | `u64 frame`, `KeyBinding[u16] bindings` |
| `0x0052` | WatchVars | client to server | `u8 mode`, `str[u16] names` |
| `0x0053` | WatchVarsReply | server to client | `u8 mode`, `u32 watched_count` |
| `0x0054` | VarChanged | server to client, `request_id` 0 | `u64 frame`, `u8 source`, `VarChange[u16] changes` |
| `0x0055` | TriggerBinding | client to server | `u64 id`, `u64 operation`, `u8 action`, `u32 hold_ms`, `i32 expected_index` |
| `0x0056` | BindingTriggered | server to client | `u64 frame`, `i32 before`, `i32 after`, `bool transitioning` |
| `0x0057` | GetTriggerBindings | client to server | Same as GetKeyBindings |
| `0x0058` | TriggerBindingsReply | server to client | Same as KeyBindingsReply with `u64 id` and `bool transitioning` prepended to each binding |
| `0x0059` | GetSweepBindings | client to server | Same as GetKeyBindings |
| `0x005A` | SweepBindingsReply | server to client | Same as TriggerBindingsReply with `bool conditional` immediately after `transitioning` |

- Use 0x0059–5A with `SWEEP_BINDINGS`. `conditional` is true if the key or any cycle step has a condition. A variable omitted from any step has an empty cycle value array. Exclude incomplete cycles from sweeps and conditional keys from binding-mode sweeps.
- Use 0x0050–54 with `KEY_BINDINGS` and 0x0055–58 with `TRIGGER_BINDING`. Binding IDs expire on reload. Discard them on reconnect. The last 128 executed nonzero operation IDs per connection are rejected on retry.
- Actions are press (1, activate or toggle), next (2), previous (3), hold (4, 1–5000 ms) and release (5). Set hold_ms to zero for all other actions. Set expected_index to -2 to omit the check. Release ignores the index, condition and toggle lock, and applies only to the connection's active logical hold. A physical press takes over the hold. Expiry and disconnect release on the next input pass.
- With `BINDING_RESULT`, use action check (6) with the original binding and operation IDs, zero hold_ms and expected_index -2. This returns the original `BindingTriggered` for a retained operation without running the listener. `UNKNOWN_OPERATION` means no matching result is available. Binding-mode sweeps require this capability to reconcile lost replies before rollback.
- An accepted action runs on the next input pass before transition updates. The reported indices describe listener state. Check the binding again to observe final variable values. Timed variable and IniParams transitions set `transitioning`.
- `KeyBinding` is `str section`, `str ini_path`, `u8 kind` (1 activate, 2 hold, 3 toggle, 4 cycle), `bool active`, `bool condition_met`, `bool toggle_locked`, `str[u8] keys`, `str[u8] back_keys`, `i32 current_index`, `KeyBindingVar[u8] vars`.
- `KeyBindingVar` is `str name`, `f32 current_value`, `f32[u16] cycle_values`.
- `WatchVars` modes 0 (off), 1 (key-bound) and 2 (explicit) configure the base watch. With `SHARED_WATCH`, mode 3 adds key-bound variables and up to 512 names of 1–1024 bytes independently of the base watch. Mode 4 with no names removes this addition. The response counts the deduplicated union.
- `VarChanged` source 1 identifies a key binding, 2 a script or other change, and 3 a Desktop write or trial when mode 3 is active. `VarChange` is `str name`, `f32 old_value`, `f32 new_value`, `str ini_path`, `str key_section`, `bool has_cycle_max`, and, when present, `f32 cycle_max`. The maximum is the highest finite value assigned to this variable by the triggering cycle. Reload rebuilds the watch baseline.

### Native reload and INI diagnostics

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0060` | ReloadConfig | client to server | `u8 flags` |
| `0x0061` | ReloadQueued | server to client | `u64 frame` |
| `0x0062` | GetDiagnostics | client to server | empty |
| `0x0063` | DiagnosticsReply | server to client | `u64 reload_frame`, `u32 load_duration_ms`, `u32 loaded_inis`, `Diagnostic[u16] diagnostics` |

- Use these messages when HelloReply advertises `RELOAD`.
- `ReloadConfig` `flags`: bit 0 wipes user config before reloading; 0 performs a normal reload on the next `Present`. Completion emits `Event` `RELOADED`.
- `Diagnostic` is `u8 level` (1 info, 2 notice, 3 warning, 4 error), `str ini_path`, `u32 line` (1-based, 0 if unknown), `str section`, `str message`. Diagnostics are captured during config load and reload regardless of `[Logging] show_warnings` and persist until the next reload.

### Events

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0020` | Event | server to client | `u16 kind`, `u64 frame` |

`kind`:
- 1 `RELOADED`: the INI files were reloaded.
- 2 `SHUTDOWN`: the DLL is unloading.
- 3 `TOGGLE_LOCK_BLOCKED`: a toggle lock blocked an eligible in-game key binding press (emitted at most once per input dispatch pass).
- 4 `QUEUE_OVERFLOW` indicates dropped events. Read the current state again.
- 5 `TRIAL_ENDED` indicates that the active trial has ended. Query the result with `EndTrial`.
- 6 `HUNTING_CHANGED` signals a hunting change. Refresh selections with `Hunt`.
- 7 `ANALYSIS_CHANGED` signals capture progress. Query the capture ID to confirm completion.

Events, VarsReply and VarsApplied arrive in the order the server produced them
at `Present`. A `RELOADED` therefore precedes the replies to requests applied
after that reload. Pong and Error can arrive before earlier replies; a client
matches replies by `request_id`.

### Hunting and frame analysis

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0070` | Hunt | client to server | `u8 action, u8 kind, u8 mode, u64 id, u64 target, u32 offset, u16 limit` |
| `0x0071` | HuntState | server to client | `u64 frame, bool enabled, bool busy, u8 mode, u16 supported, u32 total, targets selected, targets visited, targets related, bool truncated` |
| `0x0072` | Analyse | client to server | `u8 action, u64 id, u16 frames, u32 options, u32 first_draw, u32 last_draw, u64 shader, u16 max_resources, u16 readback_mb` |
| `0x0073` | AnalysisState | server to client | `u64 frame, bool ready, u8 phase, u32 options, u16 requested, u16 recorded, u32 draws, u32 matched, u32 resources, u32 missing, u64 reserved_bytes, str directory, str detail` |

Use a unique nonzero ID per operation and reuse it only for that operation on this connection. Both commands run at Present and expire after seven seconds in the queue. A disconnect or reload requests cancellation and restoration. While Present is paused cleanup may be delayed.

- Hunt actions 0–10 are query, begin, enable, disable, next, previous, select, mark, mode, end and clear. Begin enables hunting. Mutations renew a 120-second reservation. Modes 0–2 select skip, original and pink.
- `targets` is a `u16` count followed by pairs of `u8 kind, u64 value`. Kinds 1–9 are VS, HS, DS, GS, PS, CS, IB, VB and RT. Bit N in `supported` enables kind N. Kind 0 requests a summary. RT IDs are temporary and specific to D3D11. Visited pages start at zero, with up to 256 entries. The set may change between calls.
- Analyse actions 0–2 are query, begin and cancel. Query ID 0 for supported options and readiness. Bits 0–5 request RT/UAV, depth, textures, CB, VB and IB. Bits 8–10 request DDS, binary buffers and text buffers. Request 1–60 frames, 1–4096 resources and 1–512 MiB of readback. Inclusive one-based draw bounds and the shader hash restrict dumps, with zero disabling each filter.
- Bit 25 requests `bindings.jsonl` for selected buffers. Check the query mask before enabling this optional bit. It is removed before applying frame analysis flags. The file has an independent 8 MiB limit and is written in the saving phase. Exhaustion or write failure marks the capture partial.
- Bit 26 requests `commands.jsonl` with a separate 16 MiB and 100,000 event budget. Only matched draws are linked. Frame analysis runs the interpreter and can disable compiled command paths. This is a trace of capture-time behavior.
- Version 1 defines commands once with `id`, `section` and `text`. Each execution starts with one or more links carrying the same `execution`, `count` and original draw `outcome`. Each link names a `frame`, `draw` and `mod` flag. Links are followed by exactly `count` events in execution order. Events carry `definition`, one-based `parent` (zero at the root), `depth`, `post` and optional `result`, `slot` or assigned `value`. Conditions record their actual boolean result. A binding may be requested, staged on a shim or cache, or issued to the context. Those events do not establish the final GPU state. Use binding observations separately. DX11 mod subdraws share their parent draw's execution.
- Every binding row has `version` 1. Layout definitions precede their uses and carry a positive `layout` ID and `elements` with semantic, index, slot, format, byte offset, class and step. Buffer rows carry `frame`, `draw`, logical `slot`, `kind` (cb, vb, ib or ssbo), `bytes`, `source_offset` and `dump_offset`. Optional fields are `stride`, `layout`, `format`, `topology`, `space`, `binding` and `dynamic_offset`. Frame and draw use the shader record coordinates. DX11 dumps start at the resource base. DX12 and Vulkan dumps start at the captured view. Use only `dump_offset` when reading files. Vulkan `space` means descriptor set and `source_offset` already includes the dynamic offset. DX12 CBVs use register space zero and do not expose GPU addresses. A binding row does not guarantee a successful readback.
- Bit 27 requests the [configured capture parent](frame-analysis.md#capture-location). Set it on begin only when the ID 0 query advertises it. With this bit, `directory` is the absolute path of the capture folder. Validate its parent against the local `[Hunting] analyse_directory` setting at capture start and check the timestamp and request ID in the folder name before reading files. Without the bit the DLL saves directly under the importer and returns only the folder name.
- Phases 0–7 are idle, recording, saving, complete, partial, failed, cancelled and external. Only 3–6 are terminal for an owned job. Poll the ID through saving even after cancellation. `resources` counts attempts, `reserved_bytes` measures reservations, and `missing` counts omitted or failed operations. Check `detail` for the reason. Only the latest job is retained by the DLL.

Desktop keeps the frame returned by begin as the Present boundary that armed the capture. The frame on later status replies identifies the most recent phase change. Draw numbers in logs are capture-relative. Recorded command order cannot establish when the GPU displayed an image.

For recognized D3D12 skinning dispatches, `log.txt` includes an indented `skinning` line with `vertex_count`, `vertex_stride` in bytes and available eight-digit hexadecimal hashes. `virtual_vlr_hash` describes the stream output, `virtual_blend_hash` identifies virtual vb2 and `virtual_position_hash` identifies virtual vb0. When vb0 uses an alias, `original_position_hash` gives the unaliased hash if known. These fields use existing upload and matching data without requesting a readback. The cs-t0 and cs-t1 lines retain the original SRV bindings.

On D3D11, only the swap chain driving the channel advances the recording. The capture includes draws from its immediate context, including draws for other swap chains sharing that context. Releasing the driving swap chain or transferring control to another chain cancels a recording. A capture already in the saving phase continues.

During a Desktop capture, D3D11 copies mapped data and D3D12 and Vulkan resolve readbacks on the capture path. The runtime retains CPU copies up to the configured byte and resource limits and submits resource file writes to a worker after the log closes. Saving includes outstanding GPU reports and worker completion. Cancellation skips remaining writes. Completed files are retained. The byte limit does not cover staging overhead, logs or text expansion on disk.

### Shader analysis

Bit 17 is independent of hunting and frame capture. Only send the messages below when advertised. Status alone starts no worker. A bounded worker handles analysis outside Present. Replies use the original request ID. The client serializes an upload, its consuming request and any download as a single transaction per game.

Fields use the v1 wire types in the order below. `ids` means `u64[u16]`, `str` is the ordinary UTF-8 string and `bytes` means `u8[u32]`.

| Type | Direction | Payload |
|---|---|---|
| `0x78 ShaderAnalysis` | request | `u8 action, u64 id` |
| `0x79 ShaderAnalysisState` | reply | `bool active, u8 scan, u64 generation, u32 registered, ready, pending, unsupported, insufficient, ambiguous, dropped, missing, u64 retained` |
| `0x7a ShaderQuery` | request | `u64 upload, generation, reference, hash, str stage, format, u8 mode, bool near, inspect, str outputs, resources, cbBytes, u32 offset, u16 limit, ids scope` |
| `0x7b ShaderCompare` | request | `u64 upload, reference, candidate, str slots` |
| `0x7c ShaderRule` | request | `u64 upload, generation, u8 mode, bool validate, u32 offset, u16 limit, ids include, exclude, review, scope` |
| `0x7d ShaderPage` | reply to query, compare or rule | `u64 generation, artifact, u32 size, evaluated, total, expected, inconclusive, bool incomplete, str stage, bool tested, str outputs, resources, u32 cbBytes, cbUsed, ShaderRow[u16] rows, ShaderSlot[u16] mappings` |
| `0x7e ShaderArtifact` | request and reply | `u64 id, u32 size, offset, bytes data` |
| `0x7f ShaderCancelRequest` | one-way | `u32 target` (request ID of a query, comparison or rule) |

`ShaderRow` is `u64 id, hash, str stage, format, entry, status, u32 operations, bool portable, u32 textures, samplers, constants, bool resourcesKnown, u32 structured, raw, storage, str outputs, bool strict, family, str decision, u16 operationOverlap, tripleOverlap`. Overlaps are thousandths only for `native` and `operations`. A `common` match has no native score. Empty decision means no comparison. `ShaderSlot` is `u32 logical, physical`; slots 0–127 denote textures and 128–141 constant buffers. `slots` is a space-separated selection, empty for no mapping or `*` for all reference slots. Each requested slot resolves independently; `UINT32_MAX` means unresolved.

- `ShaderAnalysis` actions: 0 status (ID zero allowed), 1 begin, 2 end, 3 cancel. Use a distinct nonzero ID on begin and retain it for control. One live collection per channel, up to five minutes. `scan` describes the retained-original scan: 0 not started, 1 collecting, 2 complete, 3 cancelled, 4 failed. A complete scan can have gaps. `missing` counts unavailable sources; DX11 counts distinct registered hashes without retained bytecode or an existing registry entry. Without active collection and a completed scan, runtime coverage is incomplete. Ending collection releases only the Desktop observer. A request cancellation targets only its queued or running job; a late cancellation is ignored. `retained` is registry memory in bytes. Unknown coverage must not be treated as a negative match.
- `ShaderQuery` and rule validation use a zero-based offset and limit 1–200. Omit filters with zero or empty fields. Reuse a nonzero generation on subsequent pages; restart on `STALE_SNAPSHOT`. Requests using only imported records return zero and do not depend on the runtime registry. Empty scope selects the runtime. A nonempty scope restricts the candidate IDs. Formats are `dxbc`, `dxil`, `spirv`. Modes 0 and 1 are strict and family. `near` also includes operation rejections; it never changes the matcher. `inspect` requires a hash and returns a record artifact for a unique original. Compare returns reference and candidate in that order.
- `ShaderRule` takes up to 64 inclusions and 512 exclusions plus review records of one stage. Conflicting labels, unsupported required references and unclassified exclusions fail. Generation returns an INI selector body without a section header and review rows. Validation reruns the generator with identical labels and evaluates the selector without activating it. `expected` counts included matches by hash, entry point and features, independent of process-local record IDs. `inconclusive` counts evaluated candidates with insufficient evidence or ambiguous identity. These are not confirmed rejections. `incomplete` also covers gaps outside the evaluated set.
- `ShaderArtifact` transfers at most 256 KiB per chunk. Upload a concatenation of `u32 byteCount` and exact `.sfc` bytes for each record (up to 4 MiB each, 8192 records, 32 MiB overall). Start at offset zero with a new nonzero ID. Acknowledgements have empty data and the next offset. The next query, compare or rule consumes the complete upload by ID. Imported IDs have bit 63 set and the zero-based record index in the remaining bits. They are private to that request and never enter the live registry. Use zero upload ID when no external records are needed.
- To read an artifact (up to 8 MiB), send the returned ID and size, current offset and empty data. Check all three echoed fields and exact chunk length before accepting the bytes. Read through the last chunk before issuing another request. Ending collection does not discard transfers. Replacing a transfer or disconnecting discards temporary data. No shader bytecode, file paths or commands are accepted by these messages.

### Profiling

`RenderDiagnostics` (0x76) carries u8 action (0 query, 1 begin, 2 end, 3 cancel), nonzero u64 job ID, u8 mode (1 failures, 2 failures and successful dependency decisions, 3 LOD), u32 duration in ms, u64 after, u16 limit and bool queues. Modes 1 and 2 require bit 16 on D3D12. Mode 3 requires bit 18. Supply mode and duration (1–120000 ms) on begin. One recording runs per connection independently of frame analysis. End or timeout freezes the history. Results expire five minutes later or on replacement, cancellation or disconnect.

Only queries accept paging fields. A zero limit requests a summary. A limit of 1–128 requests events with sequence greater than `after`. Set `queues` to restrict the page to `dependency`, `cannot_wait` and `queue`. Start at zero and continue with `next_after` for the same filter. The cursor can advance past filtered events.

`RenderDiagnosticState` (0x77) carries u8 mode, bool recording, u32 elapsed ms, u64 failure count, u64 successful dependency count, u64 next_after, bool more, a u16-counted list of retained counts (stage string, reason string, u16 count) and a u16-counted list of events. Counts cover both histories regardless of the filter or page. Subtract retained counts from their respective totals to detect overwritten history.

Each event carries u64 sequence, u64 frame, u32 elapsed ms, stage and reason strings, four u32 IDs (command list, producer queue, consumer queue, fence) and u64 required and observed completed fence values. IDs correlate addresses within the recording and can be reused if the object is replaced at the same address. Zero means unavailable, including after 4096 distinct IDs. The runtime sends no addresses.

Events share one increasing sequence. Modes 1 and 2 retain the latest 256 failure events. Mode 2 also retains the latest 4096 `dependency` events in a separate buffer. The stages `prepare`, `dispatch`, `skin`, `draw` and `fallback` can describe different failures in a single operation. The stages `cannot_wait` and `queue` record rejected waits and queue failures. A reachability probe alone does not count as a rejected wait. A successful wait submission establishes ordering. GPU execution may still be pending.

Only mode 3 appends u64 configuration generation, u64 shader hash, four u32 hashes (index, output or position, UV, Blend) and u32 candidate count to each event. It uses the dependency count and buffer for the latest 4096 `lod` events, including held decisions. Queue queries return no LOD events. A selected candidate can fail before submission. A submission event records CPU submission only.

`Profile` (0x74) carries u8 action (0 query, 1 begin, 2 stop, 3 cancel), nonzero u64 job ID, u16 frames (1–8192), u16 warmup (0–4096), u32 duration in ms (0–120000, zero disables the time limit), u8 flags (1 presenting thread CPU, 2 detailed scopes), u16 offset and u16 limit (up to 512). Only one job runs at a time per connection. Stop retains samples. Cancel discards unfinished data. The runtime checks expiry at Present after 180 seconds. Reconnection invalidates job IDs.

`ProfileState` (0x75) carries u8 phase (0 idle, 1 warmup, 2 recording, 3 draining, 4 complete, 5 cancelled, 6 expired), u8 flags, u16 warmed, u16 recorded, u64 CPU ns, bool CPU valid, bool truncated, u32 incomplete GPU reports, u16 offset and arrays of samples and metrics. Page completed samples before starting another job. Only offset zero with a positive limit includes metrics.

- Sample fields are u64 frame, u64 interval ns, u32 observed draw scopes, u16 largest render category (0 absent), u64 category ns. The first Present primes the clock. Frame numbers identify interval ends.
- Metric fields are u8 kind (0 render, 1 worker, 2 counter, 3 command section self time, 4 GPU, 5 GPU idle after waits), u16 category, string name, u64 count, u64 total ns and u64 bytes. Match categories within one report. CPU scope totals are inclusive wall time unless marked self. Shader cache hits require `[Logging] shader_cache_stats=1`.
- Detailed mode temporarily uses spike instrumentation. Up to eight extra Presents allow delayed GPU reports to arrive. D3D11 measures frame actions before Present. D3D12 and Vulkan report available queue work. Missing reports are unknown. Work on multiple queues may overlap. Only existing wait hooks can measure their waits.

### GPU fault records

With `[Desktop] channel = 1` the DLL retains the latest incident per backend in the importer folder. The files are `desktop_gpu_fault_dx11.bin`, `desktop_gpu_fault_dx12.bin` and `desktop_gpu_fault_vk.bin`. A normal launch leaves them intact. An ASCII header `XXMI_GPU_FAULT 1 <pid> <UTC FILETIME ticks> <diagnostic bytes>` ends with LF. A nonzero length includes a complete v1 DiagnosticsReply frame with request ID zero (32 KiB budget). The remaining bytes contain up to 64 KiB of report text. Diagnostics are best effort. A process exit can interrupt the report.

D3D11 uses `[Logging] gpu_watch` for fence markers and reports recovery when progress resumes. Aftermath is optional. D3D12 records device removal with DRED details when available. Vulkan records device loss, including available checkpoints and D3D12 translation details even when the general Vulkan dump is off. Only the text and diagnostic frame belong to this format. Binary driver dumps remain separate.

### Picking

The runtime leaves capability bit 1 clear and returns Error
`UNSUPPORTED` for `PickArm`. The v1 picking IDs remain reserved.

| Type | Name | Payload |
|---|---|---|
| `0x0100` | PickArm | `u8 cursor`, `f32 x`, `f32 y` |
| `0x0101` | PickArmed | `u64 capture_id` |
| `0x0102` | PickResult | See `PickResult` in `DirectX11/desktop/Protocol.h` |
| `0x0103` | PickFailed | `u64 capture_id`, `str code`, `str detail` |

### Overlay

The desktop draws its overlay into a texture or a shared memory section, and the
DLL composites it over the game's frame at `Present`, before 3DMigoto's own
overlay. While the desktop captures input, the DLL forwards the game window's
mouse and keyboard input instead of passing it to the game.

| Type | Name | Direction | Payload |
|---|---|---|---|
| `0x0200` | OverlaySurface | server to client, `request_id` 0 | `u32 hwnd`, `u32 width`, `u32 height`, `u32 dpi`, `u32 luid_low`, `i32 luid_high` |
| `0x0201` | OverlaySetTexture | client to server | `u8 kind`, `u32 handle`, `str section`, `u32 width`, `u32 height` |
| `0x0202` | OverlayTextureSet | server to client | empty |
| `0x0203` | OverlayFrame | client to server, no reply | `u64 seq` |
| `0x0204` | OverlayCapture | client to server | `bool capture`, `u8 cursor` |
| `0x0205` | OverlayCaptured | server to client | empty |
| `0x0206` | OverlayInput | server to client, `request_id` 0 | `u8 kind`, `i32 x`, `i32 y`, `u8 button`, `bool down`, `i16 delta`, `u16 vk`, `u16 scan`, `u32 mods`, `u32 rune` |

**Surface.** The overlay follows the swap chain that drives the channel. Another
swap chain takes over after 120 of its own presents without a `Present` from the
driving swap chain. The server sends OverlaySurface after HelloReply when it has a
driving swap chain, after the first `Present` of a new driving swap chain, and
after `ResizeBuffers` changes its size. It sends it again unchanged after it
dropped a kind 1 texture whose keyed mutex was abandoned. `width` 0 means the
swap chain was released and the texture was dropped. The desktop sets a new
texture after every OverlaySurface with a nonzero `width`.
- `hwnd` is the swap chain's output window, `width` and `height` its back buffer
  size, and `dpi` the window's DPI.
- `luid_low` and `luid_high` are the LUID of the adapter of the game's device.
- Coordinates in the overlay messages are physical pixels of the window's client
  area, with 0,0 at the top left.

**OverlaySetTexture.** `kind`:
- 0: no overlay. The DLL releases what it opened and draws nothing.
- 1: `handle` is a legacy (KMT) shared handle of a `R8G8B8A8_UNORM` texture with
  premultiplied alpha, created with `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` on
  the adapter of OverlaySurface. `section` is empty.
- 2: `section` names a file mapping holding the pixels; `handle` is 0. The
  mapping starts with a header `u64 seq`, `u32 width`, `u32 height`,
  `u32 stride`, followed by `height` rows of `stride` bytes of premultiplied
  `R8G8B8A8_UNORM` pixels. This is for a desktop whose device is on another
  adapter.

`width` and `height` are the overlay's size; it is drawn at 0,0 of the client
area without scaling. The server answers OverlayTextureSet, or Error
`OVERLAY_OPEN_FAILED` when it cannot open the texture or mapping. A handle of
another adapter's texture fails the same way; the desktop compares its adapter
with the LUID of OverlaySurface and can use a section after a failed KMT open.
A failed request leaves no overlay set.

**OverlayFrame.** For kind 1, the desktop sends the number of its new frame
as `seq`. At the next `Present`, if `seq` changed, the DLL calls
`AcquireSync(0, 0)`. If it gets the key it copies the texture and releases
key 0. Otherwise it draws its previous copy and retries at the following
`Present`. It never waits for the key. On `WAIT_ABANDONED` it drops the
texture and sends OverlaySurface.

For kind 2, the DLL checks the mapping's sequence number on every `Present`.
The desktop sets the sequence number to 0 before it writes the pixels and
sets it to the frame number after the write. The DLL skips a mapping whose
sequence number is 0 and drops a copy during which the number changed.

While waiting for `Present`, the DLL keeps only the newest queued request of
each overlay state type, OverlaySetTexture and OverlayCapture. A request that
replaces an earlier one returns Error `SUPERSEDED` with the earlier request ID.

**OverlayCapture.** With `capture` 1 the server forwards input as OverlayInput
and keeps it from the game: mouse, keyboard, character and `WM_INPUT` messages
of the window are not passed on, the cursor is shown, unclipped and set to
`cursor`, and the game's cursor clip is released at every `Present`. `cursor`:
0 arrow, 1 I-beam, 2 hand, 3 horizontal resize, 4 vertical resize, 5 not
allowed, 6 wait. A request while capturing changes the cursor. Keys and mouse
buttons held since before the capture are not forwarded: their release goes to
the game, and their key repeats and the characters of those repeats are
dropped. While both Shift keys are held, Windows sends no release for
the one released first; the server sends that release with the next key
message of the other Shift. The game's raw input registrations of the mouse
and keyboard with `RIDEV_NOLEGACY` are registered without it during the capture
and restored when it ends, unless the game registered those devices again in
between. With `capture` 0 input goes to the game again. The server answers
OverlayCaptured.
When Windows supplies IME text to the game window, the overlay forwards
committed characters as OverlayInput. Windows handles the composition UI
through the default window procedure.

A capture that cannot start is answered with OverlayCaptured followed by
OverlayInput kind 6. This happens when the swap chain's window cannot be
subclassed, or when the window changed and the previous window has not yet
restored its cursor, mouse capture and held keys. The client may request the
capture again.

Capture ends without a request, with OverlayInput kind 6, when the window loses
activation or focus, the swap chain is released, or the client fell too far
behind on input (see OverlayInput). Disconnecting ends capture
and drops the overlay.

**OverlayInput.** `kind`:
- 1 move: `x`, `y`.
- 2 button: `x`, `y`, `button` (1 left, 2 right, 3 middle, 4 back, 5 forward),
  `down`.
- 3 wheel: `x`, `y`, `delta` in `WHEEL_DELTA` units, `button` 0 vertical, 1
  horizontal.
- 4 key: `vk`, `scan`, `down`.
- 5 char: `rune`, a Unicode code point completed from `WM_CHAR`.
- 6 capture ended.

`mods` is set on every kind: bit 0 Shift, bit 1 Ctrl, bit 2 Alt, bit 3 Win.
Fields a kind does not use are 0.

A client that falls behind loses input. The oldest moves go first, then wheel,
character and press inputs. When only key and button releases are left to
drop, the server drops the new release and ends the capture at the next
`Present`. Capture ended is never dropped. After capture ended the client
treats every key and button as released: the server sends no further input of
that capture.
