# Building XXMI DLL

## Requirements

- Windows 10 or Windows 11 (x64)
- Visual Studio 2022 or Visual Studio 2022 Build Tools with the following components:
  - ***Desktop development with C++** workload
  - **MSVC v143** C++ build tools
  - **Windows 10 SDK** or **Windows 11 SDK**
- [Git for Windows](https://git-scm.com/download/win)
- Internet access for the initial dependency download

## Clone the Repository

Clone the repository using Git, including its submodules:

```powershell
git clone --branch master --recurse-submodules https://github.com/SpectrumQT/XXMI-Libs-Package.git
cd XXMI-Libs-Package
```

**Important:** Use a normal, full Git clone. Do not use GitHub's **Download ZIP** option or a shallow clone (`--depth 1`). Submodules restoration and version generation requires valid Git metadata.

The `master` branch is the recommended starting point for a standard build. Use another branch only when you specifically intend to build that branch's development state.

## Build in Visual Studio

1. Open `StereovisionHacks.sln` in Visual Studio 2022.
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

Subsequent builds check the dependency state and skip restoration when the pinned inputs and installed libraries are already up to date.

## Command-Line Build

Open **Developer PowerShell for Visual Studio 2022**, navigate to the repository root, and run the desired build command.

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
- MinHook
- PCRE2, with JIT enabled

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
