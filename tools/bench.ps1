# Real-project check: copies a project twice into a scratch dir ("worktrees" wt1, wt2), then measures
#   plain   : wt1 built without simpbuild (baseline)
#   cold    : wt1 rebuilt through simpbuild with an empty cache
#   warm    : wt2 built through simpbuild (cache filled by wt1: the new-worktree case)
# and runs the project's test exe from wt2 when one is given. Uses its own cache dir and slot names, never the user's.
#   tools\bench.ps1 -Project K:\source\sane-win-term [-Config Debug] [-Tests sane-term-tests.exe] [-Jobs 0] [-Keep]
param(
    [Parameter(Mandatory)] [string] $Project,
    [string] $Config = "Debug",
    [string] $Tests = "",
    [int] $Jobs = 0,
    [switch] $Keep
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $PSScriptRoot
$sb = Join-Path $here "build\release\simpbuild.exe"
if (-not (Test-Path $sb)) { $sb = Join-Path $here "build\debug\simpbuild.exe" }
$include = Join-Path $here "cmake\simpbuild.cmake"
$name = Split-Path -Leaf $Project
$scratch = Join-Path ((Get-Item $env:TEMP).FullName) ("sbbench-" + $name + "-" + (Get-Random))
New-Item -ItemType Directory -Force $scratch | Out-Null
Add-Type -Namespace SbBench -Name K -MemberDefinition '[DllImport("kernel32.dll", CharSet=CharSet.Unicode)] public static extern uint GetLongPathName(string s, System.Text.StringBuilder b, uint n);'
$buf = New-Object System.Text.StringBuilder 2048; [SbBench.K]::GetLongPathName($scratch, $buf, 2048) | Out-Null; $scratch = $buf.ToString()

$env:SIMPBUILD_DIR = Join-Path $scratch "cache"
$env:SIMPBUILD_SLOT_NAME = "sbbench-" + (Get-Random)
if ($Jobs -gt 0) { $env:SIMPBUILD_JOBS = "$Jobs" }

function Copy-Tree($dst) {
    # Working tree only (no build dirs, no nested worktrees, no .git): the sources are what matter. An empty .git dir
    # marks the root like a real worktree.
    robocopy $Project $dst /E /NFL /NDL /NJH /NJS /NP /XD build out .git .overseer .claude .vs .cache | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
    New-Item -ItemType Directory -Force (Join-Path $dst ".git") | Out-Null
}

function Configure($src, $bin, [bool]$withSb) {
    $a = @("-S", $src, "-B", $bin, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=$Config",
           "-DCMAKE_C_COMPILER=clang-cl", "-DCMAKE_CXX_COMPILER=clang-cl", "-DCMAKE_RC_COMPILER=llvm-rc",
           "-DCMAKE_LINKER_TYPE=LLD")
    if ($withSb) { $a += @("-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=$include", "-DSIMPBUILD_EXE=$sb") }
    & cmake @a | Out-Null
    if ($LASTEXITCODE) { throw "configure failed: $src" }
}

function Build($bin, $label) {
    $t = [Diagnostics.Stopwatch]::StartNew()
    $log = & ninja -C $bin 2>&1
    $t.Stop()
    if ($LASTEXITCODE) { $log | Select-Object -Last 40 | Out-Host; throw "build failed: $label" }
    $warn = ($log | Select-String -Pattern "warning" -SimpleMatch).Count
    "{0,-6} {1,7:N1} s   ({2} warning lines)" -f $label, $t.Elapsed.TotalSeconds, $warn
}

$wt1 = Join-Path $scratch "wt1"; $wt2 = Join-Path $scratch "wt2"
Copy-Tree $wt1; Copy-Tree $wt2
"scratch: $scratch"
"simpbuild: $sb"

Configure $wt1 (Join-Path $wt1 "build\plain") $false
Build (Join-Path $wt1 "build\plain") "plain"

Configure $wt1 (Join-Path $wt1 "build\sb") $true
& $sb clear | Out-Null
Build (Join-Path $wt1 "build\sb") "cold"

Configure $wt2 (Join-Path $wt2 "build\sb") $true
Build (Join-Path $wt2 "build\sb") "warm"
""
& $sb stats

# Debug info of a warm (cache-hit) exe must point into wt2, not wt1.
$pdb = Get-ChildItem (Join-Path $wt2 "build\sb") -Filter *.pdb | Sort-Object Length -Descending | Select-Object -First 1
if ($pdb) {
    $files = & llvm-pdbutil dump -files $pdb.FullName | Select-String -Pattern '\\src\\' | Select-Object -First 400
    $inWt2 = ($files | Where-Object { $_.Line -like "*$wt2*" }).Count
    $inWt1 = ($files | Where-Object { $_.Line -like "*$wt1\*" }).Count
    ""
    "pdb {0}: {1} source paths under wt2, {2} under wt1 (must be 0)" -f $pdb.Name, $inWt2, $inWt1
}

if ($Tests) {
    $exe = Join-Path $wt2 "build\sb\$Tests"
    ""
    "tests ($Tests from the warm build):"
    & $exe | Select-Object -Last 3
    "exit $LASTEXITCODE"
}

if (-not $Keep) { Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue }
