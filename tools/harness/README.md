# Test harnesses

Small programs that load `d3d11.dll` the way a game would and check what it
does, without a game. Each folder builds its own program, makes a run folder
with the DLL to test, and has a check script that exits with 1 when a check
fails.

For isolated frame analysis and shader record checks, set `XXMI_DX11_HARNESS`
to the WARP harness executable. `shader-scope/check_hunting.py` accepts
`XXMI_DX12_HARNESS` and `XXMI_VK_HARNESS` for the corresponding executables.
Keep the Vulkan SPIR-V fixtures in `vk/bin`. Set `XXMI_HARNESS_RELEASE` to
the release directory for hunting and shader fingerprint checks.

The DX11 Desktop channel check requests `bindings.jsonl` and `commands.jsonl`.
It checks the constant buffer window across Present and a nested command list.
For Vulkan on a D3D12 presenter, request one frame through the Desktop channel
while the harness draws continuously. Check that the capture contains commands
even if a present precedes the first recorded draw. Match the frame and draw
numbers in the metadata to `log.txt`. Check each reported missing descriptor
against the shader and the descriptor set layout.

For memory comparisons, set `Logging.log_level=info` and
`Logging.resource_memory_stats=1` before startup. Compare the same scene and
frame numbers. Local usage and budget are process estimates from DXGI or
Vulkan. Private commit and working set include the host. File, copy pool and
generated payloads count live resource objects created while tracking was
enabled, once per allocation even when several names share it. These sizes
exclude alignment, driver overhead and backend mirrors. They do not measure
residency and should not be added to process totals.

To exercise pressure recovery, use an isolated run with a file buffer of
at least 1 MiB, a stride dividing its length and a single command such as
`cs-t0 = copy ResourceInput`. Unbind it after use. Read a known value
through the slot with `store` before and after the idle interval. On D3D11
and native Vulkan, lower `Rendering.resource_evict_budget_percent` below
the observed usage ratio and set `Rendering.resource_evict_idle_seconds=1`.
Allow multiple 60-frame checks after the idle interval for the background
read and release. The cumulative suspended bytes should rise once, then
restored bytes should rise on reuse. Test with an unchanged file and with
the test copy removed after suspension. A file changed before suspension
must keep its GPU allocation. A driver can retain freed storage.

For the short cache lifetime case, use `resource_cache_mb=-1` and
`resource_cache_seconds=1` at 30 FPS. Load the file once, then leave
the slot unbound. The next 60-frame check is about two seconds after
the background read starts. Even if its cached bytes are already a
second old, the idle buffer should still be released and restored on reuse.

Compare with a resident run (`resource_evict_budget_percent=0`) and first
loads with `prefetch_resource_files` off and on. Record the first affected
frame separately from steady-state time. The OS can cache all file reads.
On D3D12 use `dx12_evict_budget_percent` and `dx12_evict_idle_seconds`
instead, and check residency failures in the D3D12 report. Keep stress
settings in the test directory.

The harness windows are hidden by default. Set `XH_VISIBLE=1` to show them,
for example `XH_VISIBLE=1 bash tools/harness/dx12/check.sh`. Rendering, GPU
copies and presents still run with a hidden window. The `skin` stall
diagnostic shows its window because it checks foreground-window behavior.
Rebuild each harness and copy the new executable into existing run folders
to apply this behavior there; the DLL does not need rebuilding.

## Shader cache compatibility

The default `[Rendering] shader_cache_policy = 1` shares compatible disk entries
across DLL builds. Set it to `0` to isolate entries by DLL build. Both policies
keep the existing enable flags, integrity checks and size limits. The first run
after switching from older keys populates new entries as shaders are used.
If strict mode cannot identify the DLL, it disables shader disk caching and
retries identification on the next configuration reload.

The build runs [generate-shader-compatibility.ps1](../generate-shader-compatibility.ps1)
before compiling the DLL. Each domain hashes its listed sources with normalized
line endings. In shared files the paired `ShaderCache begin` and `ShaderCache end`
directives delimit the tracked implementation. Keep these inputs up to date when
moving code. For a change to an untracked dependency or compiler setting that
can affect output, extend the input list or bump the affected domain revision.
Missing sources and broken boundaries fail the build. Runtime tool identities
use the contents of the loaded module files and are computed once on first use.

