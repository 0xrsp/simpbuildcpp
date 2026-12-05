# Old vs new build setups on a real project (scratch copies only; never the project's own build dirs or the user's
# cache). Setups:
#   cmake      CMake + Ninja (the previous setup)
#   cmake+sb   CMake + Ninja with simpbuild cc as the compiler launcher (phases 1-2)
#   sb         simpbuild build with projects\<name>.sb (phase 3: own executor, cache, PCH)
#   sb-nocache simpbuild build --no-cache (phase 3 without the cache: executor + PCH only)
# Scenarios (wall time, median of -Reps runs):
#   full-cold      a new checkout, empty cache: configure (CMake setups) + full build
#   new-worktree   a second checkout while the cache holds the first one's build: configure + full build
#   noop           build again, nothing changed
#   edit-cpp       one leaf .cpp edited (content change)
#   edit-header    a widely included project header edited
#   edit-wait      header edited, 8 s pass (you're reading / typing), then build; with `simpbuild serve` running for
#                  the simpbuild setups (it compiles on save), without it for cmake
#   tools\compare.ps1 -Project K:\source\sane-win-term -Header src\term\term.h -Leaf src\ui\tabbar.cpp [-Reps 3]
param(
    [Parameter(Mandatory)] [string] $Project,
    [Parameter(Mandatory)] [string] $Header,
    [Parameter(Mandatory)] [string] $Leaf,
    [string] $Config = "Debug",
    [int] $Reps = 3,
    [string[]] $Setups = @("cmake", "cmake+sb", "sb", "sb-nocache"),
    [switch] $Keep
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $PSScriptRoot
$sb = Join-Path $here "build\release\simpbuild.exe"
$include = Join-Path $here "cmake\simpbuild.cmake"
$name = Split-Path -Leaf $Project
$manifest = Join-Path $here "projects\$name.sb"
$cfg = $Config.ToLower()
Add-Type -Namespace SbCmp -Name K -MemberDefinition '[DllImport("kernel32.dll", CharSet=CharSet.Unicode)] public static extern uint GetLongPathName(string s, System.Text.StringBuilder b, uint n);'
function LongPath($p) { $b = New-Object System.Text.StringBuilder 2048; [SbCmp.K]::GetLongPathName($p, $b, 2048) | Out-Null; $b.ToString() }
$scratch = LongPath (New-Item -ItemType Directory -Force (Join-Path ((Get-Item $env:TEMP).FullName) ("sbcmp-$name-" + (Get-Random)))).FullName
$env:SIMPBUILD_SLOT_NAME = "sbcmp-" + (Get-Random)
Remove-Item Env:SIMPBUILD_DISABLE -ErrorAction SilentlyContinue

function Copy-Tree($dst) {
    robocopy $Project $dst /E /NFL /NDL /NJH /NJS /NP /XD build out .git .overseer .claude .vs .cache | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
    New-Item -ItemType Directory -Force (Join-Path $dst ".git") | Out-Null
}
function Bin($src, $setup) { Join-Path $src ("build\" + ($setup -replace '\+', '-')) }

# Configure (CMake setups) + build; returns seconds. $configure: include the configure step.
function Build($setup, $src, [bool]$configure) {
    $bin = Bin $src $setup
    $t = [Diagnostics.Stopwatch]::StartNew()
    if ($setup -like "cmake*") {
        if ($configure) {
            $a = @("-S", $src, "-B", $bin, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=$Config", "-DCMAKE_C_COMPILER=clang-cl",
                   "-DCMAKE_CXX_COMPILER=clang-cl", "-DCMAKE_RC_COMPILER=llvm-rc", "-DCMAKE_LINKER_TYPE=LLD")
            if ($setup -eq "cmake+sb") { $a += @("-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=$include", "-DSIMPBUILD_EXE=$sb") }
            & cmake @a | Out-Null
            if ($LASTEXITCODE) { throw "configure failed ($setup, $src)" }
        }
        $log = & ninja -C $bin 2>&1
    } else {
        $a = @("build", "-f", $manifest, "-S", $src, "-B", $bin, "-c", $cfg)
        if ($setup -eq "sb-nocache") { $a += "--no-cache" }
        $log = & $sb @a 2>&1
    }
    $t.Stop()
    if ($LASTEXITCODE) { $log | Select-Object -Last 30 | Out-Host; throw "build failed ($setup, $src)" }
    $t.Elapsed.TotalSeconds
}
function Edit-File($path) { Add-Content -Path $path -Value ("// compare.ps1 edit " + (Get-Random)) -Encoding UTF8 }
function Median($xs) { $s = @($xs | Sort-Object); $s[[int][math]::Floor(($s.Count - 1) / 2)] }
function Use-Cache($dir) { $env:SIMPBUILD_DIR = $dir; New-Item -ItemType Directory -Force $dir | Out-Null }

$results = [ordered]@{}
foreach ($setup in $Setups) { $results[$setup] = [ordered]@{} }
$usesCache = @{ "cmake" = $false; "cmake+sb" = $true; "sb" = $true; "sb-nocache" = $false }

"project $name ($Config), $Reps reps, scratch $scratch"
for ($rep = 1; $rep -le $Reps; $rep++) {
    foreach ($setup in $Setups) {
        $wt1 = Join-Path $scratch "r$rep-$($setup -replace '\+','-')-wt1"
        $wt2 = Join-Path $scratch "r$rep-$($setup -replace '\+','-')-wt2"
        Copy-Tree $wt1; Copy-Tree $wt2
        Use-Cache (Join-Path $scratch "cache-r$rep-$($setup -replace '\+','-')")
        $r = $results[$setup]
        $r["full-cold"] += ,(Build $setup $wt1 $true)
        $r["new-worktree"] += ,(Build $setup $wt2 $true)
        $r["noop"] += ,(Build $setup $wt2 $false)
        Edit-File (Join-Path $wt2 $Leaf); $r["edit-cpp"] += ,(Build $setup $wt2 $false)
        Edit-File (Join-Path $wt2 $Header); $r["edit-header"] += ,(Build $setup $wt2 $false)
        $daemon = $null
        if ($usesCache[$setup]) { $daemon = Start-Process -FilePath $sb -ArgumentList "serve" -WindowStyle Hidden -PassThru; Start-Sleep -Milliseconds 500 }
        # The daemon learns commands from compiles: rebuild dependents of $Header with it running before the timed edit.
        Edit-File (Join-Path $wt2 $Header); Build $setup $wt2 $false | Out-Null
        if ($usesCache[$setup]) { Start-Sleep -Milliseconds 800 }
        Edit-File (Join-Path $wt2 $Header); Start-Sleep -Seconds 8
        $r["edit-wait"] += ,(Build $setup $wt2 $false)
        if ($daemon) { & $sb serve --stop | Out-Null; Start-Sleep -Milliseconds 300; if (-not $daemon.HasExited) { $daemon.Kill() } }
        "  rep $rep $setup done"
    }
}

""
$scenarios = @("full-cold", "new-worktree", "noop", "edit-cpp", "edit-header", "edit-wait")
$line = "| scenario | " + (($Setups) -join " | ") + " |"
$line; "|---|" + ("---|" * $Setups.Count)
foreach ($s in $scenarios) {
    $cells = foreach ($setup in $Setups) { "{0:N1} s" -f (Median $results[$setup][$s]) }
    "| $s | " + ($cells -join " | ") + " |"
}
""
"all runs (s):"
foreach ($setup in $Setups) { foreach ($s in $scenarios) { "  {0,-11} {1,-13} {2}" -f $setup, $s, (($results[$setup][$s] | ForEach-Object { "{0:N1}" -f $_ }) -join " ") } }
if (-not $Keep) { Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue }
