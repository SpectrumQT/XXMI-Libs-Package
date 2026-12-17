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
"%VULKAN_SDK%\Bin\spirv-link.exe" --target-env vulkan1.0 bin\ps.spv bin\vs.spv -o bin\ps_multi.spv || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_MRT -o bin\ps_mrt.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_SIGNAL -o bin\ps_signal.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BIAS -o bin\ps_bias.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UV -o bin\ps_uv.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_DECODE=3 -o bin\ps_decode.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_DECODE=2 -o bin\ps_decode_blue.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_PAIR -o bin\ps_pair.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_PAIR -DMATERIAL_GAP -o bin\ps_pair_gap.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_PAIR -DPAIR_HIDDEN -o bin\ps_pair-hidden.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_PAIR -DPAIR_SAME -o bin\ps_pair-same.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_PAIR -DPAIR_DISTINCT -o bin\ps_pair-distinct.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_DYNAMIC -o bin\ps_dynamic.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_REPEAT -o bin\ps_repeat.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_SCALED -o bin\ps_scaled.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_GUARD -o bin\ps_guard.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_PREDICATE -o bin\ps_predicate.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_COMBINED -o bin\ps_combined.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_PRIOR -o bin\ps_prior.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_PRODUCT -o bin\vs_product.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_PRODUCT -DMATERIAL_SELECTED -o bin\vs_selected.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_DOT=1 -o bin\vs_dot.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_DOT=2 -o bin\vs_dot_swapped.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_TRANSLATION=1 -o bin\vs_translation.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_TRANSLATION=2 -o bin\vs_translation_chain.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S vert -DMATERIAL_TRANSLATION=3 -o bin\vs_translation_parallel.spv shader.vert >nul || exit /b 1
"%glslang%" -V -S vert -DMATERIAL_VIEW -o bin\vs_view.spv shader.vert >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UNIT -DMATERIAL_MRT -DMATERIAL_OUTPUTS=1 -o bin\ps_outputs.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UNIT -DMATERIAL_MRT -DMATERIAL_OUTPUTS=2 -o bin\ps_outputs_packed.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UNIT -DMATERIAL_MRT -DMATERIAL_OUTPUTS=3 -o bin\ps_outputs_conflict.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_VIEW=1 -o bin\ps_view.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_VIEW=2 -o bin\ps_view_packed.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_VIEW=3 -o bin\ps_view_ambiguous.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_OFFSET -o bin\ps_offset.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_DITHER -o bin\ps_dither.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_LIMITS -o bin\ps_limits.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UNIT -o bin\ps_unit.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_UNIT -DUNIT_PARTIAL_OUTPUT -o bin\ps_unit_partial_output.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_MATRIX=1 -o bin\ps_matrix.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_MATRIX=2 -o bin\ps_unnormalized.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_MODULATED -o bin\ps_modulated.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_DIRECT -o bin\ps_direct.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BRANCH -o bin\ps_branch.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_NORMAL -o bin\ps_normal.spv shader.frag >nul || exit /b 1
"%glslang%" -V -Os -S frag -DMATERIAL_NORMAL -DAMBIGUOUS_NORMAL -o bin\ps_ambiguous.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S comp -o bin\cs.spv shader.comp >nul || exit /b 1
"%glslang%" -V -S vert -o bin\efmi_vs.spv efmi.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\efmi_ps.spv efmi.frag >nul || exit /b 1
cl /nologo /std:c++23 /Zc:__cplusplus /O2 /EHsc /W3 /Zi /I..\..\..\Vulkan-Headers\include /Fe:bin\harness.exe /Fo:bin\ /Fd:bin\harness.pdb harness.cpp user32.lib