D3D11 stores match indices relative to the ordered candidates for the original
shader model. Changing only commands or `filter_index` relinks the current
commands without changing the disk key. A signature assembly revision change
only rebuilds entries containing patched bytecode. The shared DXBC assembler
also checks instructions during disassembly, so changes there invalidate analysis.
In compatible mode the regex input omits the build number and time. Exports
retain diagnostic information. Use strict mode for patterns matching that metadata.

To check an update, run two builds with different version metadata against
the same isolated cache and compare frame traces and file modification times.
Repeat with strict mode and confirm the second build creates separate entries.
The shader statistics distinguish unavailable files, invalid file contents and
DXBC assembly revision mismatches. An unavailable file can mean a new shader,
a changed key, eviction or an I/O error.

## Timing

Use the [ETW frame analyzer](etw/README.md) to record CPU scheduling,
GPU activity, display intervals and XXMI shader work in one trace.

To profile shader work on D3D11, D3D12 or Vulkan, set `shader_cache_stats = 1`
and `log_level = info` in `[Logging]`. The log gives cumulative counts and CPU
times through frame 4 and every 300 frames. Patch time includes nested compiler
operations. Queue wait measures the delay before a patch worker starts a job.
Pending draws include D3D11 dispatches. Keep `export_fixed = 0` on D3D11 and
`vk_dump_hashes = 0` on Vulkan when measuring reuse. Both options regenerate
assembly text and bypass patch cache reads.
Use a fresh process for each disk-cache measurement. Compile totals include
FXC, DXIL, SPIR-V, the SPIR-V capability probe and input signature recompiles.
Include reads and contended compiler lock waits can overlap those timings or
preprocessing. First use times CustomShader object setup, including any
synchronous compilation. Draw wait covers explicit waits for prepared shader
or pipeline results. Driver time includes D3D11 shader creation and D3D12
and Vulkan pipeline creation. These are cumulative CPU intervals across
threads and should not be summed to estimate frame times.

Compare the default `[Rendering] shader_precompile_limit = 32` with zero
in separate processes. The limit applies to distinct CustomShader stages
per configuration load and to queued D3D12 ShaderRegex pipelines. CustomShader
preparation requires `cache_shaders = 1`, `recursive_include = 1` and a
nonzero memory budget. The worker prioritises previously used DXC stages,
then follows references from both halves of `[Present]`. A conditional
reference can go unused. Preparation measures background requests. Prepared
hits count completed results reused by a consumer before eviction. Pipeline
preparation measures successful D3D12 variant creation on the worker.
Zero also defers Vulkan variant scheduling until the stage patches are ready.
For D3D11, compare `shader_regex_background = 0` and `2` separately.

The six managed subdirectories of `cache_directory\Shaders\v2` share
`[Rendering] shader_cache_size_mb` (512 MiB by default). A writer reserves
space in `xxmi-usage` before replacing a file. Reservations can overestimate
space until the next capacity check, which recounts the files and removes
the oldest managed entries if necessary. A contended or unwritable directory
can skip a write. D3D11, D3D12 and Vulkan queue both patch and CustomShader
writes in the background. Queued CustomShader bytecode is available before
publication. Reusing a retained compilation retries a failed write. Writes
still pending at process exit may be lost. Previous formats are ignored and
left in place.

`shader_cache_memory_mb` (128 MiB by default) limits retained CustomShader
sources, includes, diagnostics and bytecode across reloads. Set it to zero
to measure disk reuse without this layer. Reported byte counts exclude
allocator overhead, live shader and pipeline objects, and file system cache.
The queue peak counts buffered payloads including the active write, with a
64 MiB limit and at most 4096 paths. Merged and dropped counts are requests.
Evictions count files.

The `cpu/dx11`, `dx12` and `vk` harnesses run their frame thread on logical
processor 4 at high priority and keep their other threads, including the
driver's and the DLL's, off the logical processors of that core. When Windows
reports CPU sets, threads made later keep off them too; otherwise the
harness prints a line saying so. Without this, those threads share the frame
thread's core through SMT, and the frame time of the same DLL varied by up
to 18% between runs. Set `XH_CORE=N` to use logical processor N and its
core instead, or `XH_CORE=-1` to turn this off. Times measured with and
without it cannot be compared.

