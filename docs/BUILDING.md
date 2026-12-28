# Building XXMI DLL

## Requirements

- Windows 10 or Windows 11 (x64)
- Visual Studio 2026 18.12 or later with the following components:
  - **Desktop development with C++** workload
  - **MSVC 14.52 or later** C++ build tools (v145, C++23)
  - **Windows SDK 10.0.26100.0**
- CMake 3.28 or later to build SafetyHook and Zydis
- Visual Studio LLVM component with Clang 22 or later for the x64 Zip Release build of InjectorLib
- [Git for Windows](https://git-scm.com/download/win)
- Internet access for the initial dependency download

## Clone the Repository

Clone the repository using Git, including its submodules:

```powershell
git clone --branch master --recurse-submodules https://github.com/myparsleycat/XXMI-Libs-Package-Forked.git
cd XXMI-Libs-Package-Forked
```

**Important:** Use a normal, full Git clone. Do not use GitHub's **Download ZIP** option or a shallow clone (`--depth 1`). Submodules restoration and version generation requires valid Git metadata.

The `master` branch is the recommended starting point for a standard build. Use another branch only when you specifically intend to build that branch's development state.

## Build in Visual Studio

1. Open `StereovisionHacks.sln` in Visual Studio 2026.
2. Select the `x64` platform.
3. Select one of the following configurations:
   - `Release` — optimized release build.
   - `Zip Release` — optimized release configuration for packaging.
   - `Debug` — debug build with additional diagnostics.
4. Select **Build → Build Solution**.

### Automatic Dependency Restoration

The project automatically checks and restores its dependencies before compiling.

On the first build, this process:

1. Initializes and updates the Git submodules at their pinned commits.
2. Clones the vcpkg repository and checks out the revision pinned in `vcpkg.json`.
3. Bootstraps vcpkg.
4. Builds and installs the required native dependencies.
5. Generates the version header from the repository's Git metadata.
6. Continues with the normal compilation and linking process.

The first build requires internet access and takes longer while vcpkg downloads and builds the dependencies.

Dependencies are installed locally in `vcpkg-installed/`, while the vcpkg checkout is stored in `.tools/vcpkg/`.

The DirectX11 project restores the pinned Microsoft.Web.WebView2 SDK from NuGet into `build/WebView2/`. [WebView2.targets](../tools/msbuild/WebView2.targets) checks the archive's SHA-256 digest before extraction. This step is independent of vcpkg. The x64 loader is linked statically. The DLL embeds the package's `LICENSE.txt` and `NOTICE.txt` as the `WEBVIEW2_LICENSE` and `WEBVIEW2_NOTICE` RCDATA resources. Keep both notices with the loader when redistributing it.

The SDK does not install a browser. The optional [web menus](webview2-mod-ui-preview-v1.md) require the Evergreen WebView2 Runtime on the game computer. Building the DLL and running the [engine harness](../tools/harness/webui/README.md) do not require the runtime.

Subsequent builds check the dependency state and skip restoration when the pinned inputs and installed libraries are already up to date.

## Command-Line Build

Open **Developer PowerShell for Visual Studio 2026**, navigate to the repository root, and run the desired build command.

Release:

```powershell
.\tools\build.ps1 -Configuration Release -Rebuild
```

Zip Release:

```powershell
.\tools\build.ps1 -Configuration "Zip Release" -Rebuild
```

Debug:

```powershell
.\tools\build.ps1 -Configuration Debug -Rebuild
```

The build script invokes MSBuild and performs dependency restoration automatically.

To restore dependencies without compiling:

```powershell
.\tools\restore-deps.ps1
```

This step is optional when building through Visual Studio or `tools/build.ps1`, because dependency restoration is already integrated into the normal build process.

## Dependencies

The project uses two Git submodules:

- **DirectX-Headers** — Microsoft DirectX headers.
- **utfcpp** — UTF-8 conversion and string handling.

Native package dependencies are managed through the pinned vcpkg manifest:

- DirectXTK, with XAudio 2.9 support
- DirectXTex
- PCRE2, with JIT enabled

SafetyHook and Zydis are built from pinned sources by the project.

Dependency versions, the vcpkg baseline, and build options are maintained in `vcpkg.json`, `vcpkg-configuration.json`, and `vcpkg-overlays/`.

Do not manually replace these dependencies with arbitrary versions. Update the pinned configuration when intentionally changing dependency versions.

## Build Output

The compiled DLL and supporting files are placed in the corresponding configuration directory:

| Configuration | Output directory |
|---|---|
| Debug | `x64/Debug/` |
| Release | `x64/Release/` |
| Zip Release | `x64/Zip Release/` |

The main Direct3D 11 library is named `d3d11.dll`.
