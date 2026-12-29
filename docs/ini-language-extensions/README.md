# Extended INI Language

**XXMI DLL** extends the 3DMigoto INI scripting system with additional functionality:

* [Commands](commands/README.md) — new commands
* [Command Lists](command-lists/README.md) — extended recursion and callback support
* [Runtime Parameters](parameters/README.md) — new values provided by the runtime
* [Expressions](expressions/README.md) — new operators and functions
* [Variables](variables/README.md) — extended variable declarations and read-only mode
* [Resources](resources/README.md) — resource metadata, buffer region and slot range support
* [Materials](materials/README.md) — draw-scoped textures, cutout, emission and [DX11 shader compatibility](../unified-shader.md)
* [Sampler States](resources/sampler-states.md) — sampler state resources and `ps-s0` style sampler slot bindings
* [Sound Effects](sound-effects.md) — MP3 and WAV playback from commands and conditions
* [Video Textures](resources/video-textures.md) — video files played into texture resources
* [Filters](filters/README.md) — reusable resource-matching criteria, currently focused on dHash-based texture identification and filtering
* [Pools](pools/README.md) — indexed storage for resources and variables
* [Input Layouts](input-layouts/README.md) — vertex input layout overrides
* [Shader Fingerprints](shader-fingerprints/README.md) — select original shaders across updates, gate patches and validate whole-shader replacements
* [SPIR-V Shader Regex](spirv-shader-regex/README.md) — ShaderRegex patches for Vulkan vertex and pixel shaders
* [DXIL Shader Regex](dxil-shader-regex/README.md) — ShaderRegex patches for Direct3D 12 shaders
* [Examples](examples/README.md) — practical scripts combining the extensions above
