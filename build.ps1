# Builds the PoqHD DirectDraw layer (ddraw.dll) with llvm-mingw.
# -Dev: development build (ddraw-dev.dll: art dump, sampling profiler), never released.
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
$cxx = Join-Path (Split-Path -Parent $cc) 'i686-w64-mingw32-clang++.exe'    # the parts in C++ (DirectWrite)
$obj = if ($Dev) { "$p\obj-dev" } else { "$p\obj" }
$dll = if ($Dev) { "$p\ddraw-dev.dll" } else { "$p\ddraw.dll" }
New-Item -ItemType Directory -Force $obj | Out-Null

$cflags = @("-I$p\inc", '-O2', '-Wall', '-std=gnu99', '-Wno-unused-variable', '-Wno-unused-but-set-variable', '-Wno-unknown-pragmas',
    '-Wno-int-to-pointer-cast', '-Wno-pointer-to-int-cast', '-Wno-incompatible-pointer-types', '-Wno-incompatible-function-pointer-types')
if ($Dev) { $cflags += '-DPOQHD_DEV' }
$objs = @()
$fail = $false

# the shaders, compiled now: the DLL carries their bytecode (obj\shaders.h)
$hlslc = "$obj\hlslc.exe"
$hlsl = "$p\src\shaders.hlsl"
$shaders_h = "$obj\shaders.h"
$entries = 'vs_main:vs_4_0', 'vs_particle:vs_4_0', 'vs_rec:vs_4_0',
    'ps_copy:ps_4_0', 'ps_world:ps_4_0', 'ps_ambient:ps_4_0', 'ps_light:ps_4_0', 'ps_solid:ps_4_0', 'ps_particle:ps_4_0',
    'ps_hdart:ps_4_1', 'ps_rec:ps_4_1', 'ps_layer:ps_4_1', 'ps_batch:ps_4_1', 'ps_cover:ps_4_1'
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
$cxxflags = @("-I$p\inc", '-O2', '-Wall', '-std=c++20', '-fno-exceptions', '-fno-rtti', '-Wno-unknown-pragmas')
if ($Dev) { $cxxflags += '-DPOQHD_DEV' }
$cxxflags += "-I$obj"
foreach ($c in Get-ChildItem "$p\src" -Include *.c, *.cpp -Recurse) {
    $o = "$obj\$($c.BaseName).o"
    $objs += $o
    if (-not (Test-Path $o) -or (Get-Item $o).LastWriteTime -lt $c.LastWriteTime -or
        (Get-ChildItem "$p\inc", $shaders_h | Where-Object { $_.LastWriteTime -gt (Get-Item $o).LastWriteTime })) {
        $out = if ($c.Extension -eq '.cpp') { & $cxx @cxxflags -c $c.FullName -o $o 2>&1 } else { & $cc @cflags -c $c.FullName -o $o 2>&1 }
        if ($LASTEXITCODE -ne 0) { $fail = $true; Remove-Item $o -ErrorAction SilentlyContinue }
        $out | Where-Object { "$_" -match 'error|warning' } | ForEach-Object { "$_" }
    }
}
if ($fail) { throw 'compile failed' }
$lflags = @()
if ($Dev) { $lflags += "-Wl,-Map=$p\ddraw-dev.map" }    # dev: where the ddraw+offsets in the log are
& $cxx '-Wl,--enable-stdcall-fixup' @lflags -s -static -shared -o $dll @objs "$p\exports.def" -lgdi32 -lwinmm -lole32 -luuid -ldwrite 2>&1
if ($LASTEXITCODE -ne 0) { throw 'link failed' }
Get-Item $dll | Select-Object Name, Length, LastWriteTime
