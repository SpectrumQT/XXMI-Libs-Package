@echo off
call "%~dp0..\common\msvc.bat" || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
set "dx12=..\..\..\DirectX11\dx12"
set "dxc=%WindowsSdkVerBinPath%x64\dxc.exe"
if not exist "%dxc%" goto no_dxc
"%dxc%" -nologo -T cs_6_6 -Fh bin\query_bindings.h -Vn query_bindings query_bindings.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_6 -Fh bin\hit_bindings.h -Vn hit_bindings hit_bindings.hlsl || exit /b 1
cl /nologo /std:c++23 /I..\..\.. /Ibin /DNOMINMAX /EHsc /Fe:bin\ray_mesh.exe /Fo:bin\ ray_mesh.cpp %dx12%\RayMesh.cpp %dx12%\RayGeometry.cpp %dx12%\DxilMetadata.cpp %dx12%\SkinMeshTracker.cpp dxcompiler.lib || exit /b 1
set "PATH=%WindowsSdkVerBinPath%x64;%PATH%"
bin\ray_mesh.exe || exit /b 1
"%dxc%" -nologo -T lib_6_5 -D TRACE_PARTS -Fo bin\parts.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -D TRACE_PARTS -D TRACE_SURFACE -Fo bin\surface.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -D TRACE_PARTS -D PART_PRIMITIVES -Fo bin\primitives.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -Fo bin\rays.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -DSTRUCTURED_STREAM=1 -Fo bin\rays_structured.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -DSTRUCTURED_STREAM=1 -DDRAW_SURFACE=1 -Fo bin\rays_draw.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T lib_6_5 -DCBV_STREAM=1 -Fo bin\rays_cbv.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_5 -E Query -D INLINE_QUERY -Fo bin\query.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_5 -E Query -D INLINE_QUERY -D VISIBILITY_ONLY -Fo bin\visibility.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_5 -E Query -D INLINE_QUERY -D VISIBILITY_ONLY -D CULL=RAY_FLAG_CULL_BACK_FACING_TRIANGLES -Fo bin\visibility_back.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_5 -E Query -D INLINE_QUERY -D VISIBILITY_ONLY -D CULL=RAY_FLAG_CULL_FRONT_FACING_TRIANGLES -Fo bin\visibility_front.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_5 -E Fullscreen -D INLINE_QUERY -Fo bin\query_vs.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_5 -E Pixel -D INLINE_QUERY -Fo bin\query_ps.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_0 -E WritePositions -D POSITIONS -Fo bin\positions.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_0 -E WritePositions -D POSITIONS -D EXTRA_STREAM -Fo bin\positions_extra.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E CacheVertex -D CACHE_VERTEX -Fo bin\cache_vs.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E CacheVertex -D CACHE_VERTEX -D CURRENT_ONLY -Fo bin\cache_current.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_0 -E CachePixel -D CACHE_VERTEX -Fo bin\cache_ps.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E PoseVertex -D POSE_VERTEX -Fo bin\pose_vs.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E FetchPose -D FETCH_POSE -Fo bin\fetch_vs.cso rays.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_0 -E main -Fo bin\skin_cs.cso skin_cs.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_0 -E main -D RIGID -Fo bin\skin_rigid_cs.cso skin_cs.hlsl || exit /b 1
"%dxc%" -nologo -T cs_6_0 -E main -D MERGED -Fo bin\skin_merged_cs.cso skin_cs.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -Fo bin\lod_vs.cso lod.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_0 -E ps -Fo bin\lod_ps.cso lod.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -Fo bin\draw_vs.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D UV -Fo bin\draw_vs_uv.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D UNUSED_UV -Fo bin\draw_vs_unused_uv.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D MERGED -Fo bin\draw_vs_merged.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D CAPTURE -Fo bin\draw_vs_capture.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_0 -E ps -D CAPTURE -Fo bin\draw_ps_capture.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D PLACE -Fo bin\draw_vs_place.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_0 -E ps -Fo bin\draw_ps.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T vs_6_0 -E vs -D BINDINGS -Fo bin\draw_vs_bindings.cso draw.hlsl || exit /b 1
"%dxc%" -nologo -T ps_6_0 -E ps -D BINDINGS -Fo bin\draw_ps_bindings.cso draw.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RayInstanceShader.h /Vn ray_instance_shader %dx12%\RayInstance.hlsl || exit /b 1
"%dxc%" -T cs_6_5 -Gis -Fh bin\RayMaterialShader.h -Vn ray_material_shader %dx12%\RayMaterial.hlsl || exit /b 1
"%dxc%" -T cs_6_5 -Gis -D UINT_MAP -Fh bin\RayMaterialUintShader.h -Vn ray_material_uint_shader %dx12%\RayMaterial.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RayDispatchShader.h /Vn ray_dispatch_shader %dx12%\RayDispatch.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RayGeometryCopyShader.h /Vn ray_geometry_copy_shader %dx12%\RayGeometryCopy.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RayTablesShader.h /Vn ray_tables_shader %dx12%\RayTables.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RayIndexBoundsShader.h /Vn ray_index_bounds_shader %dx12%\RayIndexBounds.hlsl || exit /b 1
fxc /nologo /T cs_5_0 /E main /Fh bin\RaySkinShader.h /Vn ray_skin_shader %dx12%\RaySkin.hlsl || exit /b 1
cl /nologo /std:c++23 /Zc:__cplusplus /O2 /EHsc /W3 /Zi /Ibin /I..\..\.. /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /Fe:bin\skin.exe /Fo:bin\ /Fd:bin\skin.pdb skin.cpp %dx12%\RayGeometry.cpp %dx12%\RayScene.cpp %dx12%\DxilMetadata.cpp dxcompiler.lib || exit /b 1
rem /Od: a tail call would leave skin.exe as the caller d3d11.dll sees
cl /nologo /LD /Od /W3 /Fe:bin\RTSSHooks64.dll /Fo:bin\rtss_hooks.obj rtss_hooks.cpp
exit /b %errorlevel%

:no_dxc
echo dxc.exe not found in the Windows SDK bin folder
exit /b 1
