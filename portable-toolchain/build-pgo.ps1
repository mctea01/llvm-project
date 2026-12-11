# Optional PGO for the toolchain itself (clang, lld and the LLVM code they share).
# Produces a merged .profdata; the normal build then uses it through
# -DPORTABLE_PGO_PROFILE=<file> (written before -C build_llvm_full.cmake).
#
#  1. instrumented build of clang and lld (PORTABLE_PGO=IR, no LTO), installed
#     into <WorkDir>\ir-install with a junction to <Prefix>\sysroot so the
#     instrumented tools behave like the installed portable toolchain
#  2. training: small programs through clang, clang++, clang-cl (x64 link,
#     i686/arm64 compile), then part of LLVM built with clang-cl + lld-link
#     using the same LTO mode as the real build (default Full + fat LTO
#     objects), plus any -TrainingSource CMake projects
#  3. llvm-profdata merge -> <WorkDir>\ir.profdata
#  4. with -ContextSensitive: a second instrumented build (PORTABLE_PGO=CSIR,
#     using ir.profdata, keeping Full LTO; the instrumentation runs in the
#     lld-link LTO backend), training again, and a merge into cs.profdata
#
# Usage (from D:\source, same PATH as the normal build):
#   pwsh -File llvm-project\portable-toolchain\build-pgo.ps1 -Prefix D:\Toolchain
#   pwsh -File llvm-project\portable-toolchain\build-pgo.ps1 -Prefix D:\Toolchain -ContextSensitive
#   cmake -S llvm-project/llvm -B build -G Ninja -DPORTABLE_PGO_PROFILE=D:/source/build-pgo/ir.profdata -C llvm-project/portable-toolchain/build_llvm_full.cmake
#
# -Stage Train or -Stage Merge reuses an existing instrumented build (for
# example to add more training); -Stage Build stops after step 1.
param(
    [string]$Prefix = "D:\Toolchain",
    [string]$SourceDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path,
    [string]$WorkDir = (Join-Path (Get-Location).Path "build-pgo"),
    [string]$DepDir = "D:\source\LLVM",
    [ValidateSet("All", "Build", "Train", "Merge")]
    [string]$Stage = "All",
    [switch]$ContextSensitive,
    [string]$TrainingTargets = "llvm-tblgen;llvm-as;llvm-dis;LLVMAnalysis;LLVMX86CodeGen",
    [ValidateSet("Full", "Thin", "OFF")]
    [string]$TrainingLTO = "Full",
    [string[]]$TrainingSource = @(),
    [string]$InstrumentTargets = "",
    [int]$Jobs = 0
)
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

