# Copy of rhi\build.ps1 for Visual Studio 2026: same steps and same parameters, plus -Toolset (devtools\find_vs2026.ps1).
# -Toolset 14.44 compiles with the v143 toolset of Visual Studio 2022, if installed; without it Visual Studio's default (v145).
# SDK folders: by default under F4Toolchain\ in the current folder (the original has C:\F4Toolchain); relative paths work.
# Builds f4rhi.dll and its test program with the Visual Studio 2026 x64 toolset into rhi\out\.
# -Nrd links NVIDIA's NRD denoisers in (F4RHI_RTDENOISE=nrd; rt\rt_nrd.cpp, docs\port\rt_nrd.md): the SDK's headers and
# shader include files from -NrdSdk, the static library rt\nrd\build_nrd_vs2026.ps1 built at -NrdLib\NRD.lib. Nothing of the
# SDK is copied into the repository and no DLL is added. Without -Nrd the DLL is what it was: the switch then logs that
# this build has no NRD and the passes' own denoiser runs.
# -NoRr: without DLSS Ray Reconstruction (F4RHI_DLSS_RR then logs that this build has none); also what happens by itself when the SDK folder has no dlssd headers.
param([string]$Dlss = 'F4Toolchain\DLSS', [string]$Nvapi = 'F4Toolchain\nvapi', [switch]$NoGgxTable, [switch]$Nrd, [string]$NrdSdk = 'F4Toolchain\nrd', [string]$NrdLib = 'F4Toolchain\nrd_build', [switch]$NoRr, [string]$Fsr = 'F4Toolchain\fsr\sdk\Kits\FidelityFX', [string]$Xess = 'F4Toolchain\xess\sdk', [string]$Toolset = '')
$ErrorActionPreference = 'Stop'
# absolute from here on: cl, dxc and .NET do not all run in PowerShell's current folder
$Dlss = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Dlss)
$Nvapi = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Nvapi)
$NrdSdk = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($NrdSdk)
$NrdLib = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($NrdLib)
$Fsr = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Fsr)
$Xess = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Xess)
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path $here '..\devtools\find_vs2026.ps1')
$vars = Get-Vs2026Vars $Toolset
$out = Join-Path $here 'out'; New-Item -ItemType Directory -Force $out | Out-Null

