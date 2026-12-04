# Populate <Prefix>\sysroot\msvc with the MSVC CRT and Windows SDK using xwin.
# The CRT/SDK are licensed by Microsoft and are NOT redistributed with the
# toolchain: every user runs this script and accepts the license themselves.
#
# Usage:
#   pwsh -File setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense
#   pwsh -File setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -Arch x86_64,aarch64
param(
    [string]$Prefix = "D:\Toolchain",
    [string[]]$Arch = @("x86_64"),
    [string]$Xwin = "xwin",
    [switch]$AcceptLicense,
    [switch]$DebugLibs
)
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

if (-not $AcceptLicense) {
    Write-Error ("The MSVC CRT and Windows SDK are subject to the Microsoft license. " +
        "Read https://go.microsoft.com/fwlink/?LinkId=2086102 and rerun with -AcceptLicense.")
}
if (-not (Get-Command $Xwin -ErrorAction SilentlyContinue)) {
    Write-Error "xwin not found. Download it from https://github.com/Jake-Shadle/xwin/releases and pass -Xwin <path>."
}

$out = Join-Path $Prefix "sysroot\msvc"
$cache = Join-Path $Prefix "sysroot\.xwin-cache"
New-Item -ItemType Directory -Force -Path $out | Out-Null

$xargs = @("--accept-license", "--cache-dir", $cache, "--arch", ($Arch -join ","))
# clang /winsysroot expects MS arch names (x64, arm64); Windows needs no case-fix symlinks.
$splat = @("splat", "--use-winsysroot-style", "--preserve-ms-arch-notation", "--disable-symlinks", "--output", $out)
if ($DebugLibs) { $splat += "--include-debug-libs" }
& $Xwin @xargs @splat
if ($LASTEXITCODE -ne 0) { Write-Error "xwin failed with exit code $LASTEXITCODE" }

foreach ($p in @("VC\Tools\MSVC", "Windows Kits\10\Include", "Windows Kits\10\Lib")) {
    if (-not (Test-Path (Join-Path $out $p))) { Write-Error "Unexpected layout: missing $p" }
}
Write-Host "Sysroot ready: $out"
Write-Host "The download cache can be removed: $cache"
