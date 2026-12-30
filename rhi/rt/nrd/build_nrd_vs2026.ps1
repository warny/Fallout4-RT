# Copy of rhi\rt\nrd\build_nrd.ps1 for Visual Studio 2026: same steps and same parameters, plus -Toolset (devtools\find_vs2026.ps1).
# Use the same -Toolset as for rhi\build_vs2026.ps1, which links the library made here.
# SDK folders: by default under F4Toolchain\ in the current folder (the original has C:\F4Toolchain); relative paths work.
# Builds NVIDIA's NRD (the SDK's sources at -Sdk, read only) as a static x64 library for f4rhi.dll and rt_test.exe:
#     -Out\NRD.lib                 /MT, DXIL shaders embedded, no DXBC, no SPIR-V
#     -Out\gen\NRDConfig.hlsli     the encodings it was built with (rhi\rt\nrd\prepare.ps1 compiles rt_nrd.hlsl with them)
# with cl, lib and dxc only: no CMake, no ShaderMake, no NRI, nothing fetched, nothing written into the SDK's folder
# and none of its scripts run. docs\port\rt_nrd.md.
#
# NRD's own build (CMakeLists.txt) fetches two things. This script replaces one and needs the other on disk:
#   ShaderMake   only compiles the shader permutations of Shaders\Shaders.cfg and packs them into headers; here dxc is
#                called directly and the headers and the lookup (ShaderMake/ShaderBlob.h, two declarations NRD uses)
#                are this script's own, written into -Out\gen.
#   MathLib      NRD's C++ and every one of its shaders include it (ml.h, ml.hlsli). It must be supplied:
#                https://github.com/NVIDIA-RTX/MathLib/archive/refs/tags/v11.zip (the version NRD's CMakeLists.txt
#                names), unpacked so that -MathLib holds ml.h and ml.hlsli.
#
# Run end to end on 2026-12-24 with MathLib v11 (MIT) at C:\F4Toolchain\mathlib: 159 shaders in 8 s, NRD.lib 4.5 MB;
# rt_test.exe -nrd and f4rhi.dll link it.
#   -List    print the shader permutations that would be compiled, and stop
#   -Jobs    dxc processes at a time (default: the number of processors)
param([string]$Sdk = 'F4Toolchain\nrd', [string]$MathLib = 'F4Toolchain\mathlib', [string]$Out = 'F4Toolchain\nrd_build',
      [int]$NormalEncoding = 2, [int]$RoughnessEncoding = 1, [int]$Jobs = [Environment]::ProcessorCount, [switch]$List, [switch]$FunctionsOnly, [string]$Toolset = '')
$ErrorActionPreference = 'Stop'
# absolute from here on: cl, dxc and .NET do not all run in PowerShell's current folder
$Sdk = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Sdk)
$MathLib = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($MathLib)
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)