# shaders that need shader model 6 (ray queries) are compiled here with dxc into headers the DLL includes
. (Join-Path $here '..\devtools\find_sdk.ps1')
$dxc = Find-SdkTool 'dxc.exe'
if (-not $dxc) { throw 'dxc.exe not found in the Windows SDK' }
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kRayTestPs -Fh (Join-Path $out 'raytest_ps.h') (Join-Path $here 'shaders\raytest.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T vs_6_0 -E vsmain -O3 -Vn kRayTestVs -Fh (Join-Path $out 'raytest_vs.h') (Join-Path $here 'shaders\raytest.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T vs_6_0 -E vsmain -O3 -Vn kRayViewVs -Fh (Join-Path $out 'rayview_vs.h') (Join-Path $here 'shaders\rayview.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kAoPs -Fh (Join-Path $out 'ao_ps.h') (Join-Path $here 'shaders\ao.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kLightMaskPs -Fh (Join-Path $out 'lightmask_ps.h') (Join-Path $here 'shaders\lightmask.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kRayViewPs -Fh (Join-Path $out 'rayview_ps.h') (Join-Path $here 'shaders\rayview.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
# the classic mode: the pixel shader depth-only draws get while something is cut open (classic\cut.hlsli)
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -DF4CUT_MAPONLY -Vn kCutDepthPs -Fh (Join-Path $out 'cut_depth_ps.h') (Join-Path $here 'classic\cut_depth.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kCutDepthObjPs -Fh (Join-Path $out 'cut_depth_obj_ps.h') (Join-Path $here 'classic\cut_depth.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
# sun shafts without the cascades (F4RHI_GODRAYS; sun\godrays.inl): the trace, and the text of rt\rt_godrays.hlsli for the
# apply shader the DLL compiles at run time (so the game, the trace and rt\test all march and scatter with the same code)
& $dxc.FullName -nologo -T ps_6_5 -E main -O3 -Vn kGodraysPs -Fh (Join-Path $out 'godrays_ps.h') (Join-Path $here 'shaders\godrays.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed ($LASTEXITCODE)" }
[IO.File]::WriteAllText((Join-Path $out 'godrays_hlsli.h'), "static const char kGodraysHlsli[] = R`"f4rhi(`n" + [IO.File]::ReadAllText((Join-Path $here 'rt\rt_godrays.hlsli')) + ")f4rhi`";`n")

# the ray tracing passes of rhi\rt (F4RHI_SOFTSHADOWS, F4RHI_GI): compute shaders, headers into rhi\out\rt (rt\rt_passes.cpp includes them)
$rtOut = Join-Path $out 'rt'; New-Item -ItemType Directory -Force $rtOut | Out-Null
. (Join-Path $here 'rt\one_query.ps1')
foreach ($s in @(@('rt_prep.hlsl', 'main', 'kRtPrepCs', 'rt_prep_cs.h'), @('rt_shadow.hlsl', 'main', 'kRtShadowCs', 'rt_shadow_cs.h'), @('rt_gi.hlsl', 'trace', 'kRtGiTraceCs', 'rt_gi_trace_cs.h'),
                     @('rt_gi.hlsl', 'upsample', 'kRtGiUpsampleCs', 'rt_gi_upsample_cs.h'), @('rt_gi.hlsl', 'downsample', 'kRtGiDownsampleCs', 'rt_gi_downsample_cs.h'), @('rt_denoise.hlsl', 'temporal', 'kRtTemporalCs', 'rt_temporal_cs.h'), @('rt_denoise.hlsl', 'atrous', 'kRtAtrousCs', 'rt_atrous_cs.h'),
                     @('rt_lights.hlsl', 'trace', 'kRtLightsTraceCs', 'rt_lights_trace_cs.h'), @('rt_lights.hlsl', 'accumulate', 'kRtLightsAccumulateCs', 'rt_lights_accumulate_cs.h'), @('rt_lights.hlsl', 'resolve', 'kRtLightsResolveCs', 'rt_lights_resolve_cs.h'), @('rt_lights.hlsl', 'down', 'kRtLightsDownCs', 'rt_lights_down_cs.h'), @('rt_lights.hlsl', 'census', 'kRtLightsCensusCs', 'rt_lights_census_cs.h'),
                     @('rt_reflect.hlsl', 'trace', 'kRtReflTraceCs', 'rt_refl_trace_cs.h'), @('rt_reflect.hlsl', 'temporal', 'kRtReflTemporalCs', 'rt_refl_temporal_cs.h'),   # ray-traced reflections (F4RHI_RTREFLECT; rt\rt_reflect.cpp)
                     @('rt_reflect.hlsl', 'atrous', 'kRtReflAtrousCs', 'rt_refl_atrous_cs.h'), @('rt_reflect.hlsl', 'resolve', 'kRtReflResolveCs', 'rt_refl_resolve_cs.h'), @('rt_reflect.hlsl', 'water', 'kRtReflWaterCs', 'rt_refl_water_cs.h'),
                     @('rt_restir_gi.hlsl', 'rg_prep', 'kRtRestirPrepCs', 'rt_restir_prep_cs.h'), @('rt_restir_gi.hlsl', 'rg_sample', 'kRtRestirSampleCs', 'rt_restir_sample_cs.h'),   # ReSTIR GI (F4RHI_GI=restir; rt\rt_restir_gi.cpp)
                     @('rt_restir_gi.hlsl', 'rg_spatial', 'kRtRestirSpatialCs', 'rt_restir_spatial_cs.h'), @('rt_restir_gi.hlsl', 'rg_upsample', 'kRtRestirUpsampleCs', 'rt_restir_upsample_cs.h'),
                     @('rt_cache.hlsl', 'cache_update', 'kRtCacheUpdateCs', 'rt_cache_update_cs.h'))) {   # the radiance cache (F4RHI_GI_CACHE / F4RHI_GI_BOUNCES; rt\rt_cache.cpp)
    $one = @(OneQuery $s[3])
    & $dxc.FullName -nologo -T cs_6_5 -E $s[1] -O3 @one -Vn $s[2] -Fh (Join-Path $rtOut $s[3]) (Join-Path $here ('rt\' + $s[0])) | Out-Null
    if ($LASTEXITCODE) { throw "dxc failed on rt\$($s[0]) $($s[1]) ($LASTEXITCODE)" }
}
$nrdInc = ''; $nrdLink = ''
if ($Nrd) {
    $lib = Join-Path $NrdLib 'NRD.lib'
    if (-not (Test-Path $lib)) { throw "-Nrd: no NRD library at $lib. Build it first with rhi\rt\nrd\build_nrd_vs2026.ps1 (it needs NVIDIA's MathLib on disk; docs\port\rt_nrd.md)." }
    & (Join-Path $here 'rt\nrd\prepare.ps1') -Out $rtOut -Sdk $NrdSdk -Lib $NrdLib | Out-Null
    $nrdInc = ' /DF4RHI_NRD /I"' + $NrdSdk + '\Include"'; $nrdLink = ' "' + $lib + '"'
}

# DLSS Ray Reconstruction (F4RHI_DLSS_RR; rhi\dlss, docs/port/dlss_rr.md): the guide pass, header into rhi\out\dlss (dlss\f4rr.cpp includes it).
# The feature itself needs the dlssd headers of the NGX SDK; without them (or with -NoRr) the DLL is built with F4RR_OFF and falls back to Super Resolution.
$dlssOut = Join-Path $out 'dlss'; New-Item -ItemType Directory -Force $dlssOut | Out-Null
& $dxc.FullName -nologo -T cs_6_0 -E main -O3 -Vn kRrGuidesCs -Fh (Join-Path $dlssOut 'rr_guides_cs.h') (Join-Path $here 'dlss\rr_guides.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed on dlss\rr_guides.hlsl ($LASTEXITCODE)" }
$rr = (-not $NoRr) -and (Test-Path (Join-Path $Dlss 'include\nvsdk_ngx_helpers_dlssd.h'))
$rrDef = if ($rr) { '' } else { Write-Host 'DLSS Ray Reconstruction left out of this build (F4RR_OFF)'; ' /DF4RR_OFF' }

# AMD FSR and Intel XeSS (F4RHI_UPSCALER; rhi\upscale, docs/port/upscalers.md): headers from the SDK folders, nothing linked (the DLLs are loaded at run time) and
# nothing copied into the repository. Without a folder the DLL builds all the same and says at run time that it has no such upscaler.
$upOut = Join-Path $out 'upscale'; New-Item -ItemType Directory -Force $upOut | Out-Null
& $dxc.FullName -nologo -T cs_6_0 -E main -O3 -Vn kUpConvertCs -Fh (Join-Path $upOut 'up_convert_cs.h') (Join-Path $here 'upscale\up_convert.hlsl') | Out-Null
if ($LASTEXITCODE) { throw "dxc failed on upscale\up_convert.hlsl ($LASTEXITCODE)" }
$upInc = ' /I"' + $upOut + '"'
if (Test-Path (Join-Path $Fsr 'upscalers\include\ffx_upscale.h')) { $upInc += ' /DF4UP_FSR /I"' + $Fsr + '"'; foreach ($n in 'loader', 'upscaler') { Copy-Item (Join-Path $Fsr "signedbin\amd_fidelityfx_${n}_dx12.dll") $out -Force } } else { Write-Host "FidelityFX SDK not found at $Fsr`: no FSR in this build" }
if (Test-Path (Join-Path $Xess 'inc\xess\xess_d3d12.h')) { $upInc += ' /DF4UP_XESS /I"' + $Xess + '\inc"'; Copy-Item (Join-Path $Xess 'bin\libxess.dll') $out -Force } else { Write-Host "XeSS SDK not found at $Xess`: no XeSS in this build" }

# feedback occlusion culling (F4RHI_CULL; rhi\cull, docs/port/native_culling.md): compute shaders, headers into rhi\out\cull (cull\f4cull_core.cpp includes them)
$cullOut = Join-Path $out 'cull'; New-Item -ItemType Directory -Force $cullOut | Out-Null
foreach ($s in @(@('cull_hzb.hlsl', 'kCullHzbMip0Cs', 'cull_hzb_mip0_cs.h', 'MIP0'), @('cull_hzb.hlsl', 'kCullHzbDownCs', 'cull_hzb_down_cs.h', 'DOWN'), @('cull_test.hlsl', 'kCullTestCs', 'cull_test_cs.h', 'TEST'))) {
    & $dxc.FullName -nologo -T cs_6_0 -E main -O3 -D $s[3] -Vn $s[1] -Fh (Join-Path $cullOut $s[2]) (Join-Path $here ('cull\' + $s[0])) | Out-Null
    if ($LASTEXITCODE) { throw "dxc failed on cull\$($s[0]) $($s[3]) ($LASTEXITCODE)" }
}

# GGX lighting (F4RHI_GGX): the replacement shaders, compiled with fxc and packed into .local\ggx\table\ggx_table.h, which
# lighting\ggx_hook.cpp includes when it is on the include path. Generated (our own compiled shaders and hashes of the
# game's); .local is ignored by git. -NoGgxTable skips the 20 s step when the table is already there.
$ggxTable = Join-Path (Split-Path -Parent $here) '.local\ggx\table'
if (-not $NoGgxTable -or -not (Test-Path (Join-Path $ggxTable 'ggx_table.h'))) {
    powershell -NoProfile -File (Join-Path $here 'lighting\make_table.ps1') | Out-Null
    if ($LASTEXITCODE) { throw "make_table failed ($LASTEXITCODE)" }
}

# NvAPI (F4RHI_REFLEX, fg\f4reflex.cpp): header and import library from the SDK folder (R620, MIT licence), never copied into the repository.
# Without the folder the DLL builds all the same and F4RHI_REFLEX logs that this build has no NvAPI.
$nv = Test-Path (Join-Path $Nvapi 'nvapi.h'); $nvInc = if ($nv) { ' /DF4REFLEX_NVAPI /I"' + $Nvapi + '"' } else { '' }; $nvLib = if ($nv) { ' "' + $Nvapi + '\amd64\nvapi64.lib"' } else { Write-Host "NvAPI not found at $Nvapi`: F4RHI_REFLEX will report it unavailable"; '' }
$dll = $vars + ' && cl /nologo /std:c++17 /O2 /MT /EHsc /bigobj /W4 /LD' + $nvInc + $nrdInc + $rrDef + $upInc + ' /I"' + $Dlss + '\include" /I"' + $ggxTable + '" /I"' + $rtOut + '" /I"' + $cullOut + '" /I"' + $dlssOut + '" "' + $here + '\f4rhi.cpp" "' + $here + '\dlss\f4rr.cpp" "' + $here + '\upscale\f4up.cpp" "' + $here + '\native\n11.cpp" "' + $here + '\lighting\ggx_hook.cpp" "' + $here + '\rt\rt_passes.cpp" "' + $here + '\rt\rt_nrd.cpp" "' + $here + '\rt\rt_reflect.cpp" "' + $here + '\rt\rt_restir_gi.cpp" "' + $here + '\rt\rt_cache.cpp" "' + $here + '\fg\f4fg.cpp" "' + $here + '\fg\f4reflex.cpp" "' + $here + '\cull\f4cull_core.cpp" /Fo"' + $out + '\\" /Fe"' + $out +
       '\f4rhi.dll" /link /MAP:"' + $out + '\f4rhi.map" /DEBUG:NONE d3d11.lib d3d12.lib dxgi.lib user32.lib advapi32.lib d3dcompiler.lib "' + $Dlss + '\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib"' + $nvLib + $nrdLink
cmd /c $dll
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }

$test = $vars + ' && cl /nologo /std:c++17 /O2 /MT /EHsc /W3 "' + $here + '\test_harness.cpp" /Fo"' + $out + '\\" /Fe"' + $out +
        '\f4rhi_test.exe" /link /DEBUG:NONE d3d11.lib dxgi.lib user32.lib gdi32.lib'
cmd /c $test
if ($LASTEXITCODE) { throw "test harness build failed ($LASTEXITCODE)" }

Copy-Item (Join-Path $Dlss 'lib\Windows_x86_64\rel\nvngx_dlss.dll') $out -Force   # NVIDIA's DLSS runtime, loaded by NGX
# NVIDIA's DLSS-FG runtime (F4RHI_FG): loaded by NGX from beside Fallout4.exe; devtools\native_run.ps1 copies it there. Never committed.
$dlssg = Join-Path $Dlss 'lib\Windows_x86_64\rel\nvngx_dlssg.dll'; if (Test-Path $dlssg) { Copy-Item $dlssg $out -Force } else { Write-Host 'nvngx_dlssg.dll not in the DLSS SDK folder: F4RHI_FG will report frame generation unavailable' }
# NVIDIA's DLSS Ray Reconstruction runtime (F4RHI_DLSS_RR): loaded by NGX from beside Fallout4.exe; devtools\native_run.ps1 copies it there. Never committed.
$dlssd = Join-Path $Dlss 'lib\Windows_x86_64\rel\nvngx_dlssd.dll'; if ($rr -and (Test-Path $dlssd)) { Copy-Item $dlssd $out -Force } elseif ($rr) { Write-Host 'nvngx_dlssd.dll not in the DLSS SDK folder: F4RHI_DLSS_RR will fall back to Super Resolution' }
Get-Item (Join-Path $out 'f4rhi.dll') | Select-Object Name, Length, LastWriteTime
