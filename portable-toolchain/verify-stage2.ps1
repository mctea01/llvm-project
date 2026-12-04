# Stage 2: GNU style pipeline (as / windres / ld.lld --msvc-coff) producing
# plain MSVC PE/COFF binaries.
#
# Usage:
#   pwsh -File verify-stage2.ps1 -Prefix D:\Toolchain
#   pwsh -File verify-stage2.ps1 -Prefix D:\Toolchain -ZlibNgSrc D:\src\zlib-ng
#     (the zlib-ng part needs a POSIX sh, e.g. busybox-w32, on PATH)
param([string]$Prefix = "D:\Toolchain", [string]$ZlibNgSrc = "")
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

foreach ($v in @("INCLUDE", "LIB", "LIBPATH", "VCToolsInstallDir", "VCINSTALLDIR")) {
    Remove-Item -ErrorAction SilentlyContinue "Env:$v"
}
$sh = Get-Command sh -ErrorAction SilentlyContinue
$env:PATH = (Join-Path $Prefix "bin") + ";" + (Join-Path $env:WINDIR "System32") + ";" + $env:WINDIR
if ($sh) { $env:PATH += ";" + (Split-Path $sh.Source) }

$work = Join-Path ([System.IO.Path]::GetTempPath()) ("llvm-portable-s2-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
Push-Location $work
$failed = 0
function Step([string]$name, [scriptblock]$cmd) {
    Write-Host "== $name"
    & $cmd
    if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: $name"; $script:failed++ } else { Write-Host "PASS: $name" }
}
function Expect([bool]$cond, [string]$msg) {
    if (-not $cond) { Write-Host "  expected: $msg"; $global:LASTEXITCODE = 1 }
}

# GAS source written for x86-64 Linux.
Set-Content -Encoding UTF8 add.S @'
        .text
        .globl  asm_add
        .type   asm_add, @function
asm_add:
        leal    (%rcx,%rdx), %eax
        ret
        .size   asm_add, .-asm_add
        .section .rodata
        .asciz  "gas on coff"
        .section .note.GNU-stack,"",@progbits
'@
Set-Content -Encoding UTF8 main.c @'
#include <stdio.h>
int asm_add(int, int);
int main(void) { printf("%d\n", asm_add(40, 2)); return asm_add(40, 2) == 42 ? 0 : 1; }
'@
Set-Content -Encoding UTF8 app.rc @'
#include <winver.h>
1 VERSIONINFO
FILEVERSION 1,0,0,0
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "FileDescription", "llvm-portable stage2"
    END
  END
END
'@

Step "as (GAS -> COFF)" {
    as --64 -o add.obj add.S
    if ($?) { $o = llvm-readobj --file-headers add.obj | Out-String; Expect ($o -match "COFF-x86-64") "COFF-x86-64 object" }
}
Step "windres (GNU flags)" {
    windres -O coff -i app.rc -o app_res.obj
    if ($?) { Expect (Test-Path app_res.obj) "app_res.obj" }
}
Step "llvm-rc auto windres mode" {
    llvm-rc -O coff -i app.rc -o app_res2.obj
    if ($?) { Expect (Test-Path app_res2.obj) "app_res2.obj" }
}
Step "clang compile" { clang -c main.c -o main.obj }
Step "ld.lld --msvc-coff direct" {
    $k = (Get-ChildItem -Recurse (Join-Path $Prefix "sysroot\msvc") -Filter kernel32.lib | Where-Object FullName -match "x64" | Select-Object -First 1).DirectoryName
    $u = (Get-ChildItem -Recurse (Join-Path $Prefix "sysroot\msvc") -Filter ucrt.lib | Where-Object FullName -match "x64" | Select-Object -First 1).DirectoryName
    $c = (Get-ChildItem -Recurse (Join-Path $Prefix "sysroot\msvc\VC") -Filter libcmt.lib | Where-Object FullName -match "x64" | Select-Object -First 1).DirectoryName
    ld.lld -m i386pep --msvc-coff -o direct.exe main.obj add.obj app_res.obj "-L$k" "-L$u" "-L$c" -llibcmt -loldnames -lkernel32 --gc-sections
    if ($?) { .\direct.exe }
}
Step "clang driver -> ld.lld --msvc-coff" {
    $cmd = clang -### main.obj add.obj app_res.obj "-Wl,--gc-sections" -o drv.exe 2>&1 | Out-String
    Expect ($cmd -match "--msvc-coff") "driver selects ld.lld --msvc-coff"
    clang main.obj add.obj app_res.obj "-Wl,--gc-sections" -o drv.exe
    if ($?) { .\drv.exe }
}
Step "no MinGW artifacts" {
    $o = llvm-readobj --coff-imports --sections drv.exe | Out-String
    Expect ($o -notmatch "\.refptr") "no .refptr (MinGW pseudo relocations)"
    Expect ($o -notmatch "msvcrt\.dll|libgcc|libwinpthread") "no MinGW runtime imports"
    Expect ($o -match "VCRUNTIME|api-ms-win-crt|KERNEL32") "MSVC CRT / Win32 imports"
}

if ($ZlibNgSrc) {
    if (-not $sh) { Write-Host "SKIP: zlib-ng needs sh on PATH" }
    else {
        Step "zlib-ng configure/make (GNU style)" {
            $b = Join-Path $work "zlib-ng"
            Copy-Item -Recurse $ZlibNgSrc $b
            Push-Location $b
            $env:CC = "clang"; $env:AS = "as"; $env:RC = "windres"; $env:AR = "llvm-ar"
            $env:LD = "ld.lld -m i386pep --msvc-coff"
            sh ./configure --host=x86_64-pc-windows-msvc --static
            if ($?) { make }
            if ($?) { $o = llvm-readobj --file-headers (Get-ChildItem *.lib, *.a | Select-Object -First 1).FullName | Out-String
                      Expect ($o -match "COFF-x86-64") "COFF-x86-64 archive members" }
            Pop-Location
        }
    }
}

Pop-Location
Write-Host ""
if ($failed -eq 0) { Write-Host "Stage 2: all checks passed"; Remove-Item -Recurse -Force $work }
else { Write-Host "Stage 2: $failed check(s) failed; files kept in $work"; exit 1 }
