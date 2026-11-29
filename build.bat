@echo off
rem ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
setlocal

if defined VSCMD_VER goto :have_vs

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
	for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
)
if defined VSDIR if exist "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" goto :init_vs

for %%d in (
	"C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
	"C:\Program Files\Microsoft Visual Studio\2022\Professional"
	"C:\Program Files\Microsoft Visual Studio\2022\Community"
	"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
) do (
	if exist "%%~d\VC\Auxiliary\Build\vcvars32.bat" (
		set "VSDIR=%%~d"
		goto :init_vs
	)
)

echo ERROR: Visual Studio 2022 C++ x86 tools not found.
exit /b 1

:init_vs
call "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1

:have_vs
cd /d "%~dp0"
if not exist build\obj mkdir build\obj

set "MD_FXC=fxc.exe"
if exist "%WindowsSdkVerBinPath%x64\fxc.exe" set "MD_FXC=%WindowsSdkVerBinPath%x64\fxc.exe"
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_main /Vn kHudRestorePS /Fh build\obj\hud_restore_bc.h src\gfx\shaders\hud_restore.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_coverage /Vn kHudCoveragePS /Fh build\obj\hud_coverage_bc.h src\gfx\shaders\hud_restore.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_2_0 /E main /Vn kPlayerMaterialPS /Fh build\obj\player_material_bc.h src\gfx\shaders\player_material.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E main /Vn kRoadPuddlesPS /Fh build\obj\road_puddles_bc.h src\gfx\shaders\road_puddles.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E main /Vn kAoReusePS /Fh build\obj\ao_reuse_bc.h src\gfx\shaders\ao_reuse.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ao_ped_filter /Vn kAoPedFilterPS /Fh build\obj\ao_ped_filter_bc.h src\gfx\shaders\ped_ao_gi_fix.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ssgi_ped_filter /Vn kSsgiPedFilterPS /Fh build\obj\ssgi_ped_filter_bc.h src\gfx\shaders\ped_ao_gi_fix.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E main /Vn kDepthPyramidCS /Fh build\obj\depth_pyramid_cs_bc.h src\gfx\shaders\depth_pyramid_cs.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E main /Vn kHiZCullCS /Fh build\obj\hiz_cull_cs_bc.h src\gfx\shaders\hiz_cull_cs.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E main /Vn kWorldLightingPS /Fh build\obj\world_lighting_bc.h src\gfx\shaders\world_lighting.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_csm_inst /Vn kCsmInstVS /Fh build\obj\csm_inst_vs_bc.h src\gfx\shaders\csm_shadows.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_csm_cutout /Vn kCsmCutoutPS /Fh build\obj\csm_cutout_ps_bc.h src\gfx\shaders\csm_shadows.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_planar_inst /Vn kPlanarReflVS /Fh build\obj\planar_refl_vs_bc.h src\gfx\shaders\planar_reflection.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_planar /Vn kPlanarReflPS /Fh build\obj\planar_refl_ps_bc.h src\gfx\shaders\planar_reflection.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_planar_skin /Vn kPlanarReflSkinPS /Fh build\obj\planar_refl_skin_ps_bc.h src\gfx\shaders\planar_reflection.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_env_probe /Vn kEnvProbePS /Fh build\obj\env_probe_ps_bc.h src\gfx\shaders\env_probe.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_volumetric_shafts /Vn kVolShaftsPS /Fh build\obj\vol_shafts_bc.h src\gfx\shaders\sun_shafts.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_volumetric_blur /Vn kVolBlurPS /Fh build\obj\vol_blur_bc.h src\gfx\shaders\sun_shafts.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_neon_extract /Vn kNeonExtractPS /Fh build\obj\neon_extract_bc.h src\gfx\shaders\sun_shafts.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_neon_blur /Vn kNeonBlurPS /Fh build\obj\neon_blur_bc.h src\gfx\shaders\sun_shafts.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_volumetric_composite /Vn kVolCompositePS /Fh build\obj\vol_composite_bc.h src\gfx\shaders\sun_shafts.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_msaa_resolve /Vn kMsaaResolvePS /Fh build\obj\msaa_resolve_bc.h src\gfx\shaders\msaa_resolve.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_taa /Vn kTaaNewPS /Fh build\obj\taa_ps_bc.h src\gfx\shaders\taa.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_ffp_3d /Vn kFfp3dVS /Fh build\obj\ffp_3d_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_ffp_3d_inst /Vn kFfp3dInstVS /Fh build\obj\ffp_3d_inst_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_ffp_2d /Vn kFfp2dVS /Fh build\obj\ffp_2d_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_ffp_2d_batch /Vn kFfp2dBatchVS /Fh build\obj\ffp_2d_batch_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ffp /Vn kFfpPS /Fh build\obj\ffp_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ffp_1tex_fast /Vn kFfp1TexFastPS /Fh build\obj\ffp_1tex_fast_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ffp_1tex_fog_at /Vn kFfp1TexFogAtPS /Fh build\obj\ffp_1tex_fog_at_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ffp_notex /Vn kFfpNoTexPS /Fh build\obj\ffp_notex_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_ffp_2d_batch /Vn kFfp2dBatchPS /Fh build\obj\ffp_2d_batch_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_blit /Vn kUtilBlitVS /Fh build\obj\util_blit_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_blit /Vn kUtilBlitPS /Fh build\obj\util_blit_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_simple_blit /Vn kSimpleBlitPS /Fh build\obj\simple_blit_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_clear /Vn kUtilClearVS /Fh build\obj\util_clear_vs_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_clear /Vn kUtilClearPS /Fh build\obj\util_clear_ps_bc.h src\gfx\shaders\d3d11_ffp.hlsl || exit /b 1

cl /nologo /MP /c /O2 /GL /Gw /arch:SSE2 /fp:fast /Z7 /MT /EHsc /W4 /WX- /std:c++20 /utf-8 /DNDEBUG /DNOMINMAX /Isrc /Ibuild\obj /Fobuild\obj\ ^
	src\main.cpp src\core\*.cpp src\gfx\*.cpp src\gfx\d3d11_backend\*.cpp || exit /b 1

rc /nologo /fo build\obj\sky_layers.res src\gfx\sky_layers.rc || exit /b 1

link /nologo /DLL /LTCG /DEBUG:FULL /INCREMENTAL:NO /OPT:REF /OPT:ICF "/PDB:build\ModernDisplay.pdb" "/OUT:build\ModernDisplay.asi" build\obj\*.obj build\obj\sky_layers.res ^
	user32.lib kernel32.lib ole32.lib windowscodecs.lib d3d11.lib dxgi.lib dxguid.lib || exit /b 1

echo OK: "build\ModernDisplay.asi"