# Shaders.cfg: "<file> -T cs -m 6_0 -D NAME={A,B} -D NAME=VALUE ..." -> one entry a permutation: File, Defines (ordered NAME=VALUE)
function Read-ShaderConfig([string]$path) {
    $all = @()
    foreach ($line in [IO.File]::ReadAllLines($path)) {
        $text = ($line -replace '//.*$', '').Trim(); if (-not $text) { continue }
        $parts = $text -split '\s+'; $file = $parts[0]; $prof = 'cs'; $model = '6_0'; $sets = @()
        for ($i = 1; $i -lt $parts.Count; ++$i) {
            switch ($parts[$i]) {
                '-T' { $prof = $parts[++$i] }
                '-m' { $model = $parts[++$i] }
                '-D' { $kv = $parts[++$i]; $eq = $kv.IndexOf('='); if ($eq -lt 1) { throw "Shaders.cfg: -D without a value in '$text'" }
                       $name = $kv.Substring(0, $eq); $value = $kv.Substring($eq + 1)
                       $values = if ($value.StartsWith('{')) { $value.Trim('{', '}') -split ',' } else { @($value) }
                       $sets += , @($name, $values) }
                default { throw "Shaders.cfg: unknown option '$($parts[$i])' in '$text'" }
            }
        }
        $combos = @(, @())
        foreach ($s in $sets) { $next = @(); foreach ($c in $combos) { foreach ($v in $s[1]) { $next += , (@($c) + "$($s[0])=$v") } }; $combos = $next }
        foreach ($c in $combos) { $all += [pscustomobject]@{ File = $file; Target = "${prof}_$model"; Defines = @($c) } }
    }
    $all
}
# The name a permutation is found by: its defines sorted by name, joined with ';' (the lookup sorts what NRD asks for the same way).
function Get-PermutationKey([string[]]$defines) { (@($defines) | Sort-Object { $_.Substring(0, $_.IndexOf('=')) } -CaseSensitive) -join ';' }
# One header a shader file: g_<File with dots as underscores minus .hlsl>_dxil = 'F4NB', count, then for each
# permutation: key length, key, padding to 4, size, bytes, padding to 4. $items: objects with Key and Path (the compiled file).
function Write-BlobHeader([string]$headerPath, [string]$symbol, $items) {
    $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter $ms
    $bw.Write([uint32]0x424E3446); $bw.Write([uint32]@($items).Count)
    foreach ($it in $items) {
        $key = [Text.Encoding]::ASCII.GetBytes($it.Key); $bytes = [IO.File]::ReadAllBytes($it.Path)
        $bw.Write([uint32]$key.Length); $bw.Write($key); for ($p = $key.Length; $p % 4; ++$p) { $bw.Write([byte]0) }
        $bw.Write([uint32]$bytes.Length); $bw.Write($bytes); for ($p = $bytes.Length; $p % 4; ++$p) { $bw.Write([byte]0) }
    }
    $bw.Flush(); $data = $ms.ToArray()
    $hex = New-Object 'string[]' 256; for ($i = 0; $i -lt 256; ++$i) { $hex[$i] = '0x' + $i.ToString('x2') + ',' }
    $sb = New-Object Text.StringBuilder ($data.Length * 5 + 256)
    [void]$sb.Append("// Written by rhi\rt\nrd\build_nrd.ps1: $(@($items).Count) compiled permutation(s). Read by ShaderMake::FindPermutationInBlob of gen\ShaderMake\ShaderBlob.h.`n")
    [void]$sb.Append("const uint8_t $symbol[] = {`n")
    for ($i = 0; $i -lt $data.Length; ++$i) { [void]$sb.Append($hex[$data[$i]]); if (($i % 32) -eq 31) { [void]$sb.Append("`n") } }
    [void]$sb.Append("`n};`n")
    [IO.File]::WriteAllText($headerPath, $sb.ToString())
}
$shaderBlobH = @'
// Written by rhi\rt\nrd\build_nrd.ps1. Stands in for ShaderMake's ShaderBlob.h: the two declarations NRD's sources
// use, over the header format that script writes ('F4NB', count, then key length, key, size, bytes, each padded to 4).
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
namespace ShaderMake {
struct ShaderConstant { const char* name; const char* value; };
inline bool FindPermutationInBlob(const void* blob, size_t blobSize, const ShaderConstant* constants, uint32_t numConstants, const void** pBinary, size_t* pSize)
{
    if (pBinary) *pBinary = nullptr; if (pSize) *pSize = 0;
    std::vector<std::pair<std::string, std::string>> c; for (uint32_t i = 0; i < numConstants; ++i) c.emplace_back(constants[i].name, constants[i].value);
    std::sort(c.begin(), c.end(), [](const std::pair<std::string, std::string>& a, const std::pair<std::string, std::string>& b) { return a.first < b.first; });
    std::string key; for (size_t i = 0; i < c.size(); ++i) { if (i) key += ';'; key += c[i].first + "=" + c[i].second; }
    const uint8_t* p = (const uint8_t*)blob; const uint8_t* end = p + blobSize; uint32_t magic = 0, count = 0;
    if (blobSize < 8) return false; memcpy(&magic, p, 4); memcpy(&count, p + 4, 4); p += 8; if (magic != 0x424E3446u) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t keyLen = 0, size = 0; if (p + 4 > end) return false; memcpy(&keyLen, p, 4); p += 4; const uint8_t* k = p; p += (keyLen + 3) & ~3u;
        if (p + 4 > end) return false; memcpy(&size, p, 4); p += 4; const uint8_t* data = p; p += (size + 3) & ~3u; if (p > end) return false;
        if (keyLen == key.size() && !memcmp(k, key.data(), keyLen)) { if (pBinary) *pBinary = data; if (pSize) *pSize = size; return true; }
    }
    return false;
}
}
'@
if ($FunctionsOnly) { return }

$cfgPath = Join-Path $Sdk 'Shaders\Shaders.cfg'
foreach ($need in @('Include\NRD.h', 'Shaders\Shaders.cfg', 'Shaders\NRD.hlsli', 'Source\InstanceImpl.cpp')) { if (-not (Test-Path (Join-Path $Sdk $need))) { throw "the NRD SDK's sources are not at $Sdk ($need)" } }
$perms = @(Read-ShaderConfig $cfgPath)
if ($List) { $perms | ForEach-Object { "$($_.File)  $($_.Target)  $(Get-PermutationKey $_.Defines)" }; "$($perms.Count) permutations of $(@($perms | Select-Object -ExpandProperty File -Unique).Count) shaders"; return }
if (-not (Test-Path (Join-Path $MathLib 'ml.h')) -or -not (Test-Path (Join-Path $MathLib 'ml.hlsli'))) {
    throw "NRD needs NVIDIA's MathLib and it is not at $MathLib (ml.h, ml.hlsli). Get https://github.com/NVIDIA-RTX/MathLib/archive/refs/tags/v11.zip (the version NRD's CMakeLists.txt names), unpack it so that ml.h is directly in that folder, or pass -MathLib. docs\port\rt_nrd.md."
}
. (Join-Path $PSScriptRoot '..\..\..\devtools\find_vs2026.ps1')
$vars = Get-Vs2026Vars $Toolset
. (Join-Path $PSScriptRoot '..\..\..\devtools\find_sdk.ps1')
$dxc = Find-SdkTool 'dxc.exe'
if (-not $dxc) { throw 'dxc.exe not found in the Windows SDK' }

$gen = Join-Path $Out 'gen'; $shOut = Join-Path $Out 'shaders'; $obj = Join-Path $Out 'obj'; $bin = Join-Path $Out 'dxil'
foreach ($d in @($Out, $gen, (Join-Path $gen 'ShaderMake'), (Join-Path $gen 'Shaders'), (Join-Path $gen 'Resources'), $shOut, $obj, $bin)) { New-Item -ItemType Directory -Force $d | Out-Null }
# what CMakeLists.txt writes into the SDK's Shaders folder; here beside the build (on the include path of dxc and cl)
$options = [ordered]@{ NRD_SUPPORTS_VIEWPORT_OFFSET = 0; NRD_SUPPORTS_CHECKERBOARD = 1; NRD_SUPPORTS_HISTORY_CONFIDENCE = 1; NRD_SUPPORTS_DISOCCLUSION_THRESHOLD_MIX = 1; NRD_SUPPORTS_ANTIFIREFLY = 1; NRD_SUPPORTS_QUAD_INTRINSICS = 1; REBLUR_PERFORMANCE_MODE = 0 }
$config = "// Written by rhi\rt\nrd\build_nrd.ps1 (what NRD's CMakeLists.txt generates, with its default options).`n#define NRD_NORMAL_ENCODING $NormalEncoding`n#define NRD_ROUGHNESS_ENCODING $RoughnessEncoding`n"
foreach ($k in $options.Keys) { $config += "#define $k $($options[$k])`n" }
[IO.File]::WriteAllText((Join-Path $gen 'NRDConfig.hlsli'), $config)
[IO.File]::WriteAllText((Join-Path $gen 'Shaders\NRDConfig.hlsli'), $config)   # Resources\Version.h asks for "../Shaders/NRDConfig.hlsli": found through the include path gen\Resources
[IO.File]::WriteAllText((Join-Path $gen 'ShaderMake\ShaderBlob.h'), $shaderBlobH)
if (Test-Path (Join-Path $Sdk 'Shaders\NRDConfig.hlsli')) { Write-Host "note: $Sdk\Shaders\NRDConfig.hlsli exists (a CMake configure was run there once); it is found before this build's own, so its encodings win" }

