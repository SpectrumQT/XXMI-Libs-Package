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

#### RabbitFX material profiles

For [native RabbitFX compatibility](ini-language-extensions/materials/README.md#rabbitfx-compatibility),
download one ZIP from the **same release** as `d3d11.dll`. This also works with a
manually installed runtime in Nahida Desktop. Skip this step if you already
have a managed copy or want to keep the original RabbitFX implementation.

| Importer | Release asset |
| --- | --- |
| EFMI | `NativeMaterials-EFMI.zip` |
| WWMI | `NativeMaterials-WWMI.zip` |
| ZZMI | `NativeMaterials-ZZMI.zip` |

Extract directly into the importer's **Mods** directory. For EFMI the files are

```text
Mods/NativeMaterials/EFMI.ini
Mods/NativeMaterials/RabbitFXProfiles.ini
Mods/NativeMaterials/TexturePolicy.ini
```

Keep existing RabbitFX and character mods. Leave `material-profiles.json` on
the release page. It is for installers. Press **F10** to reload INIs after
changing only the profile. Restart the game after replacing the DLL.

When updating, move the previous profile folder outside the included directories
before extracting its replacement. Keep any custom rules separately. Install
only one copy, including any profiles you previously copied from the source
tree. To undo the manual installation, move that folder out of `Mods` and
reload. If you have the original RabbitFX installed, setting
`rabbitfx_compatibility = off` under `[Rendering]` also disables conversion.

If textures are unchanged, inspect the `RabbitFX:` messages in the info log.
Check that the importer matches the ZIP, the three INIs are enabled, and the
installed RabbitFX version is supported. A successful conversion identifies
the active profile. Individual shader passes can still require [local texture
rules](ini-language-extensions/materials/README.md#per-mod-rabbitfx-textures).

### 4. Verify the loaded DLL

Launch the game as usual through XXMI Launcher. To check the installed version, right-click the importer's `d3d11.dll` in File Explorer and open **Properties → Details → File version**.

To confirm which DLL the game loaded, open `d3d11_log.txt` in the importer folder and check that it was updated on the latest launch. Look for the release version after `D3D11 DLL starting init - v` and the importer path on the `3DMigoto path` line.

If logging is off, open the game's settings tab and set **Logging → Log File Output Verbosity** to **Warning**. Restart the game and check the log, then restore your previous logging setting.

## Configuration

You can leave **Manage XXMI DLL Config** enabled. It lets the launcher write game-specific settings to `d3dx.ini` at launch. No additional INI entries are required for the defaults below.

- **DirectX 11** games keep their existing rendering path. To restrict the runtime to DirectX 11, set `extended_rendering = 0` under `[Rendering]` and restart the game.
- **DirectX 12 and Vulkan** support is experimental. The default `extended_rendering = 1` detects the API the game uses. Switching APIs may require different game launch options and compatible mods. Native Vulkan requires a SPIR-V-capable `dxcompiler.dll`. If unavailable, the runtime falls back to the D3D12 backend, which requires the driver to present through a D3D12 swap chain.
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
