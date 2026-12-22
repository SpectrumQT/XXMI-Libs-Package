# Install the fork with XXMI Launcher

**Nahida Desktop is optional.** This guide covers an existing [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher) installation on 64-bit Windows 10 or later. You can keep your mods, game settings, and launcher. The change applies to one game at a time.

## Manual installation

### 1. Locate the importer and back up your files

Select the game in XXMI Launcher. If this is a new installation, complete the importer's setup and launch the game once with the original DLL. Close the game before replacing files.

Open the game's `Mods` folder from XXMI Launcher, then go **up one level**. This is the importer folder. Check that it contains both `d3d11.dll` and `d3dx.ini`. Use this location even if you chose a custom installation path.

| Game                | Default folder under XXMI Launcher |
| ------------------- | ---------------------------------- |
| Genshin Impact      | `GIMI`                             |
| Honkai: Star Rail   | `SRMI`                             |
| Zenless Zone Zero   | `ZZMI`                             |
| Wuthering Waves     | `WWMI`                             |
| Arknights: Endfield | `EFMI`                             |

Copy the original `d3d11.dll` and any other DLLs you plan to replace to a backup folder outside the importer. Keep track of which files you add so you can [restore the original installation](#restore-the-original-installation).

### 2. Download the runtime

Open **Assets** on the [latest release of this fork](https://github.com/myparsleycat/XXMI-Libs-Package-Forked/releases/latest). For DirectX 11 alone, download `d3d11.dll`. If you use DirectX 12 or Vulkan, or are unsure which API the game uses, download all four DLLs from the same release.

| File                     | Purpose                                                                                       |
| ------------------------ | --------------------------------------------------------------------------------------------- |
| `d3d11.dll`              | Main runtime, required for every API                                                          |
| `dxcompiler.dll`         | Compiles mod shaders for DXIL-based DirectX 12 games and native Vulkan                        |
| `dxil.dll`               | Signs compiled DXIL shaders for DirectX 12                                                    |
| `SPIRV-Tools-shared.dll` | Supports [SPIR-V ShaderRegex](ini-language-extensions/spirv-shader-regex/README.md) on Vulkan |

Leave the launcher's `3dmloader.dll` and `d3dcompiler_47.dll` in place. Keep your existing `d3dx.ini` and `d3dx_user.ini` to preserve game settings and saved mod options. The [runtime manifest](runtime-dependencies.md) is for automated installers. Game-specific ZIPs are separate from the runtime.

### 3. Allow the fork and copy the files

In XXMI Launcher, select the game, enable **Settings → Advanced → Unsafe Mode**, and save the settings. Copy the downloaded DLLs into the importer folder from step 1. Replace the existing `d3d11.dll`.

#### Example GIMI folder with all four DLLs

```text
GIMI/
├── Core/
├── Mods/
├── d3d11.dll                ← replace
├── dxcompiler.dll           ← copy here
├── dxil.dll                 ← copy here
├── SPIRV-Tools-shared.dll   ← copy here
├── d3dcompiler_47.dll       ← keep
└── d3dx.ini                 ← keep
```

Do not copy the DLLs into `Mods`, the game directory, or the launcher's package cache.

#### DX11 mods on DX12 and Vulkan

The x64 DLL translates supported D3D11 ShaderRegex replacements for
ZZMI and WWMI on D3D12 and EFMI on Vulkan. Follow the runtime installation
steps above and keep the importer Core and the character mod.

1. Install the original DX11 dependencies required by the mod, including
   RabbitFX or KatFX when requested. Keep one enabled copy of each provider.
   Restore the original if a previous installation used a virtual provider.
2. Back up obsolete add-ons. Disable the old NativeMaterials directory
   and remove any explicit include pointing to it. Disable the old ZZMI
   DX12 Compatibility adapter as well. Skip the RabbitFX
   replacements in API-specific packages. Preserve any unrelated files
   your mod uses. The DLL no longer reads the adapter settings
   `rabbitfx_compatibility` and `material_profile`.
3. Restart the game after replacing the DLL or changing graphics APIs.
   After changing an INI, reload with F10 and check the character again.
   Toggle the mod off and on. Check that textures and effects stop on
   other characters, in menus and on later draws.

See [DX11 shader compatibility](unified-shader.md) for tested configurations,
diagnostic steps and known limits.

### 4. Verify the loaded DLL

Launch the game as usual through XXMI Launcher. To check the installed version, right-click the importer's `d3d11.dll` in File Explorer and open **Properties → Details → File version**.

To confirm which DLL the game loaded, open `d3d11_log.txt` in the importer folder and check that it was updated on the latest launch. Look for the release version after `D3D11 DLL starting init - v` and the importer path on the `3DMigoto path` line.

If logging is off, open the game's settings tab and set **Logging → Log File Output Verbosity** to **Warning**. Restart the game and check the log, then restore your previous logging setting.

## Configuration

You can leave **Manage XXMI DLL Config** enabled. It lets the launcher write game-specific settings to `d3dx.ini` at launch. No additional INI entries are required for the defaults below.

- **DirectX 11** games keep their existing rendering path. To restrict the runtime to DirectX 11, set `extended_rendering = 0` under `[Rendering]` and restart the game.
- **DirectX 12 and Vulkan** support is experimental. The default `extended_rendering = 1` detects the API the game uses. Switching APIs may require different game launch options and compatible mods. Native Vulkan requires a SPIR-V-capable `dxcompiler.dll`. If unavailable, the runtime falls back to the D3D12 backend, which requires the driver to present through a D3D12 swap chain.
- [DirectX 12 ray tracing](dx12-ray-tracing.md) defaults to automatic tracking for direct WWMI and ZZMI imports. The guide covers startup tracking, disabling replacements and capturing diagnostic logs.
- **Nahida Desktop integration** is off by default (`channel = 0` under `[Desktop]`). The [desktop channel](desktop-channel.md) is only needed for features such as live variable control and the Desktop overlay.

## Update the fork

XXMI Launcher does not update this fork automatically. Close the game, keep your original backup, and repeat the [download](#2-download-the-runtime), copy, and verification steps for each importer using the fork. Check the release notes for changes to the required files.

## Restore the original installation

1. Close the game. Restore the files you backed up and remove only the DLLs you added for the fork.
2. Select the game in XXMI Launcher and turn off **Settings → Advanced → Unsafe Mode**.
3. Launch the game. If the original DLL is missing or the launcher reports a mismatch, use the launcher's **Repair** option to restore the official package.

## Troubleshooting

| Symptom                                                     | What to check                                                                                                                                                                                    |
| ----------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| The launcher shows `X.X.X` or an unrecognized DLL.          | The launcher may not recognize a third-party build. [Check the loaded DLL](#4-verify-the-loaded-dll) against the release you installed. If you did not install it, restore the official package. |
| The launcher requests a repair or the original DLL returns. | Check the selected game, its **Unsafe Mode** setting, and the importer folder. A repair can restore the official DLL.                                                                            |
| Mods stop working after switching APIs.                     | Check the mod's supported APIs and launch options. Try the previous API with the same mods.                                                                                                      |
| Shader compilation fails.                                   | Check that the required DLLs are next to `d3d11.dll` and come from the same release. Check `d3d11_log.txt` for missing libraries or shader errors.                                               |

## Frequently asked questions

**Do I need to reinstall my mods for every game?**

No. Leave each `Mods` folder in place. Repeat the installation only for games where you want to use this fork.

**Is this an official XXMI release?**

This fork is maintained independently. Report issues specific to the fork in [this repository](https://github.com/myparsleycat/XXMI-Libs-Package-Forked/issues) with the game, rendering API, DLL version, and steps to reproduce the problem.
