# Frame and stutter analysis

Record one system-wide Windows trace, then correlate PresentMon frame times,
CPU samples and context switches with XXMI events from the same ETL. The
report is a standalone local HTML file. Open the original ETL in WPA or
GPUView for the complete CPU and hardware queues.

## Setup

Use Windows Performance Toolkit (WPR, WPA, GPUView and xperf), Python 3.10+
and the [PresentMon 2.6.1 console executable](https://github.com/GameTechDev/PresentMon/releases/tag/v2.6.1).
Place the x64 executable at `tools/harness/etw/bin/PresentMon.exe` or pass
`-PresentMon` with its path. The SHA-256 digest of the x64 download is
`809c339627136cb618b1c702a330045614d90bed42a9a4c74f0d817d8142845a`.

Use the Release DLL with its matching `d3d11.pdb`. Keep the PDB on the analysis
machine. Pass its directory to `-Pdb`. Otherwise the analyzer looks beside the
ETL, then in the repository's `x64/Release`. The debugger uses the build ID to
match symbols. Existing `_NT_SYMBOL_PATH` entries are also searched. A public
symbol server can make this step slow. A DLL without the provider still permits
external frame, GPU and CPU analysis.

The DLL registers `XXMI.Render` in accepted target processes. Events require an
active ETW session enabling this provider. Leave spike logs, shader statistics,
hash dumps and verbose logging disabled during timing runs.

## Record

Run from the repository root in PowerShell. Substitute the game's executable
name and the matching PDB directory.

```powershell
.\tools\harness\etw\capture.ps1 -Game Game.exe -Seconds 30 -Pdb .\x64\Release
```

WPR requires administrator rights. Accept the Windows prompt and switch back
to the game during the initial ten seconds. One beep starts a phase and three
beeps end it. The default output directory is `$HOME\xxmi-etw`. The ETL may
contain other applications' activity, process names and file paths. Keep it
local. Allow several GB of free disk space for a short capture. Use a separate
fast drive with `-Output` if trace writes interfere with game streaming.

- `-Game` selects graphics capture and runs the analysis automatically after
  WPR stops. It filters the report, not the recording.
- `-Graphics` records the ETL without running Python. Without either option the
  original CPU-only, two-phase capture remains available.
- `-FileIO` adds disk and file events for WPA. It increases trace volume.
- `-StartDelay`, `-Seconds` and `-Settle` control the initial delay, length of
  each measurement and time between measurements. Use unique phase names.
  The script does not change game settings.
- `-Hotkey` replaces the beeps with Ctrl+Alt+F9. When `<name>-capture.txt`
  shows `Waiting for Ctrl+Alt+F9`, press it once to start the phase and
  again to end it early. Presses during startup or `-Settle` are ignored.
  Each phase ends automatically after `-Seconds`. WPR records while waiting
  for a start, but the report excludes that time. A 60-second timeout
  waiting for a start cancels the recording.

For a paired comparison in one process, start with automatic translation
enabled. During the gap set `[Rendering] unified_shader = 0` and press F10.
Allow the reload and any warm-up work to finish before the next beep.

```powershell
.\tools\harness\etw\capture.ps1 -Game Game.exe -Phases enabled,disabled -Seconds 25 -Settle 30
```

Compare first visits separately from repeated visits. Keep the same camera,
mods, frame cap, resolution and scene. Repeat the comparison in reverse order.
Use separate game launches for different DLL builds. Disabling automatic
translation leaves explicit rules and shared rendering paths active. A change
in visible effects can also change GPU work.

## Reanalyze

```powershell
python -B tools/harness/etw/frames.py .\run.etl Game.exe --pdb .\symbols --limit 20
python -B tools/harness/etw/analyze.py .\run.etl Game.exe --pdb .\symbols
```

The first command writes `run.html` and replaces a previous report for that
trace. It chooses the PID and swap chain with the most positive Present
intervals. Inspect excluded streams in the report and use `--pid 1234` and
`--chain 0x1234` to select a different one. With `--pid`, PresentMon filters
by PID instead of name. Use `--present-only` for DXGI traces without GPU and
display events. The second command prints the original phase-based CPU report.
If the trace has no phase markers, the frame report covers the entire trace.
If a start or end marker has no matching counterpart, the frame analyzer
stops without writing a report.

## Interpret the report

- Present intervals end at the start of a Present call. The call duration
  shown belongs to that ending call. Display intervals describe how long
  the previous image remained on screen. A display interval may cover
  several Present intervals. Selecting it shows the CPU window leading
  to the associated Present. The graph uses the Present timestamp. The
  interval number starts at one within each measured phase and is independent
  of game frame IDs.
- The phase summary uses nearest-rank percentiles and counts intervals
  strictly over 25, 33⅓ and 50 ms. A marked interval must fit entirely
  inside its phase. Both rankings retain up to 20 windows by default.
  The report counts operations that overlap a slow Present interval by
  at least 1 ms and lists up to 80 spans per selected window.
- CPU samples cover all threads of the selected process. Off-CPU spans
  include scheduler delays. The Present thread is identified by the DXGI
  or D3D9 start timestamp and swap chain. Vulkan and some presentation
  modes may lack this information. Check WPA CPU Usage (Precise) for the
  thread that made a waiting thread runnable.
- GPU busy and wait are PresentMon estimates. GPU wait is not a measure
  of system-wide GPU inactivity. Use GPUView to inspect the game's context
  queues, other GPU users and the flip queue. GPU execution can overlap CPU
  work and neighboring frames. Do not sum overlapping timers.
- Missing metrics are shown as dashes. Shorten recordings with lost events
  or buffers and repeat before drawing conclusions. Compare against a
  capture with reduced instrumentation to check for measurement overhead.

## XXMI event fields

The provider GUID is `d1bd9d26-2fd1-408a-9eaa-570ab0e3465c`. Each
`RenderSpan` event is emitted at completion. Its approximate start is the
event timestamp minus `DurationUs`. Queue delay is attributed to the
worker that dequeued the job. Operations still running at trace stop may
be missing. Object addresses and variant keys are local to the process.

| Operation | Object | Value |
| --- | --- | --- |
| Shader.MemoryHits | Frame number | ShaderRegex memory hits since the previous report |
| DX11.ShaderCache, ShaderPatch, DriverShader | Shader hash | Input bytes for patch and creation |
| DX12 or Vulkan shader operations | Shader hash | Stage index in VS, PS, GS, HS, DS, CS order |
| DX12.PreparePSO, DrawPSO, PipelineWait | Parent pipeline identity | Variant key |
| DX12.DriverPSO, PipelineCache | Parent pipeline identity | Unused |
| DX12.Worker, QueueDelay, DriverWorker, DriverQueueDelay | Parent pipeline identity | Unused |
| Shader.DrawChecks | ShaderOverride identity | Unused |
| Vulkan.PreparePSO | Shader hash | Recipe identity also recorded as the DriverPSO object |
| DX11.Worker, DX11.QueueDelay, Vulkan.QueueDelay | Shader hash | Unused |
| Submit, Submit2 | Queue identity | List count on D3D12 or submit count on Vulkan |
| Resource.Buffer, Resource.Texture | Unused | Source file bytes, including resource reuse attempts |
| Config.Reload | Previous ShaderRegex hash | New ShaderRegex hash on successful load |

The report lists a D3D12 pipeline wait only when a creation attempt on a
different thread overlaps the wait and both parent and variant match. The
creation result is `created`, `failed` or `retry`. Other activity in
the window provides investigation leads. Follow nested spans and the driver
stack in WPA before attributing a stall to a particular shader or operation.

`DX12.PipelineCache` covers key creation and disk lookup. `DX12.DriverPSO`
reports `hit` when the driver accepts a blob, `retry` when it rejects one,
`miss` when there is no usable blob and `uncached` when caching is disabled
or unavailable. `DX12.DriverWorker` covers background PSO preparation,
while `DX12.Worker` covers shader preparation. `Shader.DrawChecks` measures
the initial analysis of a shader override's pre- and post-command lists.
