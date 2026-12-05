# Building XXMI-Libs-Package

## Prerequisites

- Windows 10/11
- Visual Studio 2022 (or VS 2022 Build Tools) with the C++ desktop workload
- Git
- PowerShell 5.1 or PowerShell 7

## Fresh checkout

Clone the repository with its pinned source dependencies:

\`\`\`powershell
git clone --recurse-submodules https://github.com/SpectrumQT/XXMI-Libs-Package.git
cd XXMI-Libs-Package
\`\`\`

To initialize or restore the source dependencies later:

\`\`\`powershell
git submodule update --init --recursive
\`\`\`

## Restore and build

Run from a Visual Studio Developer PowerShell:

\`\`\`powershell
.\\tools\\restore-deps.ps1
.\\tools\\build.ps1 -Configuration "Zip Release" -SkipDependencyRestore -Rebuild
\`\`\`

Or run the build script without the skip switch; it restores dependencies automatically:

\`\`\`powershell
.\\tools\\build.ps1 -Configuration Release -Rebuild
\`\`\`

The restore script checks out the vcpkg revision specified by \`builtin-baseline\` in \`vcpkg.json\`, initializes the source submodules, and installs all vcpkg dependencies into the repository-local \`vcpkg-installed/\` directory using the custom \`x64-windows-static\` overlay triplet.

DirectXTK (with XAudio 2.9 enabled), DirectXTex, MinHook, and PCRE2 (with JIT enabled) share that single installation tree. Their headers and libraries are consumed by \`DirectX11.vcxproj\`; no compiled vcpkg artifacts are tracked in Git.

## Dependency updates

- Update the vcpkg registry baseline and package overrides in \`vcpkg.json\` together.
- Update submodule commits explicitly, review the source changes, and commit the changed gitlinks.
- Keep \`vcpkg-overlays/triplets/x64-windows-static.cmake\` as the authority for static CRT/static library linkage and DirectXTK/PCRE2 build options.

The generated \`vcpkg-installed/\` and local \`.tools/\` directories are ignored by Git.
