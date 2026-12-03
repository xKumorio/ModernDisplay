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
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E main /Vn kHiZCullCS /Fh build\obj\hiz_cull_cs_bc.h src\gfx\shaders\hiz_cull_cs.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_prefilter_depth /Vn kTrilogyAoPrefilterCS /Fh build\obj\trilogy_ao_prefilter_cs_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_downsample_depth /Vn kTrilogyAoDownCS /Fh build\obj\trilogy_ao_down_cs_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_gtao /Vn kTrilogyAoMainCS /Fh build\obj\trilogy_ao_main_cs_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_denoise /Vn kTrilogyAoDenoiseCS /Fh build\obj\trilogy_ao_denoise_cs_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_temporal /Vn kTrilogyAoTemporalCS /Fh build\obj\trilogy_ao_temporal_cs_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_apply_ao /Vn kTrilogyAoApplyPS /Fh build\obj\trilogy_ao_apply_ps_bc.h src\gfx\shaders\trilogy_gtao.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_5_0 /E vs_csm_inst /Vn kTrilogyCsmInstVS /Fh build\obj\trilogy_csm_inst_vs_bc.h src\gfx\shaders\trilogy_csm.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_csm_cutout /Vn kTrilogyCsmCutoutPS /Fh build\obj\trilogy_csm_cutout_ps_bc.h src\gfx\shaders\trilogy_csm.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_msaa_resolve /Vn kTrilogyMsaaResolvePS /Fh build\obj\trilogy_msaa_resolve_ps_bc.h src\gfx\shaders\trilogy_csm.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_gen_normal_rough /Vn kTrilogyGenPbrCS /Fh build\obj\trilogy_gen_pbr_cs_bc.h src\gfx\shaders\trilogy_gen_pbr.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_5_0 /E vs_envcube_sky /Vn kTrilogyEnvCubeSkyVS /Fh build\obj\trilogy_envcube_sky_vs_bc.h src\gfx\shaders\trilogy_envcube.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_envcube_sky /Vn kTrilogyEnvCubeSkyPS /Fh build\obj\trilogy_envcube_sky_ps_bc.h src\gfx\shaders\trilogy_envcube.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_5_0 /E vs_envcube_world /Vn kTrilogyEnvCubeWorldVS /Fh build\obj\trilogy_envcube_world_vs_bc.h src\gfx\shaders\trilogy_envcube.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_envcube_world /Vn kTrilogyEnvCubeWorldPS /Fh build\obj\trilogy_envcube_world_ps_bc.h src\gfx\shaders\trilogy_envcube.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_trilogy_base /Vn kTrilogyWorldCS /Fh build\obj\trilogy_world_cs_bc.h src\gfx\shaders\trilogy_world.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_trilogy_fx /Vn kTrilogyFxCS /Fh build\obj\trilogy_fx_cs_bc.h src\gfx\shaders\trilogy_fx.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssgi_trace /Vn kTrilogySsgiTraceCS /Fh build\obj\trilogy_ssgi_trace_cs_bc.h src\gfx\shaders\trilogy_ssgi.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssgi_temporal /Vn kTrilogySsgiTemporalCS /Fh build\obj\trilogy_ssgi_temporal_cs_bc.h src\gfx\shaders\trilogy_ssgi.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssgi_composite /Vn kTrilogySsgiCompositeCS /Fh build\obj\trilogy_ssgi_composite_cs_bc.h src\gfx\shaders\trilogy_ssgi.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssr_trace /Vn kTrilogySsrTraceCS /Fh build\obj\trilogy_ssr_trace_cs_bc.h src\gfx\shaders\trilogy_ssr.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssr_temporal /Vn kTrilogySsrTemporalCS /Fh build\obj\trilogy_ssr_temporal_cs_bc.h src\gfx\shaders\trilogy_ssr.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_ssr_composite /Vn kTrilogySsrCompositeCS /Fh build\obj\trilogy_ssr_composite_cs_bc.h src\gfx\shaders\trilogy_ssr.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_taa /Vn kTrilogyTaaCS /Fh build\obj\trilogy_taa_cs_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_bloom_prefilter /Vn kTrilogyBloomPreCS /Fh build\obj\trilogy_bloom_pre_cs_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_bloom_down /Vn kTrilogyBloomDownCS /Fh build\obj\trilogy_bloom_down_cs_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_bloom_up /Vn kTrilogyBloomUpCS /Fh build\obj\trilogy_bloom_up_cs_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T cs_5_0 /E cs_tonemap /Vn kTrilogyTonemapCS /Fh build\obj\trilogy_tonemap_cs_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_5_0 /E ps_edge_aa /Vn kTrilogyEdgeAaPS /Fh build\obj\trilogy_edge_aa_ps_bc.h src\gfx\shaders\trilogy_post.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_blit /Vn kBlitVS /Fh build\obj\blit_vs_bc.h src\gfx\shaders\present_hud.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_blit_gamma /Vn kBlitGammaPS /Fh build\obj\blit_gamma_ps_bc.h src\gfx\shaders\present_hud.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_hud /Vn kHudVS /Fh build\obj\hud_vs_bc.h src\gfx\shaders\present_hud.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_hud /Vn kHudPS /Fh build\obj\hud_ps_bc.h src\gfx\shaders\present_hud.hlsl || exit /b 1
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
"%MD_FXC%" /nologo /WX /O3 /T vs_4_0 /E vs_imgui /Vn kImGuiVS /Fh build\obj\imgui_vs_bc.h src\gfx\shaders\imgui.hlsl || exit /b 1
"%MD_FXC%" /nologo /WX /O3 /T ps_4_0 /E ps_imgui /Vn kImGuiPS /Fh build\obj\imgui_ps_bc.h src\gfx\shaders\imgui.hlsl || exit /b 1

cl /nologo /MP /c /O2 /GL /Gw /arch:SSE2 /fp:fast /Z7 /MT /EHsc /W4 /WX- /std:c++20 /utf-8 /DNDEBUG /DNOMINMAX /Isrc /Ithird_party\imgui /Ibuild\obj /Fobuild\obj\ ^
	src\main.cpp src\core\*.cpp src\gfx\*.cpp src\gfx\trilogy\*.cpp src\gfx\d3d11_backend\*.cpp src\ui\*.cpp ^
	third_party\imgui\imgui.cpp third_party\imgui\imgui_draw.cpp third_party\imgui\imgui_tables.cpp third_party\imgui\imgui_widgets.cpp ^
	third_party\imgui\backends\imgui_impl_win32.cpp third_party\imgui\backends\imgui_impl_dx11.cpp || exit /b 1

link /nologo /DLL /LTCG /DEBUG:FULL /INCREMENTAL:NO /OPT:REF /OPT:ICF "/PDB:build\ModernDisplay.pdb" "/OUT:build\ModernDisplay.asi" build\obj\*.obj ^
	user32.lib kernel32.lib ole32.lib shell32.lib windowscodecs.lib d3d11.lib dxgi.lib dxguid.lib || exit /b 1

echo OK: "build\ModernDisplay.asi"
