Build from the repository root with `cmd /c tools\harness\vk-shader\build.bat`.
Run `python -I tools\harness\vk-shader\check.py <mods root> [--dxc <dxcompiler.dll>] [--fxc <fxc.exe>]`.

The checker compiles the HLSL shaders referenced by mod INIs. It validates Vulkan 1.2 SPIR-V, storage-image formats and capabilities, removal of DXC Google metadata, and register mappings in the reflection JSON.
For resources with the same name, it compares the reflected register against the FXC Shader Model 5 listing. A register mismatch fails the job. Each run reports resources found by only one compiler and shaders FXC could not compile.
It uses `Dependencies\dxcompiler.dll`, the newest Windows 10 SDK x64 `fxc.exe`, and the tools under `%VULKAN_SDK%\Bin` by default. If `VULKAN_SDK` is unset, it uses `C:\VulkanSDK\1.4.363.0`. SPIR-V, JSON, FXC listings, and shader objects are written under `run/`.
