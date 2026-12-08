param(
    [string]$BuildDir = '',          # default: <this folder>\build
    [ValidateSet('all', 'kzvu', 'gs', 'ps2recomp')][string]$Part = 'all',
    [switch]$NoTests,                # skip running ps2x_tests.exe at the end
    [switch]$CheatMenu,              # optional F2 cheat menu (cheats), default OFF: docs/CHEATS.md
    [switch]$Trainer,                # optional F3 trainer panel, default OFF: docs/TRAINER.md
    # PS2Recomp compiler. clang (default): clang-cl + lld-link 23.1.5 with Ninja, the release route of the ports
    # (docs/PGO.md); without LLVM the build stops with a message instead of switching compilers. msvc: Visual Studio
    # 2022 generator, as before 2026-12-08. kzvu.lib and pcsx2gs.dll are built with MSVC either way.
    [ValidateSet('msvc', 'clang')][string]$Toolchain = 'clang',
    [string]$LlvmDir = '',           # clang: LLVM root with bin\clang-cl.exe (default: $env:PS2X_LLVM_DIR, then
                                     # third_party\_llvm\llvm-23.1.5 from tools\fetch_llvm.py, then C:\Program Files\LLVM)
    [ValidateSet('off', 'generate', 'use')][string]$Pgo = 'off',  # clang only: PGO training build / optimised build
    [string]$PgoProfile = '',        # -Pgo use: the merged .profdata (tools/pgo/pgo_train.py merge)
    [ValidateSet('off', 'runtime', 'all')][string]$Lto = 'off'    # clang only: ThinLTO for ps2_runtime / every target
)
# Builds everything from third_party\ in this folder (fetch_deps.ps1 first in a fresh clone; FFmpeg's pinned
# prebuilt package is downloaded by CMake unless third_party\_downloads has it). Order: kzvu.lib (PCSX2 microVU,
# linked into the runtime) -> pcsx2gs.dll (PCSX2 hardware GS) -> PS2Recomp (ps2_recomp, ps2_analyzer, ps2_runtime +
# ps2EntryRunner, the test programs), then the tests. Needs Visual Studio 2022 (MSVC x64) and CMake 3.24+, and for
# the default -Toolchain clang the official LLVM 23.1.5 Windows package (python tools\fetch_llvm.py, docs/PGO.md).
# Run in PowerShell, not Git Bash (Git Bash rewrites /DWIN32-style flags into paths).
#   python tools\fetch_llvm.py
#   powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain msvc
# PS2Recomp build folders: build\clang[-pgogen|-pgo][-lto-<mode>]\ps2recomp (clang); build\ps2recomp (msvc).
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if ($BuildDir -eq '') { $BuildDir = Join-Path $root 'build' }
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$src = Join-Path $root 'third_party\src'
$dl = Join-Path $root 'third_party\_downloads'
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    foreach ($c in 'C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe',
                   'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe') {
        if (Test-Path $c) { $cmake = $c; break }
    }
}
if (-not $cmake) { throw 'cmake not found (install Visual Studio 2022 with C++ CMake tools)' }
$testPython = $null
if (($Part -in 'all', 'ps2recomp') -and (-not $NoTests -or $Pgo -eq 'use')) {
    $testPython = (Get-Command python -ErrorAction SilentlyContinue).Source
    if (-not $testPython) { $testPython = (Get-Command python3 -ErrorAction SilentlyContinue).Source }
    if (-not $testPython) { throw 'Python 3 is required to validate named test results and -Pgo use profiles (or explicitly use -NoTests)' }
    & $testPython -c 'import sys; sys.exit(0 if sys.version_info >= (3, 9) else 1)' *> $null
    if ($LASTEXITCODE -ne 0) { throw 'Python 3.9 or later is required for test validation' }
}
$gen = @('-G', 'Visual Studio 17 2022', '-A', 'x64')
if ($Toolchain -eq 'msvc' -and ($Pgo -ne 'off' -or $Lto -ne 'off')) {
    throw '-Pgo and -Lto need -Toolchain clang (MSVC builds use PS2X_RUNTIME_LTCG for link-time code generation)'
}
if ($Pgo -eq 'use') {
    if ($PgoProfile -eq '' -or -not (Test-Path -LiteralPath $PgoProfile -PathType Leaf)) {
        throw "-Pgo use needs -PgoProfile <merged .profdata> (got '$PgoProfile')"
    }
    $PgoProfile = (Resolve-Path -LiteralPath $PgoProfile).Path
}

