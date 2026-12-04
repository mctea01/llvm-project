# Runtimes: builtins and runtimes of every MSVC and GPU target built by
# runtimes_targets.cmake. MSVC targets are built (and run when the CPU can run
# them); GPU targets are compiled to device code, which needs no GPU or CUDA.
#
# Usage: pwsh -File verify-runtimes.ps1 -Prefix D:\Toolchain
param([string]$Prefix = "D:\Toolchain")
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

foreach ($v in @("INCLUDE", "LIB", "LIBPATH", "EXTERNAL_INCLUDE", "VCToolsInstallDir",
                 "VCINSTALLDIR", "WindowsSdkDir", "UniversalCRTSdkDir")) {
    Remove-Item -ErrorAction SilentlyContinue "Env:$v"
}
$env:PATH = (Join-Path $Prefix "bin") + ";" + (Join-Path $env:WINDIR "System32") + ";" + $env:WINDIR

$resDir = (& clang -print-resource-dir).Trim()
$work = Join-Path ([System.IO.Path]::GetTempPath()) ("llvm-portable-rt-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
Push-Location $work
$failed = 0
function Step([string]$name, [scriptblock]$cmd) {
    Write-Host "== $name"
    $global:LASTEXITCODE = 0
    & $cmd
    if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: $name"; $script:failed++ } else { Write-Host "PASS: $name" }
}
function Need([string]$path) {
    if (-not (Test-Path $path)) { Write-Host "  missing: $path"; $global:LASTEXITCODE = 1 }
}
# Run a program only when this machine can execute that architecture
# (x64 Windows runs x86; ARM64 Windows runs x86, x64 and arm64).
$hostArch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()
function CanRun([string]$triple) {
    if ($triple -match "^(x86_64|i686)") { return $true }
    return ($hostArch -eq "Arm64")
}

Set-Content -Encoding UTF8 hello.c @'
#include <stdio.h>
int main(void) { long long a = 1234567890123LL, b = 3; printf("%lld\n", a / b); return 0; }
'@
Set-Content -Encoding UTF8 omp.c @'
#include <omp.h>
#include <stdio.h>
int main(void) {
  int n = 0;
#pragma omp parallel reduction(+ : n)
  n += 1;
  printf("threads %d\n", n);
  return n > 0 ? 0 : 1;
}
'@
Set-Content -Encoding UTF8 cxx.cpp @'
#include <string>
#include <vector>
#include <cstdio>
int main() { std::vector<std::string> v{"libc++", "ok"}; std::printf("%s %s\n", v[0].c_str(), v[1].c_str()); }
'@
Set-Content -Encoding UTF8 asan.c @'
#include <stdlib.h>
int main(void) { char *p = malloc(4); p[0] = 1; int r = p[0] - 1; free(p); return r; }
'@

# ---------------------------------------------------------------- MSVC
$msvc = @("x86_64-pc-windows-msvc", "i686-pc-windows-msvc", "aarch64-pc-windows-msvc", "arm64ec-pc-windows-msvc")
foreach ($t in $msvc) {
    $rt = Join-Path $resDir "lib\$t"
    if (-not (Test-Path $rt)) { Write-Host "SKIP: $t (no $rt)"; continue }
    $run = CanRun $t
    $tag = $t.Split("-")[0]

    Step "$t builtins" {
        Need (Join-Path $rt "clang_rt.builtins.lib")
        if ($LASTEXITCODE -eq 0 -and $t -match "^arm64ec") {
            # No ARM64EC CRT in the xwin sysroot: compile only.
            clang --target=$t -O2 -c hello.c -o "b_$tag.obj"
        } elseif ($LASTEXITCODE -eq 0) {
            clang --target=$t -rtlib=compiler-rt -O2 hello.c -o "b_$tag.exe"
            if ($? -and $run) { & ".\b_$tag.exe" }
        }
    }
    if ($t -match "^arm64ec") { continue }

    $libdir = Join-Path $Prefix "lib\$t"
    Step "$t OpenMP" {
        Need (Join-Path $libdir "libomp.lib")
        if ($LASTEXITCODE -eq 0) {
            clang --target=$t -fopenmp -O2 omp.c -o "omp_$tag.exe"
            if ($? -and $run) {
                $dllDir = if ($t -match "^x86_64") { Join-Path $Prefix "bin" } else { Join-Path $Prefix "bin\$t" }
                $old = $env:PATH; $env:PATH = "$dllDir;$old"
                & ".\omp_$tag.exe"; $code = $LASTEXITCODE
                $env:PATH = $old; $global:LASTEXITCODE = $code
            }
        }
    }
    Step "$t libc++" {
        $cfg = Join-Path $Prefix "include\$t\c++\v1"
        Need $cfg
        Need (Join-Path $libdir "c++.lib")
        if ($LASTEXITCODE -eq 0) {
            # Link the import library c++.lib and put c++.dll next to the program.
            clang++ --target=$t -nostdinc++ -isystem $cfg -isystem (Join-Path $Prefix "include\c++\v1") `
                -O2 cxx.cpp -L $libdir -lc++ -o "cxx_$tag.exe"
            if ($? -and $run) {
                $dllDir = if ($t -match "^x86_64") { Join-Path $Prefix "bin" } else { Join-Path $Prefix "bin\$t" }
                Copy-Item (Join-Path $dllDir "c++.dll") . -Force
                & ".\cxx_$tag.exe"
            }
        }
    }
    if ($t -match "^(x86_64|i686)") {
        Step "$t AddressSanitizer" {
            clang --target=$t -fsanitize=address -O1 asan.c -o "asan_$tag.exe"
            if ($? -and $run) {
                Copy-Item (Join-Path $rt "clang_rt.asan_dynamic.dll") . -Force
                & ".\asan_$tag.exe"
            }
        }
    }
}

# ---------------------------------------------------------------- GPU
Set-Content -Encoding UTF8 gpu.c @'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  char *buf = malloc(32);
  strcpy(buf, "gpu libc");
  printf("%s %d\n", buf, argc);
  free(buf);
  return 0;
}
'@
Set-Content -Encoding UTF8 gpu.cpp @'
#include <array>
#include <algorithm>
extern "C" int sum(void) { std::array<int, 4> a{4, 3, 2, 1}; std::sort(a.begin(), a.end()); return a[0] + a[3]; }
'@
$gpu = @(
    @{ T = "amdgcn-amd-amdhsa"; Cpu = "-mcpu=gfx90a" },
    @{ T = "nvptx64-nvidia-cuda"; Cpu = "-march=sm_70" }
)
foreach ($g in $gpu) {
    $t = $g.T
    $rt = Join-Path $resDir "lib\$t"
    $libdir = Join-Path $Prefix "lib\$t"
    if (-not (Test-Path $rt) -and -not (Test-Path $libdir)) { Write-Host "SKIP: $t (not built)"; continue }
    $tag = $t.Split("-")[0]
    Step "$t libraries" {
        foreach ($f in @("libclang_rt.builtins.a", "libclang_rt.profile.a", "libclc.bc")) { Need (Join-Path $rt $f) }
        foreach ($f in @("libc.a", "libm.a", "libc++.a", "libc++abi.a", "libompdevice.a", "crt1.o")) { Need (Join-Path $libdir $f) }
    }
    # Device code compiled to LLVM bitcode against the GPU libc headers.
    Step "$t libc (compile)" {
        clang --target=$t $g.Cpu -flto -c gpu.c -o "gpu_$tag.o"
    }
    Step "$t libc++ (compile)" {
        clang++ --target=$t $g.Cpu -flto -fno-exceptions -fno-rtti -nostdinc++ `
            -isystem (Join-Path $Prefix "include\$t\c++\v1") -isystem (Join-Path $Prefix "include\c++\v1") `
            -c gpu.cpp -o "gpucxx_$tag.o"
    }
    if ($t -match "^amdgcn") {
        # AMDGPU links with ld.lld alone, so a full GPU executable can be produced.
        Step "$t libc (link)" {
            clang --target=$t $g.Cpu -flto gpu.c (Join-Path $libdir "crt1.o") -lc -o gpu_amdgcn.out
        }
    }
}

Pop-Location
Write-Host ""
if ($failed -eq 0) { Write-Host "Runtimes: all checks passed"; Remove-Item -Recurse -Force $work }
else { Write-Host "Runtimes: $failed check(s) failed; files kept in $work"; exit 1 }
