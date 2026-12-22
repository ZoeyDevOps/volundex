#Requires -Version 5.1
<#
.SYNOPSIS
    Configure and build Volundex with CMake + Ninja.

.DESCRIPTION
    Locates cmake, ninja and a C++ compiler (on PATH first, then in the
    toolchain directory), configures build\ as a Release build, builds it,
    and prints the resulting executable with its size.

    VOLUNDEX_TOOLCHAIN can point at a directory laid out as:

        <root>\cmake-*\bin\cmake.exe
        <root>\ninja\ninja.exe
        <root>\llvm-mingw-*\bin\clang++.exe

.PARAMETER BuildDir
    Build directory, relative to the repository root. Default: build

.PARAMETER Config
    CMake build type. Default: Release

.PARAMETER Compiler
    auto (default) prefers clang++, then clang-cl, then cl.
    clang forces llvm-mingw/clang; clang-cl and msvc force those toolchains.

.PARAMETER Clean
    Delete the build directory before configuring.

.PARAMETER Target
    Build only this CMake target. Default: everything.

.EXAMPLE
    .\scripts\build.ps1

.EXAMPLE
    .\scripts\build.ps1 -Clean -Compiler msvc -Config RelWithDebInfo
#>
[CmdletBinding()]
param(
    [string]$BuildDir = 'build',

    [ValidateSet('Release', 'RelWithDebInfo', 'Debug')]
    [string]$Config = 'Release',

    [ValidateSet('auto', 'clang', 'msvc', 'clang-cl')]
    [string]$Compiler = 'auto',

    [switch]$Clean,

    [string]$Target = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
# The build tools: $env:VOLUNDEX_TOOLS, else the folder `tools` two levels above the project.
$ToolsRoot = if ($env:VOLUNDEX_TOOLS) { $env:VOLUNDEX_TOOLS } else { [IO.Path]::GetFullPath((Join-Path $RepoRoot '..\..\tools')) }
if (-not (Test-Path -LiteralPath (Join-Path $RepoRoot 'CMakeLists.txt'))) {
    throw "CMakeLists.txt not found in '$RepoRoot'. Run this script from a checkout of the repository."
}

# ---------------------------------------------------------------------------
# Toolchain discovery
# ---------------------------------------------------------------------------

$ToolchainRoots = @()
if ($env:VOLUNDEX_TOOLCHAIN) { $ToolchainRoots += $env:VOLUNDEX_TOOLCHAIN }
$ToolchainRoots += (Join-Path $ToolsRoot 're\toolchain')

function Find-Tool {
    <#
        Finds an executable by name on PATH, then by glob under each toolchain
        root. Returns the full path or $null.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [string[]]$FallbackGlobs = @()
    )

    $command = Get-Command -Name $Name -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($command) { return $command.Source }

    foreach ($root in $ToolchainRoots) {
        foreach ($glob in $FallbackGlobs) {
            $pattern = Join-Path $root $glob
            $hit = Get-ChildItem -Path $pattern -File -ErrorAction SilentlyContinue |
                Sort-Object -Property FullName -Descending |
                Select-Object -First 1
            if ($hit) { return $hit.FullName }
        }
    }

    return $null
}

$cmake = Find-Tool -Name 'cmake' -FallbackGlobs @('cmake-*\bin\cmake.exe')
$ninja = Find-Tool -Name 'ninja' -FallbackGlobs @('ninja\ninja.exe', 'ninja-*\ninja.exe')

$clang    = Find-Tool -Name 'clang++' -FallbackGlobs @('llvm-mingw-*\bin\clang++.exe')
$clangCl  = Find-Tool -Name 'clang-cl' -FallbackGlobs @('clang+llvm-*\bin\clang-cl.exe')
$msvc     = Find-Tool -Name 'cl' -FallbackGlobs @()

# A compiler found inside the toolchain needs its own bin directory on PATH so
# that the linker, archiver and resource compiler it drives are resolvable.
if ($clang -and -not (Get-Command -Name 'clang++' -CommandType Application -ErrorAction SilentlyContinue)) {
    $clangBin = Split-Path -Parent $clang
    if ($env:PATH -notlike "*$clangBin*") {
        $env:PATH = "$clangBin;$env:PATH"
        Write-Verbose "Prepended $clangBin to PATH"
    }
}

$missing = @()
if (-not $cmake) { $missing += 'cmake (3.25+; https://cmake.org/download/)' }
if (-not $ninja) { $missing += 'ninja (https://github.com/ninja-build/ninja/releases)' }

$resolvedCompiler = $null
switch ($Compiler) {
    'clang' {
        if (-not $clang) { $missing += 'clang++ (18+, llvm-mingw or LLVM)' } else { $resolvedCompiler = $clang }
    }
    'clang-cl' {
        if (-not $clangCl) { $missing += 'clang-cl (LLVM 18+)' } else { $resolvedCompiler = $clangCl }
    }
    'msvc' {
        if (-not $msvc) {
            $missing += 'cl.exe (open a Developer PowerShell for VS 2022, or use -Compiler clang)'
        }
        else {
            $resolvedCompiler = $msvc
        }
    }
    default {
        if ($clang) { $resolvedCompiler = $clang }
        elseif ($clangCl) { $resolvedCompiler = $clangCl }
        elseif ($msvc) { $resolvedCompiler = $msvc }
        else { $missing += 'a C++ compiler: clang++ 18+, clang-cl, or cl.exe' }
    }
}

if ($missing.Count -gt 0) {
    $list = ($missing | ForEach-Object { "  - $_" }) -join [Environment]::NewLine
    throw @"
Missing build tool(s):
$list

Fix one of these:
  1. Install the tool and add it to PATH.
  2. Set VOLUNDEX_TOOLCHAIN to a directory containing cmake-*\bin, ninja\ and llvm-mingw-*\bin.
  3. For MSVC, start a Developer PowerShell for VS 2022 so cl.exe is on PATH.
"@
}

# ---------------------------------------------------------------------------
# Configure
# ---------------------------------------------------------------------------

$buildPath = Join-Path $RepoRoot $BuildDir

if ($Clean -and (Test-Path -LiteralPath $buildPath)) {
    Write-Host "Removing $buildPath"
    Remove-Item -LiteralPath $buildPath -Recurse -Force
}

Write-Host "cmake:    $cmake"
Write-Host "ninja:    $ninja"
Write-Host "compiler: $resolvedCompiler"
Write-Host "config:   $Config (-G Ninja)"
Write-Host ''

$configureArgs = @(
    '-S', $RepoRoot,
    '-B', $buildPath,
    '-G', 'Ninja',
    "-DCMAKE_BUILD_TYPE=$Config",
    "-DCMAKE_C_COMPILER=$resolvedCompiler",
    "-DCMAKE_CXX_COMPILER=$resolvedCompiler",
    "-DCMAKE_MAKE_PROGRAM=$ninja"
)

& $cmake @configureArgs
if ($LASTEXITCODE -ne 0) {
    throw "CMake configure failed with exit code $LASTEXITCODE."
}

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------

$buildArgs = @('--build', $buildPath)
if ($Target) { $buildArgs += @('--target', $Target) }

& $cmake @buildArgs
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE."
}

# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------

$exe = Join-Path $buildPath 'volundex.exe'
if (-not (Test-Path -LiteralPath $exe)) {
    $found = Get-ChildItem -Path $buildPath -Filter 'volundex.exe' -File -Recurse -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($found) {
        $exe = $found.FullName
    }
    else {
        throw "Build reported success but volundex.exe was not found under '$buildPath'. Check the CMake target name with -Target."
    }
}

$size = (Get-Item -LiteralPath $exe).Length
$sizeMb = [math]::Round($size / 1MB, 2)

Write-Host ''
Write-Host 'Build complete.'
Write-Host "  exe:  $exe"
Write-Host ("  size: {0} MB ({1:N0} bytes)" -f $sizeMb, $size)
Write-Host ''
Write-Host 'Next:'
Write-Host '  .\scripts\run.ps1 --help'
Write-Host '  .\build\volundex.exe selftest'