# ---- the shaders: every permutation through dxc, $Jobs at a time ------------------------------------------------------
Write-Host "NRD: $($perms.Count) shader permutations, $Jobs at a time ..."
$n = 0; $work = foreach ($p in $perms) { $base = [IO.Path]::GetFileNameWithoutExtension($p.File); $o = Join-Path $bin ("$base.$n.dxil"); ++$n
    $a = @('-nologo', '-T', $p.Target, '-E', 'main', '-O3', '-WX', '-all_resources_bound', '-Qstrip_reflect', '-D', 'NRD_INTERNAL'); foreach ($d in $p.Defines) { $a += @('-D', $d) }
    $a += @('-I', $MathLib, '-I', $gen, '-I', (Join-Path $Sdk 'Shaders'), '-Fo', $o, (Join-Path $Sdk ('Shaders\' + $p.File)))
    [pscustomobject]@{ Perm = $p; Out = $o; Args = (($a | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '); Log = "$o.log"; Proc = $null } }
$queue = New-Object Collections.Queue (, @($work)); $running = @(); $failed = @()
while ($queue.Count -or $running.Count) {
    while ($queue.Count -and $running.Count -lt $Jobs) { $w = $queue.Dequeue()
        $si = New-Object Diagnostics.ProcessStartInfo $dxc.FullName, $w.Args; $si.UseShellExecute = $false; $si.CreateNoWindow = $true; $si.RedirectStandardError = $true; $si.WorkingDirectory = $bin
        $w.Proc = [Diagnostics.Process]::Start($si); $w | Add-Member -NotePropertyName Err -NotePropertyValue $w.Proc.StandardError.ReadToEndAsync() -Force; $running += $w }
    $still = @(); foreach ($w in $running) { if ($w.Proc.HasExited) { if ($w.Proc.ExitCode -ne 0 -or -not (Test-Path $w.Out)) { $failed += $w; [IO.File]::WriteAllText($w.Log, $w.Err.Result) } } else { $still += $w } }
    $running = $still; if ($running.Count -ge $Jobs -or -not $queue.Count) { Start-Sleep -Milliseconds 50 }
}
if ($failed.Count) { $f = $failed[0]; throw "dxc failed on $($failed.Count) permutation(s); the first: $($f.Perm.File) [$(Get-PermutationKey $f.Perm.Defines)]`n$([IO.File]::ReadAllText($f.Log))" }
foreach ($g in ($work | Group-Object { $_.Perm.File })) {
    $name = $g.Name -replace '\.hlsl$', ''   # REBLUR_Blur.cs
    Write-BlobHeader (Join-Path $shOut "$name.dxil.h") ('g_' + ($name -replace '\.', '_') + '_dxil') @($g.Group | ForEach-Object { [pscustomobject]@{ Key = (Get-PermutationKey $_.Perm.Defines); Path = $_.Out } })
}

# ---- the library ------------------------------------------------------------------------------------------------------
$defs = '/DNRD_STATIC_LIBRARY=1 /DNRD_EMBEDS_DXIL_SHADERS=1 /DNRD_EMBEDS_DXBC_SHADERS=0 /DNRD_EMBEDS_SPIRV_SHADERS=0 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DSPIRV_SREG_OFFSET=0 /DSPIRV_BREG_OFFSET=2 /DSPIRV_UREG_OFFSET=3 /DSPIRV_TREG_OFFSET=20'
foreach ($k in $options.Keys) { $defs += " /D$k=$($options[$k])" }
$src = (@('InstanceImpl.cpp', 'Reblur.cpp', 'Reference.cpp', 'Relax.cpp', 'Sigma.cpp', 'Timer.cpp', 'Wrapper.cpp') | ForEach-Object { '"' + (Join-Path $Sdk ('Source\' + $_)) + '"' }) -join ' '
$lib = Join-Path $Out 'NRD.lib'; if (Test-Path $lib) { Remove-Item $lib -Force }
$cmd = $vars + ' && cd /d "' + $obj + '" && cl /nologo /c /std:c++17 /O2 /MT /EHsc /W3 /wd4324 ' + $defs + ' /I"' + $gen + '" /I"' + $gen + '\Resources" /I"' + $shOut + '" /I"' + $MathLib + '" /I"' + $Sdk + '\Include" ' + $src +
       ' /Fo"' + $obj + '\\" && lib /nologo /OUT:"' + $lib + '" "' + $obj + '\*.obj"'
cmd /c $cmd
if ($LASTEXITCODE -or -not (Test-Path $lib)) { throw "building NRD.lib failed ($LASTEXITCODE)" }
Get-Item $lib | Select-Object FullName, Length, LastWriteTime
Write-Host "NRD.lib is built. Next: rhi\rt\test\build.ps1 -Nrd -Run (the comparison against the real library), then rhi\build_vs2026.ps1 -Nrd."
