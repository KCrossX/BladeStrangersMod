# Builds build\winmm.dll (32-bit) with MSVC. Pass -Install to copy it into game\.
param([switch] $Install, [switch] $Debug)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'No Visual Studio with x86 C++ tools found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvarsall.bat'

$out = Join-Path $root 'build'
New-Item -ItemType Directory -Force $out | Out-Null

$sources = @(
    'src\proxy\proxy.cpp', 'src\proxy\winmm_forwards.cpp',
    'src\mod\main.cpp', 'src\mod\log.cpp', 'src\mod\iat.cpp', 'src\mod\winmm_wraps.cpp',
    'src\mod\hooks.cpp', 'src\mod\probes.cpp', 'src\mod\battle.cpp', 'src\mod\memscan.cpp', 'src\mod\savestate.cpp', 'src\mod\crashlog.cpp', 'src\mod\allocprof.cpp', 'src\mod\latency.cpp', 'src\mod\pacing.cpp', 'src\mod\audio.cpp', 'src\mod\gljournal.cpp', 'src\mod\stability.cpp', 'src\mod\taskgate.cpp', 'src\mod\texbackup.cpp', 'src\mod\glstate.cpp', 'src\mod\bufbackup.cpp', 'src\mod\determinism.cpp', 'src\mod\clockprobe.cpp', 'src\mod\arena.cpp', 'src\mod\snap2.cpp', 'src\mod\rollback.cpp', 'src\mod\overlay.cpp', 'src\mod\netplay.cpp', 'src\mod\locktrack.cpp', 'src\mod\macro.cpp', 'src\mod\window.cpp', 'src\mod\hudprobe.cpp', 'src\mod\fightprof.cpp', 'src\mod\glfast.cpp', 'src\mod\autotest.cpp'
) | ForEach-Object { "`"$(Join-Path $root $_)`"" }

$opt = if ($Debug) { '/Od /Zi' } else { '/O2 /Zi' }

# MinHook (vendored at third_party\minhook, v1.3.4) built as a static lib.
$mh = Join-Path $root 'third_party\minhook'
$mhObj = Join-Path $out 'minhook'
New-Item -ItemType Directory -Force $mhObj | Out-Null
$mhSources = @('src\buffer.c', 'src\hook.c', 'src\trampoline.c', 'src\hde\hde32.c') |
    ForEach-Object { "`"$(Join-Path $mh $_)`"" }
$mhBuild = "cl /nologo /c /W3 /MT $opt /Fo`"$mhObj\\`" /Fd`"$mhObj\\`" $($mhSources -join ' ') && " +
           "lib /nologo /OUT:`"$out\minhook.lib`" `"$mhObj\*.obj`""

# GekkoNet (vendored at third_party\gekkonet) as a static lib: C++20 and ~30 s,
# so only when one of its files is newer than the lib.
$gk = Join-Path $root 'third_party\gekkonet'
$gkObj = Join-Path $out 'gekkonet'
$gkLib = Join-Path $out $(if ($Debug) { 'gekkonet_d.lib' } else { 'gekkonet.lib' })
$gkBuild = 'cd .'
$newest = (Get-ChildItem $gk -Recurse -File -Include *.h, *.cpp | Measure-Object LastWriteTime -Maximum).Maximum
if (-not (Test-Path $gkLib) -or (Get-Item $gkLib).LastWriteTime -lt $newest) {
    New-Item -ItemType Directory -Force $gkObj | Out-Null
    $gkSources = Get-ChildItem (Join-Path $gk 'src\*.cpp') | ForEach-Object { "`"$($_.FullName)`"" }
    $gkBuild = "cl /nologo /MP4 /c /std:c++20 /W2 /EHsc /MT $opt /D_CRT_SECURE_NO_WARNINGS /DGEKKONET_STATIC /DGEKKONET_NO_ASIO " +
               "/I`"$gk\include`" /I`"$gk\include\private`" /I`"$gk\thirdparty`" /Fo`"$gkObj\\`" /Fd`"$gkObj\\`" $($gkSources -join ' ') && " +
               "lib /nologo /OUT:`"$gkLib`" `"$gkObj\*.obj`""
}

$cl = "cl /nologo /MP4 /std:c++17 /W4 /EHsc /MT $opt /DWIN32_LEAN_AND_MEAN /DUNICODE /D_UNICODE /DGEKKONET_STATIC /DGEKKONET_NO_ASIO " +
      "/I`"$mh\include`" /I`"$gk\include`" /Fo`"$out\\`" /Fd`"$out\\`" /LD $($sources -join ' ') " +
      "/link /DEF:`"$root\src\proxy\winmm.def`" /OUT:`"$out\winmm.dll`" /PDB:`"$out\winmm.pdb`" /IMPLIB:`"$out\winmm.lib`" /DEBUG /INCREMENTAL:NO /MAP:`"$out\winmm.map`" " +
      "`"$out\minhook.lib`" `"$gkLib`" kernel32.lib user32.lib gdi32.lib opengl32.lib ws2_32.lib"

$env:PATH = "$(Split-Path $vswhere);$env:PATH"   # vcvarsall calls vswhere itself
$ErrorActionPreference = 'Continue'              # cl writes diagnostics to stderr
cmd /c "`"$vcvars`" x86 >nul 2>&1 && $mhBuild 2>&1 && $gkBuild 2>&1 && $cl 2>&1"
$code = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
if ($code -ne 0) { throw "Build failed ($code)" }
"Built $out\winmm.dll"

if ($Install) {
    Copy-Item "$out\winmm.dll" (Join-Path $root 'game\winmm.dll') -Force
    Copy-Item "$out\winmm.pdb" (Join-Path $root 'game\winmm.pdb') -Force
    "Installed to game\winmm.dll"
    if (Test-Path (Join-Path $root 'game2\game.exe')) {  # second copy for the two-copy netplay test
        Copy-Item "$out\winmm.dll" (Join-Path $root 'game2\winmm.dll') -Force
        Copy-Item "$out\winmm.pdb" (Join-Path $root 'game2\winmm.pdb') -Force
        "Installed to game2\winmm.dll"
    }
    $ini = Join-Path $root 'game\bsmod.ini'
    if (-not (Test-Path $ini)) { Copy-Item (Join-Path $root 'config\bsmod.ini') $ini; "Installed default game\bsmod.ini" }
}