Other processes still change the frame time: in GIMI runs it rose with the
share of the processors that they used. The harnesses print that share for
the timed frames as `other processes: N%`. Close games and other heavy
programs before a bench.

The harnesses report the median per-frame time. The bench commands
`cpu/xh.sh bench`, `cpu/dx12.sh bench`, `cpu/vk.sh bench` and
`dx12/bench.sh` run the variants as processes at the same time
(`common/lockstep.h`). After a warmup of 100 frames, their frame threads take
turns on the isolated processor, 4 frames each (`BENCH_BLOCK`), and each
waits for its GPU work before handing over the turn. Load from other programs
then reaches every variant alike, and `cur/ref` is taken block by block
(`common/lockstep.py`): the first frame of a block is left out, a block
counts with the median of the others, and a run's ratio is the median of its
block ratios. In two A/A benches of GIMI with 8 runs, the median ratios were
1.002 and 1.004 while other programs moved the frame time between 1.7 and
2.8 ms.

A process can still be a few percent faster or slower than another process
with the same DLL for its whole life (2.8% standard deviation per run in
GIMI), so a bench is `RUNS` such runs, 5 by default, reported with each
variant's median, the median of the run ratios and the ratio of every run.
A/A benches of 5 runs gave 1.000 for ZZMI and 0.992 for WWMI on D3D12 (runs
between 0.979 and 1.017) and 0.996 for EFMI on Vulkan. The D3D12 benches
also report the median presenting time, the Vulkan bench the median CPU
cycles of the recording thread. `BENCH_FRAMES` sets the frames of a run
(default 500, warmup included). When a run fails, the runs after it are not
made and the command exits with 1.

A turn starts with the GPU idle, so the timed frames do not wait for the GPU
as frames drawn one after another do, and these times cannot be compared
with those of a single run.

With `BENCH_OVERLAP=1` the next run starts up while the current one is
timing, its frame threads kept off the isolated core until then. That is the
default of `cpu/xh.sh` and `dx12/bench.sh`. `cpu/dx12.sh` and `cpu/vk.sh`
default to 0: a ZZMI process holds 3.2 GB of video memory and an EFMI process
3 GB, and two runs at once are four such processes, about 13 GB with ZZMI,
more than a 12 GB GPU has. A GIMI process on D3D11
holds about 2 GB of memory and 1.2 GB of video memory.

| Folder | What it checks |
|---|---|
| `dx12` | The D3D12 shim: matching by hash, hashes carried along GPU copies, the picture against an older DLL, frame time |
| `vk` | The Vulkan path: the test inis of `vk/case/tests` against an older DLL, `[Present]` on frame generation presents |
| `skin` | D3D12 GPU skinning with character mods (`make_mod.py` modes), queue and device lifetimes with D3D11On12 |
| `sampler` | `type = SamplerState` resources and `ps-s0` bindings on D3D11 |
| `video` | `type = Video` resources on D3D11: frame stepping, looping, sRGB, stacked alpha, the time clock (`dx12 check.sh video` and `vk check.sh video` cover the other paths) |
| `shader-scope` | Synthetic D3D11/D3D12 WARP checks for shader callback order, replacement draw ranges, and `CustomShader` scope |
| `cpu` | The CPU work of the DLL on the configuration of an installed importer: call-for-call equality and frame time against a reference DLL |
| `cpu/dx11/desktop` | The Nahida Desktop channel: the codec against the shared vectors and the pipe server with INI variables and the overlay on D3D11 |
| `cache` | CPU data-cache snapshots, shared views, bounded lazy reads and allocation reuse, without a GPU |
| `inject` | Loading `d3d11.dll` into a process that is not the `[Loader]` target, as the injector does with every GUI process |
| `etw` | Not a check: where the threads of a running game spend their time, by CPU samples with stacks |

## Requirements

- Visual Studio 2026 18.12 or later with MSVC Build Tools 14.52 or later and Windows SDK 10.0.26100.0
  (`dxc.exe` for `skin`)
- The Vulkan SDK with `VULKAN_SDK` set (`glslangValidator` for `vk`)
- Python 3.12 or later as `python`
- Git Bash: run the `.sh` scripts from it, not from WSL
- A GPU with D3D12 and Vulkan support

## Use

Build the DLL first:

```bash
bash tools/harness/common/build_dll.sh
```

After a change to a header that many files include, pass `rebuild`.
Incremental builds can keep stale objects. Never run two builds at once.

Then, for `dx12`, `vk` and `skin`, run these steps in the harness folder:

1. `build.bat` builds the program into `bin/`. Run it from cmd or PowerShell.
2. `bash setup.sh` makes `run/` with `x64/Release/d3d11.dll`.
3. `bash setup.sh ref <older d3d11.dll>` makes `ref/`. Do this for the checks
   that compare with an older DLL.
4. `bash check.sh` runs the checks.

`setup.sh` writes the `d3dx.ini` of the package (`Dependencies/d3dx.ini`) with
the settings that harness needs. To change more settings, append
`Section.key=value` arguments after the folder and the DLL.

### dx12

- `check.sh test`: `case/test.ini` hides the meshes and textures whose
  hashes it lists. The script compares which ones are hidden with a fixed list.
- `check.sh move`: mesh A's vertices move between buffers by GPU copies,
  across lists and queues. The cases are in the comment at `move_test` in
  `harness.cpp`. The script captures every watched frame in one run per
  pass setting (two processes), without replaying the earlier frames for
  each capture. `capture=N,...` reports zero-based frames without BMP files.
- `check.sh lowmip`: a texture is filled by a GPU copy from the second mip
  level of a texture whose hash `case/test.ini` lists. With
  `track_texture_updates = 1` the copy has to be drawn with
  `match_lower_mip_textures = 0` and hidden with `1`.
- `check.sh startup` checks the rendered meshes after an early device was
  created before the DLL loaded. A second run holds an oplock on `d3dx.ini`
  while DXGI opens it and another thread creates the rendering device.
- `check.sh reshade` checks the same mesh and texture overrides and verifies
  runtime creation in a fresh ReShade log. Set `RESHADE_DLL` to the ReShade
  binary. The cases cover DLL preload, ASI loading before and after the
  wrapper, concurrent configuration loading with the ASI, and the DXGI
  proxy. Use a clean run folder without ReShade binaries, settings or logs.
  ReShade can map both DXGI factory exports to the same function, so the
  wrapper must handle shared entry points.
- `check.sh ref`: compares the pictures of `run` and `ref` with the mod in
  `case/Mods` and with `test.ini`.
- `check.sh dxil-cache` compares rendered frames across processes, including
  cache reuse, corrupted files, edited patterns, match-only commands, PSO
  rejection with identical bytecode and failed cache writes.
- `check.sh dxil-legacy-atlas` checks that a legacy atlas patch changes the
  output of a native DXIL shader with both the original and relocated resource
  registers. Set `DXC` to the Windows SDK's `dxc.exe` if it is outside PATH.
- `bench.sh [runs] [args]`: reports the median recording and presenting times
  per frame with no DLL, with `ref` and with `run`, and `run/ref`, the three
  timed in turns (see above).

`case/Mods/mod/mod.ini` was made by `make_mod.py` from a hash dump of the
harness's own buffers. It is kept fixed so that a DLL that hashes wrongly
fails the checks instead of matching itself. Run `make_mod.py` again only
when `harness.cpp` changes its meshes.

### vk

`check.sh` runs at least `CHECK_FRAMES` frames (default 60) and at least
`CHECK_SECONDS` seconds (default 0.5) per process. The frame minimum covers
the frame-generation checks after frame 20; the time minimum allows
background shader work to finish. Increase `CHECK_SECONDS` on slower
machines, for example `CHECK_SECONDS=2 bash check.sh`. The harness accepts
`--frames N` to replace its normal duration limit and `--min-seconds N`
to require a minimum duration as well. Timing and profiling runs retain
their existing duration defaults.

`run` and `ref` use the default `vk_backend` of their DLL: `native`, or
`d3d12` for a DLL without the setting. To run the checks on the D3D12
backend, make another folder and name it in `CHECK_DIR`:

```
bash setup.sh run-d3d12 "" Rendering.vk_backend=d3d12
CHECK_DIR=run-d3d12 bash check.sh tests fg filter submits upload lowmip bind2
```

The `native*` checks make folders for both backends themselves.

For a live reload, build `cpu/dx11/build.bat` for the desktop client, then run
`bash setup.sh reload ../../../x64/Release/d3d11.dll Desktop.channel=1 Rendering.vk_backend=native`
and `python check_reload.py reload` from `tools/harness/vk`. The same pipeline
must draw the compute shader's output after replacing the plain override.

- `check.sh tests`: draws every `case/tests/test_*.ini` and `bench_*.ini`
  with `run` and with `ref`. The pixels and the picture checksum have to match.
  `test_srv_ranges.ini` reads a 4 KiB SRV at offset 4096, then an 8 KiB SRV
  at offset 0 in the same frame. Each page supplies a different colour channel
  that changes with `--bonetick`. A CBV reads the first 256 bytes between
  the SRVs. At frame 100 the shader checks all three values and outputs white
  on success, black on failure.
  `test_srv_retained.ini` keeps the game buffer after a 4 KiB read. It checks
  the other page on the next frame. A second capture is published again with
  one of its two bindings left, then checked after publication expires.
  Both captures must pass for the shader to output white.
- `check.sh fg`: runs every `fg_*.ini` with frame generation
  (`--generated 1`). The mod's triangle has to be on screen at the end.
- `check.sh lowmip`: draws `case/tests/lowmip_texhash.ini` with `--lowmip`,
  where `vkCmdCopyImage` fills the texture from the second mip level of a
  texture whose hash the ini lists, 2x2 from 4x4 and with `--wide` 2x1 from
  4x1. The texture has to be replaced only with
  `track_texture_updates = 1` and `match_lower_mip_textures = 1`.
- `try.sh <test> [args]`: runs one test ini and prints the summary from
  `vk_report.txt`.

Run the other harness options by hand and read their output. These are
`--overlay`, `--bonetick`, `--unmapped`, `--map2`, `--gpufilled`, `--reload`
and `--appear`. They are described in `harness.cpp`.
With `--reload 1` the harness releases its reference to the executable Vulkan
loader and checks that the hook keeps it loaded. With `--reload 2` an
inspection-only mapping must unload before normal device creation.

`python tools/harness/vk/check_spike.py <fresh run folder>` checks spike-log
timings and byte counts with hash dumping and general logging disabled. It
also switches a namespaced mod variable ON/OFF/ON to check summary boundaries,
checks that the `spike_log_command_detail` self times add up to the command list
execution, then disables spike logging to check that no log is created. Prepare an isolated
folder with `vk/setup.sh` first; the check keeps the folder's `vk_backend` and
restores its ini files.
After both custom bindings are cleared, metadata-only draws compare no shadow pages.
The spike check also runs the two overlapping SRVs without the intervening CBV,
checks the picture at frame 100, and expects 8192 compared bytes per frame on the
d3d12 backend and none on the native backend, which binds the game's buffer. The
`vkQueueSubmit` timing sums the elapsed time inside the scene's submit calls per frame
and reports the median after the first 30 frames.

`vk/build_shadow.bat` and `vk/bin/shadow.exe --bounded` check the production
shadow fill, publication reset and CPU buffer uploads with isolated readers and
upload allocations, without a GPU.
CB requests use 256-byte validity blocks; SSBO requests retain 4 KiB pages.
The checks cover sparse reads followed by a full read, block boundaries,
publication invalidation and the 4 KiB pages marked for upload. Upload checks
cover requested ranges, 256-byte address alignment and padding, version and
submission epoch invalidation, retained contents and allocation failure. Pass
saved `VkDrawPath.cpp` and `ShimObjects.cpp` paths to the build script to compare
an older implementation; omit `--bounded` to run value and invalidation checks
without the read and upload size limits. The rendering case `test_cb_ranges.ini`
dispatches twice with distinct regions of a 64 KiB CB and must draw green.
A `case/tests/<name>.want` file holds an extended regular expression that the
reference picture of that test must match before the new DLL is compared.

`vk/build_bindings.bat` and `vk/bin/bindings.exe --batched` compile the production
SRV getter, setter and Vulkan prefetch against local descriptor and reference
fixtures. They check mixed game, mod and null bindings, descriptor updates and
handle reuse between draws, slot bounds and COM references. Add `--timed` to check
that hash statistics include descriptor and image lookup time, exclude cached
answers and stop accumulating when disabled, using the production timer with a
fixture clock. Add `--srv-changes` to check that SRV writes mark the shim scope
changed only when they change the shim's SRV state. Pass saved `VkDrawPath.cpp`
and `ShimContext.cpp` paths to the build script to compare an older implementation.
Omit `--batched` if it lacks batched prefetch and `--srv-changes` if it marks
repeated writes as changes.
These CPU checks supplement the Vulkan rendering checks and do not exercise
driver or GPU synchronization.

