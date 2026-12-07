# XXMI DLL

**XXMI DLL** is a fork of [3Dmigoto](https://github.com/bo3b/3Dmigoto/), a Direct3D 11 modding tool, developed as part of the **XXMI Project** by the [AGMG Community](https://discord.gg/agmg).

It provides rendering hooks, extensive graphics pipeline state tracking and an extended INI scripting environment. These capabilities make it a core component of the [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher/), enabling modding of XXMI-supported games and other compatible Direct3D 11 applications.

The project builds upon the original 3Dmigoto codebase with extensive architectural changes, performance optimizations, compatibility improvements and new functionality.

## Extended INI Language

XXMI DLL significantly extends the original 3DMigoto INI scripting system with new language constructs, runtime functionality and GPU resource manipulation capabilities.

- **Expressions:** Extended operators, HLSL-style mathematical and procedural functions, binary and enumeration literals.
- **Variables & Command Lists:** Expression-based initialization, locked variables, proxy references, chaining and callbacks.
- **Runtime Parameters:** Frame, draw call, dispatch, timing and FPS information.
- **Commands:** GPU resource readback (`store`), texture snapshots and restoration.
- **Resources:** Resource metadata, hashing, buffer regions, dynamic slot indexing, slot ranges and Stream Output.
- **Pools:** Indexed resource and variable storage with Ring, Static, FIFO and Spatial indexing strategies.
- **Filters:** Content-based texture identification and replacement using dHash, configurable confidence and format restrictions.
- **Input Layouts:** Vertex element format and offset overrides.

**Documentation:** [Expressions](docs/ini-language-extensions/expressions/README.md) · [Variables](docs/ini-language-extensions/variables/README.md) · [Commands](docs/ini-language-extensions/commands/README.md) · [Command Lists](docs/ini-language-extensions/command-lists/README.md) · [Runtime Parameters](docs/ini-language-extensions/parameters/README.md) · [Resources](docs/ini-language-extensions/resources/README.md) · [Input Layouts](docs/ini-language-extensions/input-layouts/README.md) · [Filters](docs/ini-language-extensions/filters/README.md) · [Pools](docs/ini-language-extensions/pools/README.md) · [Examples](docs/ini-language-extensions/examples/README.md)

## Runtime and Compatibility

- Optimized rendering pipeline and resource management.
- Reduced CPU overhead and improved texture override performance.
- Improved compatibility with third-party overlays.
- NVIDIA Smooth Motion support.
- Modernized hooking infrastructure and C++20 support.

## Other Features

* Periodic auto-saving of persistent variables to `d3dx_user.ini` (every minute by default).
* UTF-8 support for file paths and namespaces.

## Building from Source

See [Building XXMI DLL](docs/BUILDING.md) for prerequisites and build instructions.

## Special Thanks

- Chiri, [Bo3b](https://github.com/bo3b), [DarkStarSword](https://github.com/DarkStarSword) — for the monumental work behind the original 3dmigoto.
- [SilentNightSound](https://github.com/SilentNightSound) — for pioneering AGMG D3D modding and introducing foundational GIMI DLL features.
- [SinsOfSeven](https://github.com/SinsOfSeven) — for input on architecture decisions and original source analysis.
- [Satan1c](https://github.com/Satan1c) — for a lot of DLL feature and optimization additions.
- [Nurarihyon](https://github.com/NurarihyonMaou), [Scyll](https://gamebanana.com/members/2644630) — for contributions and optimization insights.
- [Leotorrez](https://github.com/leotorrez) & [Gustav0](https://github.com/Seris0/Gustav0) — for extensive testing and tireless listening to community feedback.
