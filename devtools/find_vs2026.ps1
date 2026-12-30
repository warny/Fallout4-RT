# Get-Vs2026Vars [-Toolset 14.44]: the start of a cmd line that sets up the x64 compiler of Visual Studio 2026 (18.x),
# i.e. '"...\vcvars64.bat" [-vcvars_ver=...] >nul'. Dot-source this file. Used by the *_vs2026.ps1 copies of the build scripts.
# -Toolset: empty = Visual Studio's default (v145, 14.5x); '14.44' = the v143 toolset of Visual Studio 2022, if installed beside it.
# Checks that the x64 compiler AND the x64 libraries are there: an installation with only the ARM64 tools has the first
# without the second, and no vcvars64.bat.
function Get-Vs2026Vars([string]$Toolset = '') {
    $setup = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
    $vswhere = Join-Path $setup 'vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { throw "vswhere.exe not found in $setup`: Visual Studio is not installed" }
    $all = @(& $vswhere -products * -version '[18.0,19.0)' -sort -property installationPath)
    if (-not $all) { throw 'Visual Studio 2026 (18.x) not found' }

    foreach ($vs in $all) {
        $vars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
        if (-not (Test-Path -LiteralPath $vars)) { continue }
        $tools = @(Get-ChildItem -Path (Join-Path $vs 'VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue | Where-Object {
            (-not $Toolset -or $_.Name -eq $Toolset -or $_.Name.StartsWith("$Toolset.")) -and
            (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\Hostx64\x64\cl.exe')) -and
            (Test-Path -LiteralPath (Join-Path $_.FullName 'lib\x64\libcmt.lib')) })
        if (-not $tools) { continue }
        Write-Host "Visual Studio 2026: $vs, toolset $(if ($Toolset) { $Toolset } else { 'default' })"
        return '"' + $vars + '"' + $(if ($Toolset) { " -vcvars_ver=$Toolset" }) + ' >nul'
    }

    # 14.44 is the last v143 toolset (Visual Studio 17.14); other old toolsets are listed under "Individual components"
    $add = 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
    if ($Toolset -eq '14.44' -or $Toolset.StartsWith('14.44.')) { $add += ' --add Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64' }
    throw ("Visual Studio 2026 is installed ($($all -join '; ')) but its C++ x64 tools$(if ($Toolset) { " (toolset $Toolset)" }) are not. " +
           "Add the workload 'Desktop development with C++' in the Visual Studio Installer, or run as administrator:`n" +
           "& '$setup\setup.exe' modify --installPath '$($all[0])' --add $add --passive")
}