Vulkan PS requests for multiple game SRVs resolve their descriptors under one
lock. Spike SRV lookup counts include one call for each such batch, rather than
one per slot; the batch time remains inclusive of descriptor and image lookup.

### skin

- `check.sh`: runs each mode of `make_mod.py` with its `skin.exe` arguments
  and compares which spots are drawn, and for mode 13 their colour, with a
  fixed list. A D3D12 debug layer error also fails the mode. It then runs
  `queuelife`, `queuegone`, `devicelife` and `check_analysis.py`.
- `check_analysis.py`: checks log-only D3D12 skinning captures with two meshes.
  A direct Blend draw supersedes an inferred Position in mode 55 and retains
  an explicitly grouped Position in mode 82.
- `try.sh <mode> [frames] [args]`: runs one mode.
- `skin.exe fault_at=N` in a run folder made with
  `Rendering.dx12_debug_layer=0 Rendering.dx12_dred=1`: a page fault at frame
  N. The log has the `dx12_dred` report. The debug layer stops the program
  before the fault, so it has to be off.
- `skin.exe stall_at=N` with `Rendering.dx12_stall_dump_seconds=2`: presents
  stop for 4 s, and a `3DM-<time>.dmp` is written in the run folder.

Mode 8 (`drawfirst`, with the draws checking only vb0 and vb2) does not run
the mod's `...IB` section. The game's draw gets the mod's skinned vertices
with the game's indices, which cover only the lower rows of the bar. This is
the same as on D3D11.

Mode 13 draws the bar with the mod's own shaders, which read IniParams (t120)
and a buffer of the mod at b13. The game's root signature has no slot for
either, so the DLL extends it for that draw. The bar is green when both
values arrive, magenta when one is wrong, and orange when the draw fell back
to the game's shaders. `rs11` makes the root signatures version 1.1, as Unreal
does. `place` adds a root constant buffer that the game's vertex shader reads,
which has to be set again after the root signature changes.
`noheap` unbinds descriptor heaps before the game's draws, so the mod's
extra tables need a side heap created on their first allocation. The checks
also combine it with `second place rs11` to verify state restoration.

Modes 14 and 15 use `bindings`, which adds a vertex constant buffer with
distinct values in its 256-byte regions and a pixel SRV at t0. Mode 14 checks
the offset and length of `ref vs-cb0->Region(256, 256)` bound through an
extended table. Mode 15 checks that saving and rebinding `ps-t0` after
`ps-t0 = null` preserves the null binding. Both modes must draw green.

### sampler

`bash run.sh` makes `run/new` from `case/` and the DLL just built, then checks
the last frame and the warnings for the invalid sections in `d3d11_log.txt`.
It also checks the views of `cs-t1 = copy ResourceRegionSource->Region(16, 16)`,
of a `Region()` size past the end of the source and of `ref ...->Region()`,
and `copy cs-cb1->Region(256, 256)` of a constant buffer.

To compare with a package DLL from before sampler slots, or with the upstream
DLL, run `run.sh old` or `run.sh stock` with `XXMI_PACKAGES` set to the
launcher's packages folder. The checks are expected to fail with those DLLs.

### video

Run `build.bat`, then `bash run.sh`. It makes `run` from `case/` and the DLL
just built, and checks a texel of the video resources in every frame: the
`frame_number` clock with `sync` showing the next frame each frame and
looping, the same frames through an sRGB view, `alpha = stacked`, the `time`
clock without `loop` holding the last frame, first binding in a timestamp gap
with and without `sync`, a long final sample at the end of a timed loop,
sample stepping across a timestamp gap, a file whose audio track is longer than its video,
a Matroska file whose timestamps start at half a second and
whose frame rate Media Foundation gives as half of it, a resource left unused
for 20 frames, and two deferred contexts first binding the same video (the
harness writes the hash of its probe shader into `run/d3dx.ini`).
It also fails when a present takes over a second. The shader also checks that a
video assigned null before its first use has an empty binding and can later be
assigned a texture. `make_videos.sh` generates the videos in `case/` with ffmpeg.

