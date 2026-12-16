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
$cxxflags = @("-I$p\inc", '-O2', '-Wall', '-std=c++17', '-fno-exceptions', '-fno-rtti', '-Wno-unknown-pragmas')
if ($Dev) { $cxxflags += '-DPOQHD_DEV' }
foreach ($c in Get-ChildItem "$p\src" -Include *.c, *.cpp -Recurse) {
    $o = "$obj\$($c.BaseName).o"
    $objs += $o
    if (-not (Test-Path $o) -or (Get-Item $o).LastWriteTime -lt $c.LastWriteTime -or
        (Get-ChildItem "$p\inc" | Where-Object { $_.LastWriteTime -gt (Get-Item $o).LastWriteTime })) {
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
