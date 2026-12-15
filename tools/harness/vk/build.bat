@echo off
call "%~dp0..\common\msvc.bat" || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not defined VULKAN_SDK (
	echo VULKAN_SDK is not set: install the Vulkan SDK for glslangValidator
	exit /b 1
)
set "glslang=%VULKAN_SDK%\Bin\glslangValidator.exe"
"%glslang%" -V -S vert -o bin\vs.spv shader.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\ps.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_MRT -o bin\ps_mrt.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_SIGNAL -o bin\ps_signal.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BIAS -o bin\ps_bias.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_DIRECT -o bin\ps_direct.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BRANCH -o bin\ps_branch.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S comp -o bin\cs.spv shader.comp >nul || exit /b 1
"%glslang%" -V -S vert -o bin\efmi_vs.spv efmi.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\efmi_ps.spv efmi.frag >nul || exit /b 1
cl /nologo /std:c++23 /Zc:__cplusplus /O2 /EHsc /W3 /Zi /I..\..\..\Vulkan-Headers\include /Fe:bin\harness.exe /Fo:bin\ /Fd:bin\harness.pdb harness.cpp user32.lib