`bash run.sh "" 60 opening` holds an oplock on the test video file and
checks the first-use timeout, non-blocking uses while opening, and playback
after unlocking the file. `bash run.sh "" 60 reload-opening` changes the
configuration while the file is still blocked and checks that the reload
returns and the replacement video plays.

`bash run.sh "" 60 bframes` first binds eight resources at staggered times and
checks playback and loop seeks with `bframes.mp4`, whose edit list skips the
B-frame composition delay. `bash run.sh "" 60 retry` copies in a missing video
after its first open fails and checks the retry delay, decoded colour and
100 ms present limit. `bash run.sh "" 60 speed` checks fractional and integer
playback rates with the frame-number clock, double speed with the time clock,
25x playback without `sync` and the warnings for out-of-range values.

`build_state.bat` and `bin/state.exe` check the production clock and frame
wait against controlled frame numbers and a deadline with part of its budget
already spent. Pass an earlier `VideoTexture.cpp` path to `build_state.bat`
to run the same assertions against it.

### Mouse capture

After building the DLL and the DX12 and Vulkan harnesses, run `bash tools/harness/common/check_wheel.sh` from the repository root. It checks the INI wheel delta and running total with 0, 1 and 5 generated presents on DX12 and both Vulkan backends. The INI moves a click region for each expected result. The harness probes that region before sending the next wheel event so the driver's presentation thread can finish.

The desktop check below covers DX11 region priority, panel IDs, drag ownership, focus changes, mixed raw mouse packets and autosave of persistent wheel outputs. These tests use window messages and synthetic mouse data, without changing system input settings.

### cpu/dx11/desktop

Run `cpu/dx11/build.bat`, then `bash cpu/dx11/desktop/check.sh`. It checks
the codec of `DirectX11/desktop/Protocol.h` against
`testdata/desktop-channel/v1`, then runs `channel.exe` in `cpu/dx11/bin/channel-run`
with `[Desktop] channel = 1`. `channel.exe` presents a cleared WARP swap chain
while a client thread checks the handshake, a refused second client, Ping,
GetVars and SetVars on a mod's global variables, and that PickArm is refused
as `UNSUPPORTED`. It holds presents after the first one until the first
configuration reload (`config_initialization_delay = 3`) is due, holds the pipe
thread with unread Pongs, and checks that a SetVars carried out at the Present
of the reload is answered after the `RELOADED` event. It then disconnects
during large variable requests and checks that their responses cannot reach
the next connection, sends 512 GetVars and SetVars requests interleaved with
unknown frames and checks that each receives one matching reply or `BUSY` and
that only acknowledged SetVars change variables, and checks variable responses
at exactly 4 MiB and one byte over the limit.

Last, it checks the overlay. A second WARP device stands in for the desktop: its
keyed-mutex texture has to appear in the presented frame with premultiplied
alpha, a new OverlayFrame has to replace it, and while the client holds the key
the game has to keep presenting the previous picture, and an occlusion predicate
left set at `Present` must not hide the overlay. A shared memory section
has to be drawn the same way, and a handle that does not open has to leave no
overlay. During a capture, posted mouse, key and character messages have to
arrive as OverlayInput and not reach the harness's window procedure, while the
release of a key pressed before the capture has to reach it, the character
`TranslateMessage` makes of its repeat must not be forwarded, and the
`SetCursor(NULL)` cursor of the window's thread has to come back when the
capture ends; a
`WM_KILLFOCUS`, OverlayCapture 0 and a reconnect each have to give input back
and restore the window procedure. The reconnect also has to drop the overlay
and receive OverlaySurface right after HelloReply. The swap chain keeps one
`SEQUENTIAL` buffer so that the client can read back presented pixels.

`bin/client.exe [pid]` is a console client for checking a game by hand. It
connects to the game's pipe and prints every frame as JSON to the console and
`bin/client.log`; `get <name> ...` and `set <name> <value>` send GetVars and
SetVars. `channel.exe <run folder> idle <seconds>` presents without its own
client, so that `client.exe` can connect.

### cpu

This harness runs the configuration of installed importers through the DLL.
It needs `XXMI_ROOT`, the folder that holds `GIMI`, `SRMI`, `ZZMI`, `WWMI` and
`EFMI` as XXMI deploys them. Run folders go to `XH_RUNS`, which defaults to
`~/.xh`. Keep that path short: the DLL keeps paths in `MAX_PATH` buffers.

1. Run `dx11/build.bat`.
2. Run `bash xh.sh ref` to make the DLL just built the reference.
3. Run `bash xh.sh setup` once.
4. Rebuild the DLL, then run `bash xh.sh check` or `bash xh.sh bench`. They
   copy the DLL of `x64/Release` into the `cur` run folders first, and the
   harness of `dx11/bin` when it differs from the run folder's.

`xh.sh setup` writes `scenes/<importer>.scene` from the installed mods. These
files name the user's mods, so they are not tracked.

`check` and `diff` run with `shader_regex_background = 2` where the importer
has 1. With 1, a ShaderRegex takes effect when its background job ends, so
the frames differ from run to run. `bench` and `run` use the setting as
installed. `bench` draws to a 320x180 back buffer (`size=320x180`): at the
default 1280x720 the mods' draws keep the GPU busy for about 5 ms a frame,
which makes the runs longer, while the frame time on the CPU stays the same.

- `dx12.sh` runs the `dx12` harness on the same scenes, for ZZMI and WWMI.
- `vk.sh` runs the `vk` harness on the same scenes, for EFMI.
- `ab.sh` compares the first appearance of mods between variants.

Remove run folders with `clean.py <importer|--all>`, never with `rm -rf`.
`Core`, `Mods` and `ShaderFixes` in them are junctions to the installed
folders.

`common/profile.inc` is the sampling profiler that the `profile` options of
the harnesses use. `dx12/symbolize.py` turns offsets into `d3d11.dll` into
function names and lines.

### etw

Needs the Windows Performance Toolkit (`xperf.exe`) and an elevated prompt,
which `capture.ps1` asks for. Nothing is added to the DLL, so it works on a game
that the harnesses cannot reproduce, and driver time is included.

```
pwsh -ExecutionPolicy Bypass -File etw/capture.ps1 -Phases on,off -Seconds 20
python etw/analyze.py <trace.etl> Endfield.exe --pdb x64/Release --frame-ms on=12.4,off=8
```

A beep starts a phase and three beeps end it; change the state of the game (F8
for the mods) in the seconds between phases. `--pdb` needs the PDB of the very
DLL that was running. The frame times are those of the spike log summaries.

Every thread's running and off-CPU shares should add up to about 100% of a
phase. A lower sum means that the process ended during the phase.

The spike log costs time itself, about 27 ns per measured scope on the `vk`
harness (3.63 to 3.86 ms a frame, 8,620 scopes). The category counts of a
summary give the scopes of a run.

### cache

Run `cache/build.bat`, then `cache/bin/cache.exe --bounded`. The build compiles
the cache definitions from `DirectX11/ResourceHash.cpp` with the production
header, excluding the resource-tracking and GPU hooks. The checks cover
snapshot invalidation, retained shared views, resize, clear, sparse reads,
block boundaries and a complete read after sparse reads. Small value reads
must fetch at most 256 bytes; consecutive missing blocks must be read together.

The executable also reports time, storage replacements and bytes read for
100,000 cache renewals with and without a retained shared view. These use CPU
memory and do not predict the cost of reading mapped GPU memory. To compare
an older implementation, pass its saved `ResourceHash.cpp` to `build.bat` and
run without `--bounded`; the snapshot checks still apply.

### inject

Run `pwsh inject/check_rejected_load.ps1 [-Dll <path>]` (default
`x64/Release/d3d11.dll`). It copies the DLL next to a `d3dx.ini` whose
`[Loader]` target matches nothing and loads it in a child process. The load
must fail with `ERROR_DLL_INIT_FAILED` and the process must survive the
unload. A namespace-scope `thread_local` that allocates in its constructor
breaks this: it is destroyed after the CRT heap is torn down.

Run `inject\check_hook_lifetime.bat` after an x64 Release build to check
that an inspection-only D3D11 mapping unloads, a forwarded export keeps its
code owner loaded, a second hook on the same function is refused, and
function hooks keep working next to other programs' hooks and after their
code is restored.
