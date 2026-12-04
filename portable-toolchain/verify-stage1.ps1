# Stage 1: driver + portable sysroot, with no Visual Studio environment.
# Builds and runs Win32 programs with clang and clang-cl, with and without
# ThinLTO, and a Vulkan program when <Prefix>\include\vulkan\vulkan.h and
# <Prefix>\lib\vulkan-1.lib exist.
#
# Usage: pwsh -File verify-stage1.ps1 -Prefix D:\Toolchain
param([string]$Prefix = "D:\Toolchain")
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

# Clean environment: no INCLUDE/LIB/VS variables, only the toolchain and Windows on PATH.
foreach ($v in @("INCLUDE", "LIB", "LIBPATH", "EXTERNAL_INCLUDE", "VCToolsInstallDir",
                 "VCINSTALLDIR", "WindowsSdkDir", "UniversalCRTSdkDir")) {
    Remove-Item -ErrorAction SilentlyContinue "Env:$v"
}
$env:PATH = (Join-Path $Prefix "bin") + ";" + (Join-Path $env:WINDIR "System32") + ";" + $env:WINDIR

$work = Join-Path ([System.IO.Path]::GetTempPath()) ("llvm-portable-s1-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
Push-Location $work
$failed = 0
function Step([string]$name, [scriptblock]$cmd) {
    Write-Host "== $name"
    & $cmd
    if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: $name"; $script:failed++ } else { Write-Host "PASS: $name" }
}

Set-Content -Encoding UTF8 hello.c @'
#include <windows.h>
#include <stdio.h>
int main(void) {
  OSVERSIONINFOW v = {sizeof v};
  printf("hello %lu\n", GetCurrentProcessId());
  return MessageBeep(0) ? 0 : 0;
}
'@
Set-Content -Encoding UTF8 hello.cpp @'
#include <iostream>
#include <string>
#include <vector>
int main() { std::vector<std::string> v{"hello", "c++"}; for (auto &s : v) std::cout << s << '\n'; }
'@

Step "clang C"          { clang hello.c -luser32 -o c.exe; if ($?) { .\c.exe } }
Step "clang C ThinLTO"  { clang -flto=thin -O2 hello.c -luser32 -o c_lto.exe; if ($?) { .\c_lto.exe } }
Step "clang++ C++ LTO"  { clang++ -flto -O2 hello.cpp -o cpp_lto.exe; if ($?) { .\cpp_lto.exe } }
Step "clang-cl C"       { clang-cl /nologo hello.c user32.lib /Fe:cl.exe; if ($?) { .\cl.exe } }
Step "clang-cl ThinLTO" { clang-cl /nologo -flto=thin /O2 /EHsc hello.cpp /Fe:cl_lto.exe; if ($?) { .\cl_lto.exe } }
Step "GNU link flags"   { clang hello.c "-Wl,--gc-sections" -luser32 -o gnu.exe; if ($?) { .\gnu.exe } }
Step "DLL + implib"     {
    Set-Content -Encoding UTF8 lib.c '__declspec(dllexport) int answer(void) { return 42; }'
    clang -shared lib.c -o answer.dll
    if ($? -and -not (Test-Path answer.lib)) { $global:LASTEXITCODE = 1 }
}

$vkHeader = Test-Path (Join-Path $Prefix "include\vulkan\vulkan.h")
$vkLib = Test-Path (Join-Path $Prefix "lib\vulkan-1.lib")
if ($vkHeader -and $vkLib) {
    Set-Content -Encoding UTF8 vk.c @'
#include <vulkan/vulkan.h>
#include <stdio.h>
int main(void) { uint32_t v = 0; vkEnumerateInstanceVersion(&v);
  printf("Vulkan %u.%u\n", VK_VERSION_MAJOR(v), VK_VERSION_MINOR(v)); return 0; }
'@
    Step "Vulkan (no -I/-L)" { clang -flto=thin vk.c -lvulkan-1 -o vk.exe; if ($?) { .\vk.exe } }
} else {
    if (-not $vkHeader) { Write-Host "SKIP: Vulkan headers not installed in $Prefix\include" }
    else { Write-Host "SKIP: vulkan-1.lib not installed in $Prefix\lib (headers found; copy the Vulkan loader import library there)" }
}

Pop-Location
Write-Host ""
if ($failed -eq 0) { Write-Host "Stage 1: all checks passed"; Remove-Item -Recurse -Force $work }
else { Write-Host "Stage 1: $failed check(s) failed; files kept in $work"; exit 1 }
