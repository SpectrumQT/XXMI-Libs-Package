@echo off
setlocal
call "%~dp0..\common\msvc.bat" || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
cl /nologo /std:c++23 /Zc:__cplusplus /O2 /EHsc /W3 /Zi /FIWindows.h /I..\..\.. /I..\..\..\Vulkan-Headers\include /Fe:bin\spirv_shader_check.exe /Fo:bin\ /Fd:bin\spirv_shader_check.pdb spirv_shader_check.cpp ..\..\..\DirectX11\dx12\HlslSignature.cpp ..\..\..\DirectX11\vk\shim\VkShimShader.cpp ..\..\..\DirectX11\vk\Spirv.cpp ole32.lib
