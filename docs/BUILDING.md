# Building XXMI-Libs-Package

## Prerequisites

- Windows 10/11
- Visual Studio 2022 (or VS 2022 Build Tools) with the C++ desktop workload and MSVC v143
- Git for Windows
- Internet access on the first build (for vcpkg and package downloads)

## Fresh checkout

Clone the repository with its pinned source dependencies:

```powershell
git clone --branch experimental --recurse-submodules https://github.com/SpectrumQT/XXMI-Libs-Package.git
cd XXMI-Libs-Package
```

The project also initializes/updates its pinned submodules as part of dependency restoration, so a normal clone works too.

## Build directly in Visual Studio

Open `StereovisionHacks.sln` in Visual Studio 2022, select `x64` and `Debug` (or `Release` / `Zip Release`), then select **Build > Build Solution**.

On the first build, the `DirectX11` project automatically:
1. Initializes the source submodules at the exact commits recorded by the repository.
2. Downloads the vcpkg source checkout pinned by `builtin-baseline` in `vcpkg.json`.
3. Bootstraps vcpkg and builds DirectXTK, DirectXTex, MinHook, and PCRE2.
4. Installs the dependencies into the repository-local `vcpkg-installed/` directory.
5. Continues with the normal C++ compile and link.

The initial build requires network access and can take a while because vcpkg builds the native libraries. Later builds perform a quick dependency fingerprint/library check and skip restoration unless the manifest, vcpkg configuration, overlay triplet, or submodule pins change.

No manual environment setup, global `VCPKG_ROOT`, Developer PowerShell, or separate restore command is required when building from the IDE. Visual Studio's own MSVC/Windows SDK installation is still required.

## Command-line build

Run from a Visual Studio Developer PowerShell:

```powershell
# Automatically checks/restores dependencies before building:
.\tools\build.ps1 -Configuration Debug -Rebuild

# Or build the release package:
.\tools\build.ps1 -Configuration "Zip Release" -Rebuild
```

To restore dependencies explicitly without compiling:

```powershell
.\tools\restore-deps.ps1
```

## Dependency layout

The restore script checks out the vcpkg revision specified by `builtin-baseline` in `vcpkg.json`, initializes the source submodules, and installs all vcpkg dependencies into the repository-local `vcpkg-installed/` directory using the custom `x64-windows-static` overlay triplet.

DirectXTK (with XAudio 2.9 enabled), DirectXTex, MinHook, and PCRE2 (with JIT enabled) share that single installation tree. Their headers and libraries are consumed by `DirectX11.vcxproj`; no compiled vcpkg artifacts are tracked in Git.

## Dependency updates

- Update the vcpkg registry baseline and package overrides in `vcpkg.json` together.
- Update submodule commits explicitly, review the source changes, and commit the changed gitlinks.
- Keep `vcpkg-overlays/triplets/x64-windows-static.cmake` as the authority for static CRT/static library linkage and DirectXTK/PCRE2 build options.

The generated `vcpkg-installed/` and local `.tools/` directories are ignored by Git.
