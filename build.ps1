#Requires -Version 7.2
# Builds the PoqHD DirectDraw layer (ddraw.dll) with llvm-mingw. PowerShell 7.2 or later: the compilers'
# messages on stderr are output there, not errors that stop the build.
# -Dev: development build (ddraw-dev.dll: art dump, frame trace, census, hang watch), never released.
param([switch]$Dev)
$ErrorActionPreference = 'Stop'
$p   = Split-Path -Parent $MyInvocation.MyCommand.Path
# llvm-mingw (https://github.com/mstorsjo/llvm-mingw): on PATH, or unpacked into ..\toolchain
$cc = (Get-Command i686-w64-mingw32-gcc -ErrorAction SilentlyContinue).Source
if (-not $cc) {
    $bin = (Get-ChildItem "$p\..\toolchain\*\bin" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
    if (-not $bin) { throw 'llvm-mingw not found: put its bin folder on PATH or unpack it into ..\toolchain' }
    $cc = "$bin\i686-w64-mingw32-gcc.exe"
}
$cxx = Join-Path (Split-Path -Parent $cc) 'i686-w64-mingw32-clang++.exe'    # the parts in C++ (drawing, the renderer, DirectWrite)
if (-not (Test-Path $cxx)) { throw "$cxx not found: llvm-mingw (clang) is needed, not another mingw" }
$obj = if ($Dev) { "$p\obj-dev" } else { "$p\obj" }
$dll = if ($Dev) { "$p\ddraw-dev.dll" } else { "$p\ddraw.dll" }
New-Item -ItemType Directory -Force $obj | Out-Null

$win10 = '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00'    # Windows 10 and later, as Steam
$cflags = @("-I$p\inc", '-O2', '-Wall', '-std=gnu99', '-Wno-unknown-pragmas')
$cflags += $win10
if ($Dev) { $cflags += '-DPOQHD_DEV' }
$objs = @()
$fail = $false

# the shaders, compiled now: the DLL carries their bytecode (gpu_shaders.h)
$hlslc = "$obj\hlslc.exe"
$hlsl = "$p\src\draw\gpu.hlsl"
$shaders_h = "$obj\gpu_shaders.h"
$entries = 'vs_draw:vs_4_0', 'vs_rects:vs_4_0', 'vs_particle:vs_4_0', 'ps_solid:ps_4_0', 'ps_draw:ps_4_0', 'ps_draw_one:ps_4_0',
    'ps_dim:ps_4_0', 'ps_glyph:ps_4_0', 'ps_present:ps_4_0', 'ps_image:ps_4_0', 'ps_video:ps_4_0', 'ps_particle:ps_4_0'
if (-not (Test-Path $hlslc) -or (Get-Item $hlslc).LastWriteTime -lt (Get-Item "$p\tools\hlslc.c").LastWriteTime) {
    & $cc -O2 -Wall -o $hlslc "$p\tools\hlslc.c" 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw 'hlslc build failed' }
}
if (-not (Test-Path $shaders_h) -or (Get-Item $shaders_h).LastWriteTime -lt (Get-Item $hlsl).LastWriteTime -or
    (Get-Item $shaders_h).LastWriteTime -lt (Get-Item $hlslc).LastWriteTime) {
    & $hlslc $hlsl $shaders_h @entries 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw 'shader compile failed' }
}
$cflags += "-I$obj"

# OpenAL Soft (inc\AL: 1.25.2): PoqHD\soft_oal.dll, imported on the first call
$openal = "$obj\libsoft_oal.a"
if (-not (Test-Path $openal)) {
    & (Join-Path (Split-Path -Parent $cc) 'i686-w64-mingw32-dlltool.exe') -D soft_oal.dll -d "$p\inc\AL\OpenAL32.def" -l $openal
    if ($LASTEXITCODE -ne 0) { throw 'OpenAL import library failed' }
}
$cxxflags = @("-I$p\inc", '-O2', '-Wall', '-std=c++23', '-fno-exceptions', '-fno-rtti', '-Wno-unknown-pragmas')
$cxxflags += $win10
if ($Dev) { $cxxflags += '-DPOQHD_DEV' }
$cxxflags += "-I$obj"
foreach ($c in Get-ChildItem "$p\src" -Include *.c, *.cpp -Recurse) {
    $o = "$obj\$($c.BaseName).o"
    $objs += $o
    if (-not (Test-Path $o) -or (Get-Item $o).LastWriteTime -lt $c.LastWriteTime -or
        (Get-ChildItem "$p\inc", "$p\src" -Include *.h, *.hpp -Recurse | Where-Object { $_.LastWriteTime -gt (Get-Item $o).LastWriteTime }) -or (Get-Item $shaders_h).LastWriteTime -gt (Get-Item $o).LastWriteTime) {
        $out = if ($c.Extension -eq '.cpp') { & $cxx @cxxflags -c $c.FullName -o $o 2>&1 } else { & $cc @cflags -c $c.FullName -o $o 2>&1 }
        if ($LASTEXITCODE -ne 0) { $fail = $true; Remove-Item $o -ErrorAction SilentlyContinue }
        $out | Where-Object { "$_" -match 'error|warning' } | ForEach-Object { "$_" }
    }
}
if ($fail) { throw 'compile failed' }
$lflags = @()
if ($Dev) { $lflags += "-Wl,-Map=$p\ddraw-dev.map" }    # dev: where the ddraw+offsets in the log are
& $cxx '-Wl,--enable-stdcall-fixup' @lflags -s -static -shared -o $dll @objs "$p\exports.def" $openal '-Wl,--delayload=soft_oal.dll' -ldelayimp -lgdi32 -lwinmm -lole32 -luuid -ldwrite -ld3d11 -ldxgi -lsynchronization 2>&1
if ($LASTEXITCODE -ne 0) { throw 'link failed' }
Get-Item $dll | Select-Object Name, Length, LastWriteTime