function Run([string]$exe, [string[]]$argv) {
    Write-Host ">> $exe $($argv -join ' ')"
    & $exe @argv
    if ($LASTEXITCODE -ne 0) { throw "Failed ($LASTEXITCODE): $exe" }
}
function CMakePath([string]$p) { return $p.Replace('\', '/') }

$sysroot = Join-Path $Prefix "sysroot"
if (-not (Test-Path (Join-Path $sysroot "msvc\VC\Tools\MSVC"))) {
    throw "No portable sysroot in $sysroot\msvc. Run setup-sysroot.ps1 first."
}
$sysroot = (Resolve-Path $sysroot).Path
$cache = Join-Path $SourceDir "portable-toolchain\build_llvm_full.cmake"
if (-not (Test-Path $cache)) { throw "Not found: $cache" }
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
$WorkDir = (Resolve-Path $WorkDir).Path
if (Test-Path (Join-Path $DepDir "bin")) { $env:PATH = (Join-Path $DepDir "bin") + ";" + $env:PATH }
# The instrumented tools write to the directory given at build time unless
# LLVM_PROFILE_FILE overrides it.
Remove-Item -ErrorAction SilentlyContinue Env:LLVM_PROFILE_FILE
$ninjaJobs = if ($Jobs -gt 0) { @("-j", "$Jobs") } else { @() }

# Instrumented build of clang + lld, installed next to a junction to the sysroot.
function Build-Instrumented([string]$kind, [string]$profile) {
    $build = Join-Path $WorkDir "$kind-build"
    $install = Join-Path $WorkDir "$kind-install"
    $argv = @("-S", (Join-Path $SourceDir "llvm"), "-B", $build, "-G", "Ninja",
              "-DCMAKE_INSTALL_PREFIX=$(CMakePath $install)",
              "-DPORTABLE_MSVC_SYSROOT=$(CMakePath (Join-Path $sysroot 'msvc'))",
              "-DPORTABLE_PGO=$($kind.ToUpper())")
    if ($profile) { $argv += "-DPORTABLE_PGO_PROFILE=$(CMakePath $profile)" }
    if ($InstrumentTargets) { $argv += "-DLLVM_TARGETS_TO_BUILD=$InstrumentTargets" }
    $argv += @("-C", $cache)
    Run cmake $argv
    Run ninja (@("-C", $build) + $ninjaJobs + @("install-clang", "install-clang-resource-headers",
                                               "install-lld", "install-llvm-profdata"))
    $link = Join-Path $install "sysroot"
    if (-not (Test-Path $link)) { New-Item -ItemType Junction -Path $link -Target $sysroot | Out-Null }
}

function Get-ProfileDir([string]$kind) {
    $sub = if ($kind -eq "csir") { "csprofiles" } else { "profiles" }
    return Join-Path $WorkDir "$kind-build\$sub"
}

function Train([string]$kind) {
    $install = Join-Path $WorkDir "$kind-install"
    $bin = Join-Path $install "bin"
    if (-not (Test-Path (Join-Path $bin "clang-cl.exe"))) { throw "Instrumented build missing: $bin" }
    # Drop profiles written while building (llvm-tblgen etc. are instrumented too).
    $prof = Get-ProfileDir $kind
    if (Test-Path $prof) { Remove-Item -Recurse -Force $prof }
    New-Item -ItemType Directory -Force -Path $prof | Out-Null

    $savedPath = $env:PATH
    $env:PATH = "$bin;$env:PATH"
    try {
        # Driver paths: GNU and cl modes, linking, other targets.
        $smoke = Join-Path $WorkDir "$kind-train\smoke"
        New-Item -ItemType Directory -Force -Path $smoke | Out-Null
        Push-Location $smoke
        try {
            Set-Content -Encoding UTF8 hello.c @'
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
  char buf[64];
  strncpy(buf, argc > 1 ? argv[1] : "hello", sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  printf("%s %zu\n", buf, strlen(buf));
  return 0;
}
'@
            Set-Content -Encoding UTF8 hello.cpp @'
#include <algorithm>
#include <iostream>
#include <map>
#include <string>
#include <vector>
int main() {
  std::map<std::string, std::vector<int>> m;
  for (int i = 0; i < 100; ++i) m[std::to_string(i % 7)].push_back(i);
  for (auto &[k, v] : m) {
    std::sort(v.rbegin(), v.rend());
    std::cout << k << ' ' << v.front() << '\n';
  }
}
'@
            Run (Join-Path $bin "clang.exe") @("-O2", "hello.c", "-o", "hello-c.exe")
            Run (Join-Path $bin "clang++.exe") @("-O2", "-std=c++20", "hello.cpp", "-o", "hello-cpp.exe")
            Run (Join-Path $bin "clang++.exe") @("-O0", "-g", "hello.cpp", "-o", "hello-g.exe")
            Run (Join-Path $bin "clang++.exe") @("-O2", "-flto", "-ffat-lto-objects", "hello.cpp", "-o", "hello-lto.exe")
            Run (Join-Path $bin "clang-cl.exe") @("/nologo", "/O2", "/EHsc", "/std:c++20", "hello.cpp", "/Fehello-cl.exe")
            Run (Join-Path $bin "clang-cl.exe") @("/nologo", "/Od", "/Zi", "/EHsc", "hello.cpp", "/Fehello-cl-g.exe")
            foreach ($t in @("i686-pc-windows-msvc", "aarch64-pc-windows-msvc")) {
                Run (Join-Path $bin "clang++.exe") @("--target=$t", "-O2", "-c", "hello.cpp", "-o", "hello-$t.o")
            }
            Run ".\hello-c.exe" @()
            Run ".\hello-cpp.exe" @()
        } finally { Pop-Location }

        # Part of LLVM, built the way the real build compiles and links.
        $cl = CMakePath (Join-Path $bin "clang-cl.exe")
        $lld = CMakePath (Join-Path $bin "lld-link.exe")
        $common = @("-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_C_COMPILER=$cl", "-DCMAKE_CXX_COMPILER=$cl", "-DCMAKE_LINKER=$lld",
                    "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL")
        $llvm = Join-Path $WorkDir "$kind-train\llvm"
        $argv = @("-S", (Join-Path $SourceDir "llvm"), "-B", $llvm) + $common + @(
                  "-DLLVM_TARGETS_TO_BUILD=X86", "-DLLVM_ENABLE_PROJECTS=",
                  "-DLLVM_ENABLE_ZLIB=OFF", "-DLLVM_ENABLE_ZSTD=OFF", "-DLLVM_ENABLE_LIBXML2=OFF",
                  "-DLLVM_INCLUDE_TESTS=OFF", "-DLLVM_INCLUDE_BENCHMARKS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF",
                  "-DLLVM_ENABLE_LTO=$TrainingLTO")
        if ($TrainingLTO -ne "OFF") { $argv += "-DLLVM_ENABLE_FATLTO=ON" }
        Run cmake $argv
        Run ninja (@("-C", $llvm) + $ninjaJobs + ($TrainingTargets -split ';' | Where-Object { $_ }))

        $i = 0
        foreach ($src in $TrainingSource) {
            $out = Join-Path $WorkDir "$kind-train\extra$i"
            Run cmake (@("-S", $src, "-B", $out) + $common)
            Run ninja (@("-C", $out) + $ninjaJobs)
            $i++
        }
    } finally { $env:PATH = $savedPath }
}

function Merge([string]$kind, [string]$output, [string[]]$extra) {
    $prof = Get-ProfileDir $kind
    if (-not (Get-ChildItem -Path $prof -Filter *.profraw -ErrorAction SilentlyContinue)) {
        throw "No .profraw files in $prof. Run the Train stage first."
    }
    $profdata = Join-Path $WorkDir "$kind-install\bin\llvm-profdata.exe"
    Run $profdata (@("merge", "-output=$output") + $extra + @($prof))
    Write-Host "Profile: $output"
}

$irProfile = Join-Path $WorkDir "ir.profdata"
$csProfile = Join-Path $WorkDir "cs.profdata"
if ($Stage -in "All", "Build") { Build-Instrumented "ir" "" }
if ($Stage -in "All", "Train") { Train "ir" }
if ($Stage -in "All", "Merge") { Merge "ir" $irProfile @() }
$final = $irProfile
if ($ContextSensitive) {
    if (-not (Test-Path $irProfile)) { throw "Missing $irProfile" }
    if ($Stage -in "All", "Build") { Build-Instrumented "csir" $irProfile }
    if ($Stage -in "All", "Train") { Train "csir" }
    if ($Stage -in "All", "Merge") { Merge "csir" $csProfile @($irProfile) }
    $final = $csProfile
}

if ($Stage -in "All", "Merge") {
    Write-Host ""
    Write-Host "Configure the real build with this profile (-D before -C):"
    Write-Host "  cmake -S $(CMakePath (Join-Path $SourceDir 'llvm')) -B build -G Ninja -DPORTABLE_PGO_PROFILE=$(CMakePath $final) -C $(CMakePath $cache)"
}