# clang-cl needs the MSVC headers and libraries (vcvars64) and Ninja; the VS generator finds them by itself.
function Import-MsvcEnvironment {
    if ($env:VCToolsInstallDir -and $env:INCLUDE) { return }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = $null
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    $candidates = @()
    if ($vs) { $candidates += (Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat') }
    $candidates += 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
                   'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    $vcvars = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $vcvars) { throw 'vcvars64.bat not found (install Visual Studio 2022 with the C++ x64 tools)' }
    $lines = & cmd.exe /d /c "`"$vcvars`" >nul 2>nul && set"
    if ($LASTEXITCODE -ne 0) { throw "vcvars64.bat failed: $vcvars" }
    foreach ($line in $lines) {
        $i = $line.IndexOf('=')
        if ($i -gt 0) { Set-Item -Path "Env:$($line.Substring(0, $i))" -Value $line.Substring($i + 1) }
    }
}

$cfgDir = 'Release'          # multi-config output folder; Ninja (clang) has none
$recompTree = 'ps2recomp'
$recompTarget = 'ALL_BUILD'
$recompGen = $gen
$recompFlags = @('-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /MP /bigobj /utf-8', '-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /MP /utf-8')
if (($Toolchain -eq 'clang') -and ($Part -in 'all', 'ps2recomp')) {
    $pinnedLlvm = Join-Path $root 'third_party\_llvm\llvm-23.1.5'   # python tools\fetch_llvm.py puts it there
    if ($LlvmDir -eq '') {
        if ($env:PS2X_LLVM_DIR) { $LlvmDir = $env:PS2X_LLVM_DIR }
        elseif (Test-Path (Join-Path $pinnedLlvm 'bin\clang-cl.exe')) { $LlvmDir = $pinnedLlvm }
        else { $LlvmDir = 'C:\Program Files\LLVM' }
    }
    $llvmBin = Join-Path $LlvmDir 'bin'
    foreach ($tool in 'clang-cl.exe', 'lld-link.exe', 'llvm-lib.exe', 'llvm-rc.exe') {
        if (-not (Test-Path (Join-Path $llvmBin $tool))) {
            throw ("$tool not found in $llvmBin. The default compiler is clang-cl: run python tools\fetch_llvm.py " +
                   '(LLVM 23.1.5, docs/PGO.md) or pass -LlvmDir / set PS2X_LLVM_DIR; for the Visual Studio compiler ' +
                   'pass -Toolchain msvc.')
        }
    }
    Import-MsvcEnvironment
    $ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
    if (-not $ninja) {
        $c = Join-Path (Split-Path (Split-Path (Split-Path $cmake))) 'Ninja\ninja.exe'  # Visual Studio's CMake ships Ninja
        if (Test-Path $c) { $ninja = $c }
    }
    if (-not $ninja) { throw 'ninja not found (Visual Studio 2022 C++ CMake tools include it)' }
    $clangVersion = (& (Join-Path $llvmBin 'clang-cl.exe') --version | Select-Object -First 1)
    "== toolchain: $clangVersion ($llvmBin)"
    if ($clangVersion -notmatch 'version 23\.1\.5\b') {
        "   note: the release route is tested with LLVM 23.1.5 (tools\fetch_llvm.py); profiles only work with the LLVM that wrote them"
    }
    $cfgDir = ''
    $recompTree = 'clang' + $(if ($Pgo -eq 'generate') { '-pgogen' } elseif ($Pgo -eq 'use') { '-pgo' } else { '' }) +
                  $(if ($Lto -ne 'off') { "-lto-$Lto" } else { '' }) + '\ps2recomp'
    $recompTarget = 'all'
    $tool = { param($n) (Join-Path $llvmBin $n) -replace '\\', '/' }
    $recompGen = @('-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$($ninja -replace '\\', '/')", '-DCMAKE_BUILD_TYPE=',
                   "-DCMAKE_C_COMPILER=$(& $tool 'clang-cl.exe')", "-DCMAKE_CXX_COMPILER=$(& $tool 'clang-cl.exe')",
                   "-DCMAKE_LINKER=$(& $tool 'lld-link.exe')", "-DCMAKE_AR=$(& $tool 'llvm-lib.exe')",
                   "-DCMAKE_RC_COMPILER=$(& $tool 'llvm-rc.exe')",
                   "-DPS2X_PGO=$($Pgo.ToUpper())", "-DPS2X_LTO=$Lto")
    if ($Pgo -eq 'use') {
        # Ninja does not track the profile file. Use a copy named after its content: a new profile changes the compile
        # flags, so everything is rebuilt with it, and the same profile again rebuilds nothing.
        $treeDir = Join-Path $BuildDir $recompTree
        New-Item -ItemType Directory -Force $treeDir | Out-Null
        $profileHash = (Get-FileHash -LiteralPath $PgoProfile -Algorithm SHA256).Hash.Substring(0, 16).ToLower()
        $usedProfile = Join-Path $treeDir "pgo-$profileHash.profdata"
        if (-not (Test-Path -LiteralPath $usedProfile)) {
            Get-ChildItem -LiteralPath $treeDir -Filter 'pgo-*.profdata' | Remove-Item -Force
            Copy-Item -LiteralPath $PgoProfile -Destination $usedProfile
        }
        "== profile: $PgoProfile (sha256 $profileHash...)"
        $recompGen += "-DPS2X_PGO_PROFILE=$($usedProfile -replace '\\', '/')"
    }
    # No CMAKE_BUILD_TYPE, so the flags are exactly these (as in the ports' release builds). -msse4.1 comes from
    # cmake/PS2XClangRelease.cmake. -Wno-everything keeps the log readable; with -Pgo use the two profile warnings
    # stay on and tools/pgo/pgo_train.py check counts them.
    $recompFlags = @('-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /bigobj /utf-8 /O2 /DNDEBUG -Wno-everything',
                     '-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /utf-8 /O2 /DNDEBUG -Wno-everything')
}

function Step([string]$name, [string[]]$configure, [string[]]$targets) {
    $log = Join-Path $BuildDir "$($name -replace '[\\/]', '-').log"
    "== $name -> $log"
    $ErrorActionPreference = 'Continue'   # a native command's stderr line must not stop the script
    & $cmake @configure 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 $log
    if ($LASTEXITCODE -ne 0) { $ErrorActionPreference = 'Stop'; Get-Content $log -Tail 30; throw "$name configure failed" }
    foreach ($t in $targets) {
        & $cmake --build (Join-Path $BuildDir $name) --config Release --target $t --parallel 2>&1 |
            ForEach-Object { "$_" } | Out-File -Append -Encoding utf8 $log
        if ($LASTEXITCODE -ne 0) {
            $ErrorActionPreference = 'Stop'
            Get-Content $log | Select-String -Pattern ': (fatal )?error ' | Select-Object -First 20 | ForEach-Object { $_.Line }
            throw "$name target $t failed"
        }
    }
    $ErrorActionPreference = 'Stop'
    "   ok"
}

$missing = @('raylib', 'SDL2-2.30.9', 'elfio', 'fmt', 'rabbitizer', 'toml11', 'libdwarf', 'nlohmann_json') |
    Where-Object { -not (Test-Path (Join-Path $src $_)) }
if (-not (Test-Path (Join-Path $dl 'pcsx2_646df006a4\pcsx2'))) { $missing += 'pcsx2_646df006a4' }
if ($missing) { throw "missing dependencies ($($missing -join ', ')): run fetch_deps.ps1 first" }

New-Item -ItemType Directory -Force $BuildDir | Out-Null
$kzvuLib = Join-Path $BuildDir 'kzvu\Release\kzvu.lib'

if ($Part -in 'all', 'kzvu') {
    Step 'kzvu' (@('-S', (Join-Path $src 'kzvu'), '-B', (Join-Path $BuildDir 'kzvu')) + $gen +
        @("-DKZVU_PCSX2_DIR=$(Join-Path $dl 'pcsx2_646df006a4')", '-DKZVU_BUILD_TEST=OFF')) @('kzvu')
}
if ($Part -in 'all', 'gs') {
    Step 'pcsx2gs' (@('-S', (Join-Path $src 'pcsx2gs\pcsx2-gs'), '-B', (Join-Path $BuildDir 'pcsx2gs')) + $gen) @('pcsx2gs')
}
if ($Part -in 'all', 'ps2recomp') {
    $fc = @('RAYLIB=raylib', 'ELFIO=elfio', 'TOML11=toml11', 'FMT=fmt', 'LIBDWARF=libdwarf', 'RABBITIZER=rabbitizer',
            'NLOHMANN_JSON=nlohmann_json') | ForEach-Object { $k, $v = $_ -split '='; "-DFETCHCONTENT_SOURCE_DIR_$k=$(Join-Path $src $v)" }
    # FFmpeg: a local copy of the pinned prebuilt zip when there is one, else the runtime's CMake downloads it.
    $ffmpeg = Join-Path $dl 'ffmpeg-n7.1-241205-lgpl-amd64-shared.zip'
    if (Test-Path $ffmpeg) { $fc += "-DPS2X_FFMPEG_ARCHIVE=$ffmpeg" }
    $opts = @('-DPS2X_BUILD_RECOMP=ON', '-DPS2X_BUILD_ANALYZER=ON', '-DPS2X_BUILD_RUNTIME=ON', '-DPS2X_BUILD_TEST=ON',
              '-DPS2X_BUILD_STUDIO=OFF', '-DPS2X_ENABLE_FFMPEG=ON', '-DPS2X_ENABLE_DEBUG_UI=OFF', '-DPS2X_ENABLE_SCCACHE=OFF',
              '-DPS2X_ENABLE_AGRESSIVE_LOGS=OFF', '-DFETCHCONTENT_FULLY_DISCONNECTED=ON',
              '-DPS2X_IOP_BUILD_TESTS=ON', '-DBUILD_TESTING=ON',
              "-DDOD_KZVU_LIB=$kzvuLib",
              # F2 / F3 cheat tools stay compiled out unless asked for (both default OFF)
              "-DPS2X_ENABLE_CHEAT_MENU=$(if ($CheatMenu) { 'ON' } else { 'OFF' })",
              "-DPS2X_ENABLE_TRAINER=$(if ($Trainer) { 'ON' } else { 'OFF' })") + $recompFlags
    $tree = Join-Path $BuildDir $recompTree
    Step $recompTree (@('-S', (Join-Path $src 'PS2Recomp'), '-B', $tree) + $recompGen + $opts + $fc) @($recompTarget)
    $buildLog = Join-Path $BuildDir "$($recompTree -replace '[\\/]', '-').log"
    if ($Pgo -eq 'use') {
        # Functions whose control flow changed since the profile was recorded silently get no profile data: say how many.
        & $testPython (Join-Path $root 'tools\pgo\pgo_train.py') check --build-log $buildLog
    }
    if (-not $NoTests) {
        # 24 of ps2x_tests' cases are named known failures: they expect upstream's behaviour where this base follows the
        # hardware / PCSX2 (BUILD_VERIFICATION.md). The other suites (IOP, GS cache) must all pass.
        $ErrorActionPreference = 'Continue'
        $savedProfileFile = $env:LLVM_PROFILE_FILE
        if ($Pgo -eq 'generate') {
            # Instrumented test programs write a profile at exit: keep those out of the test folders.
            $env:LLVM_PROFILE_FILE = Join-Path $tree 'test-profraw\%p.profraw'
        }
        $exe = Join-Path $tree "ps2xTest\$cfgDir\ps2x_tests.exe"
        $testLog = Join-Path $BuildDir $(if ($Toolchain -eq 'msvc') { 'ps2x_tests.log' } else { "ps2x_tests-$($recompTree -replace '[\\/]', '-').log" })
        "== ps2x_tests -> $testLog"
        Push-Location (Split-Path $exe)
        try { & $exe 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 $testLog; $code = $LASTEXITCODE }
        finally { Pop-Location }
        Get-Content $testLog -Tail 4
        "   exit $code (failed tests)"
        & $testPython (Join-Path $root 'tools\check_test_results.py') $testLog --exit-code $code
        if ($LASTEXITCODE -ne 0) {
            $ErrorActionPreference = 'Stop'
            throw 'ps2x_tests has new failures, an incomplete report, or an inconsistent exit code'
        }
        # The top-level CMakeLists has no enable_testing(), so CTest sees nothing: run the suites directly.
        $failed = 0
        "== IOP tests"
        $iopTargets = [regex]::Matches((Get-Content -Raw (Join-Path $src 'PS2Recomp\ps2xIOP\CMakeLists.txt')),
                                       'add_executable\((\S+_tests)\s')
        if ($iopTargets.Count -eq 0) { throw 'no IOP test targets found' }
        $iopTests = @($iopTargets | ForEach-Object {
            $path = Join-Path $tree "ps2xIOP\$cfgDir\$($_.Groups[1].Value).exe"
            if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "missing IOP test executable: $path" }
            Get-Item -LiteralPath $path
        })
        foreach ($e in $iopTests) {
            Push-Location $e.DirectoryName
            try { $out = & $e.FullName 2>&1 | ForEach-Object { "$_" }; $code = $LASTEXITCODE } finally { Pop-Location }
            "   {0}: exit {1} | {2}" -f $e.Name, $code, ($out | Select-Object -Last 1)
            if ($code -ne 0) { $failed++ }
        }
        "== GS cache tests (one process per test name, as gs_cache\CMakeLists.txt registers them)"
        $suites = [regex]::Matches((Get-Content -Raw (Join-Path $src 'PS2Recomp\ps2xTest\gs_cache\CMakeLists.txt')),
                                   'add_gs_cache_suite\((\S+)\s+\S+\s+\S+\s+([^)]*)\)')
        $n = 0; $bad = 0
        foreach ($s in $suites) {
            $exe = Join-Path $tree "ps2xTest\gs_cache\$cfgDir\$($s.Groups[1].Value).exe"
            if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "missing GS cache test executable: $exe" }
            foreach ($t in ($s.Groups[2].Value -split '\s+' | Where-Object { $_ })) {
                & $exe $t *> $null; $n++
                if ($LASTEXITCODE -ne 0) { $bad++; "   FAIL $($s.Groups[1].Value) $t" }
            }
        }
        "   {0}/{1} passed" -f ($n - $bad), $n
        $env:LLVM_PROFILE_FILE = $savedProfileFile
        if ($Pgo -eq 'generate') {
            $raw = @(Get-ChildItem -LiteralPath (Join-Path $tree 'test-profraw') -Filter *.profraw -ErrorAction SilentlyContinue)
            "   instrumented build: $($raw.Count) .profraw file(s) in $(Join-Path $tree 'test-profraw')"
        }
        if ($n -eq 0) { throw 'no GS cache tests found' }
        if ($bad) { $failed++ }
        $ErrorActionPreference = 'Stop'
        if ($failed) { throw "$failed test suite(s) failed" }
    }
}
