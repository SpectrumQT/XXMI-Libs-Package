# DirectX 12 ray tracing in WWMI and ZZMI

> [!NOTE]
> **[Fork extension](ini-language-extensions/README.md)** — The D3D12 ray tracing settings below require the fork. Existing D3D11 mesh overrides can also be used with upstream XXMI.

WWMI can apply mods to supported skinned character draws. ZZMI can use
modded geometry and materials in supported reflections. Check the main
view and the reflection separately when reporting a problem.

## Configuration

Set `dx12_ray_tracing` under `[Rendering]` in the importer's `d3dx.ini`
and restart the game. This setting controls mod handling. Use the game's
graphics settings to enable ray tracing.

| Value | Behavior |
| --- | --- |
| `0` | Disable ray-tracing replacements and character registration. Turn off diagnostics as well to skip ray-tracing metadata collection. |
| `1` | Track from startup. Use this if the first ray-traced frame needs mod data. |
| `2` | Start tracking after the game submits ray-tracing work. Suspend after 120 consecutive presents without it. |

Direct `[Include]` entries under `Core\WWMI` or `Core\ZZMI` default to
`2`. Other layouts default to `0`.

Automatic mode detects acceleration structure builds and direct or indirect
ray dispatches. Some games still submit these commands with a graphics
option turned off. While idle, the runtime retains shader and descriptor
metadata. After startup or suspension, the first submission can show
original geometry. Tracking resumes on command lists created or reset
after the next present.

## Diagnostics

Enable only the options needed under `[Hunting]` before starting the game.
All four default to off. Disable them and restart before measuring performance.

| Option set to `1` | Result |
| --- | --- |
| `dx12_trace_rays` | Sample ray bindings and acceleration structures in `dx12_rays.jsonl`. |
| `dx12_trace_ray_meshes` | Include mesh data in the ray trace. Requires `dx12_trace_rays`. |
| `dx12_ray_diagnostics` | Record skin-cache draw decisions in `dx12_raster.jsonl`. Requires raster handling. |
| `dx12_ray_capture` | Save screenshots and a timeline under `dx12_diagnostics/`. Requires `dx12_ray_diagnostics`. |

To isolate a rendering problem, override `dx12_ray_visibility`,
`dx12_ray_materials`, `dx12_ray_registration` or `dx12_ray_raster` under
`[Hunting]`. Materials require visibility. Remove overrides after testing.

Keep the scene visible for at least 300 presents while tracking is active
so the trace can sample it. Copy the files from beside the loaded DLL
before restarting. Keep each run separate and review mod paths and visible
game UI before sharing.

Run the [trace analyzer](../tools/harness/dx12/analyze_rays.py) from the
repository root with the paths to the saved logs. For intermittent WWMI
issues, use the frame number from the raster log or capture timeline.

```powershell
python tools/harness/dx12/analyze_rays.py dx12_rays.jsonl
python tools/harness/dx12/analyze_rays.py dx12_raster.jsonl --raster --frame 307 --radius 30
```

## Runtime verification

On a DXR 1.1 adapter with Graphics Tools installed, build the x64 Release
DLL and run these commands from [the skin harness](../tools/harness/skin/).
The automatic case checks suspension and recovery across 150 presents
without ray-tracing work.

```powershell
.\build.bat
& "C:\Program Files\Git\bin\bash.exe" setup.sh run '' Rendering.dx12_ray_tracing=2
python check_rays.py --runtime --automatic --visibility --registration --materials --raster
```
