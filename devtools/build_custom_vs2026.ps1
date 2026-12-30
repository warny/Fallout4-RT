# Copy of devtools\build_custom.ps1 with defaults under the current folder (run it from the root of the tree):
#   compilers in F4Toolchain\vs2012, vs2010, vs2008, vs2005 (F4_MSVC_ROOT and its siblings, when set, win), scratch
#   checkout in F4Build\wt, and -Base = the upstream commit this tree stands on. Relative paths work.
# The name goes with rhi\build_vs2026.ps1; Visual Studio 2026 itself is not used here: the game's code needs the old compilers.
#
# Builds Fallout4_custom.exe from every source change since the `baseline` tag, committed or not.
#
# custom_exe.py compares the working tree with HEAD, so committed edits would vanish from its view. This script keeps a
# second checkout fixed at `baseline`, applies the whole difference to it as uncommitted edits, and builds from there.
#
# usage: powershell -File devtools\build_custom_vs2026.ps1 -Image <your plain-code Fallout4.exe> [-Deploy C:\FO4_test]
param([string]$Image = 'C:\FO4 1_10_163_0\Fallout4.exe', [string]$Deploy = '', [string]$Worktree = 'F4Build\wt', [string]$Base = '00cee10bb6d00c76f442f3a86f49d6588ce77835')   # -Base: the commit or tag that holds the unedited f4_decomp source (in the published tree: the upstream commit, see README)
$ErrorActionPreference = 'Stop'
function Resolve-Full([string]$Path) { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path) }
$Image = Resolve-Full $Image; $Worktree = (Resolve-Full $Worktree).TrimEnd('\'); if ($Deploy) { $Deploy = Resolve-Full $Deploy }   # absolute: the build runs in another folder
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$env:Path = "C:\Program Files\Git\cmd;$env:Path"
foreach ($v in @{F4_MSVC_ROOT='vs2012'; F4_MSVC2010_ROOT='vs2010'; F4_MSVC2008_ROOT='vs2008'; F4_MSVC2005_ROOT='vs2005'}.GetEnumerator()) {
    if (-not (Test-Path "env:$($v.Key)")) { Set-Item "env:$($v.Key)" (Resolve-Full "F4Toolchain\$($v.Value)") }
    $dir = (Get-Item "env:$($v.Key)").Value
    if (-not (Test-Path -LiteralPath $dir)) { throw "$($v.Key): no compiler at $dir. Unpack it there with tools\get_$($v.Value).py, or set `$env:$($v.Key)" }
}
if (-not (Test-Path -LiteralPath $Image)) { throw "-Image: no file at $Image" }
if (-not (Test-Path -LiteralPath (Join-Path $root 'f4_decomp_exe-main\tools\custom_exe.py'))) { throw "f4_decomp_exe is not at $root\f4_decomp_exe-main (README.md, 'What you need')" }
function Invoke-Git { & git @args; if ($LASTEXITCODE) { throw "git $($args -join ' ') failed" } }

if (-not (Test-Path $Worktree)) {
    New-Item -ItemType Directory -Force (Split-Path -Parent $Worktree) | Out-Null
    Invoke-Git -C $root worktree add --detach $Worktree $Base
}
# The scratch folder is inside this repository by default. If it were a plain folder and not a checkout of its own, git
# would take the repository around it, and the reset below would wipe the real source tree: stop instead.
$top = & git -C $Worktree rev-parse --show-toplevel
if ($LASTEXITCODE -or -not $top -or (Resolve-Full $top).TrimEnd('\') -ne $Worktree -or $Worktree -eq $root) { throw "-Worktree: $Worktree is not a scratch checkout of its own (git finds '$top'). Delete that folder, run 'git worktree prune', and start again, or name another" }
Invoke-Git -C $Worktree reset -q --hard $Base
Invoke-Git -C $Worktree clean -fdq
$patch = Join-Path (Split-Path -Parent $Worktree) 'changes.patch'
Invoke-Git -C $root diff $Base "--output=$patch" -- src include build
if ((Get-Item $patch).Length -gt 0) { Invoke-Git -C $Worktree apply --whitespace=nowarn $patch }

$exe = Join-Path $root 'f4_decomp_exe-main'
Push-Location $exe
try { & python tools\custom_exe.py --image $Image --source $Worktree; $code = $LASTEXITCODE } finally { Pop-Location }
if ($code) { throw "custom_exe.py failed ($code)" }
& python (Join-Path $root 'devtools\add_dpi_manifest.py') (Join-Path $exe '.local\Fallout4_custom.exe')   # the window is not enlarged by Windows display scaling
if ($LASTEXITCODE) { throw "add_dpi_manifest.py failed ($LASTEXITCODE)" }

if ($Deploy) {
    if (Get-Process Fallout4 -ErrorAction SilentlyContinue) { throw 'the game is running; close it before deploying' }
    Copy-Item (Join-Path $exe '.local\Fallout4_custom.exe') (Join-Path $Deploy 'Fallout4.exe') -Force
    $dll = Join-Path $root 'rhi\out\f4rhi.dll'
    if (Test-Path $dll) { Copy-Item $dll $Deploy -Force }
    "deployed to $Deploy"
}
