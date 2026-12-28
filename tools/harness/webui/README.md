# Web menu engine checks

Use an isolated build directory. From the root of a source checkout in a Visual Studio 2026 developer shell, run the following commands.

```powershell
./tools/harness/cpu/dx11/build.bat
./tools/harness/dx12/build.bat
msbuild StereovisionHacks.sln -target:DirectX11 -p:Configuration=Release -p:Platform=x64 "-p:ForceImportBeforeCppTargets=$PWD\tools\harness\webui\Probe.targets"
python -B tools/harness/webui/check.py
```

The last build replaces the WebView2 host with a test endpoint that accepts a live harness HWND even in the background. All builds with `Probe.targets` export `WebUIProbe`. Never package or install them. Rebuild normally before preparing release binaries.

The checks load the [sample mod](../../../testdata/webui/Wardrobe/Wardrobe.ini) with temporary settings and use actual importer frame processing. WARP covers INI resolution, variable and action effects, transitions, Desktop trials and persisted reloads. The DX12 harness queues a request immediately before generated presents, then inspects the same variables after the repeats, after the optional external frame marker and after the next normal present. It requires a working D3D12 adapter. These checks exercise the engine independently of browser startup, desktop focus and pointer capture.

## Interactive composition checks

Run on an interactive Windows desktop with a working GPU, Windows Graphics Capture and the x64 Evergreen Runtime. The test creates its own window and temporary browser profile. The startup failure case terminates the harness's new WebView2 child process.

```powershell
./tools/harness/webui/build.bat
msbuild StereovisionHacks.sln -target:DirectX11 -p:Configuration=Release -p:Platform=x64 "-p:ForceImportBeforeCppTargets=$PWD\tools\harness\webui\Probe.targets" -p:WebUIRealHost=true
python -B tools/harness/webui/composition.py
```

The CPU harness supplies a virtual foreground window and simulated system cursor states. The `visible` check captures a panel opened with a hidden cursor. The `pointer` check switches between a hidden cursor, a one-pixel clip and a movable cursor on the same document. It checks pass-through, control changes and ownership of releases across cursor changes without relying on a game-specific shortcut. It dispatches messages to its own window procedure and reports whether the simulated game received each one. The pointer fixture uses a fixed layout at 96 DPI. The assertions read back the mod's variables and its change counter after choice, range and Reset operations. The same button is bound to a mod key to check that polling cannot trigger an extra command during a web gesture.

The `drag` case checks a CSS handle using Windows Graphics Capture during and after movement. It checks input at both the old and new positions, a confined cursor during capture, clamping at the top left, a clickable Close button and position retention on reopen. It then checks restoration across F10 and a fresh harness process. With `persist_position = 0`, the same test checks the configured anchor after F10 and ensures that a temporary move leaves the previously saved position intact when storage is re-enabled.

The `linked-mods` and `linked-entry` tests need a local filesystem with directory junction support and Python 3.12 or later. They check that the launcher can relocate the mod library while a mod cannot redirect its UI directory. Both targets live in the test fixture.

Pass individual cases as arguments, for example `python -B tools/harness/webui/composition.py pointer cancel focus capture`. For the existing Desktop and wheel suites build the CPU, DX12 and Vulkan harnesses, then run `bash tools/harness/cpu/dx11/desktop/check.sh` and `bash tools/harness/common/check_wheel.sh` from the repository root. Each independent run needs its own user INI because the fixture persists outfit and intensity.

The `lazy` case omits `enable_web_ui` and starts with a mod that declares no menu. It checks that neither a browser process nor a profile appears before or after adding Wardrobe with F10. Opening Wardrobe must start the browser.

The `lifecycle` case opens a panel, suspends it, reopens it, switches mods and reloads the configuration. It checks the document generation, browser identity, capture ownership and eventual browser exit. Run `python -B tools/harness/webui/composition.py stress` for 100 cycles. This longer check samples the browser process tree after each switch. The harness uses a three-second idle setting for these cases and releases the browser immediately for other cases.
