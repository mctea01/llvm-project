# Populate <Prefix>\sysroot\msvc with the MSVC CRT and Windows SDK using xwin.
# The CRT/SDK are licensed by Microsoft and are NOT redistributed with the
# toolchain: every user runs this script and accepts the license themselves.
#
# Usage:
#   pwsh -File setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense
#   pwsh -File setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -Arch x64,arm64
#   pwsh -File setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -Arch all
#
# -Arch takes any mix of xwin names (x86_64, x86, aarch64, aarch), MSVC names
# (x64, x86, arm64, arm), target triple prefixes (i686, armv7) or "all", as a
# list or one comma separated string. The default is the host architecture.
# Running again with other architectures re-splats the union of them all.
param(
    [string]$Prefix = "D:\Toolchain",
    [string[]]$Arch = @(),
    [string]$Xwin = "xwin",
    [string]$Variant = "desktop",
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

# Normalize the requested architectures to xwin names.
$map = @{
    "x86_64" = "x86_64"; "x64" = "x86_64"; "amd64" = "x86_64"
    "x86" = "x86"; "i386" = "x86"; "i686" = "x86"; "win32" = "x86"
    "aarch64" = "aarch64"; "arm64" = "aarch64"
    "aarch" = "aarch"; "arm" = "aarch"; "armv7" = "aarch"; "thumbv7" = "aarch"
}
$all = @("x86_64", "x86", "aarch64", "aarch")
$requested = @($Arch | ForEach-Object { $_ -split "[,\s]+" } | Where-Object { $_ })
if ($requested.Count -eq 0) {
    $hostArch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLower()
    $requested = @($hostArch)
}
$archList = [System.Collections.Generic.List[string]]::new()
foreach ($a in $requested) {
    $key = $a.ToLower()
    if ($key -eq "all") { $all | ForEach-Object { if (-not $archList.Contains($_)) { $archList.Add($_) } }; continue }
    if (-not $map.ContainsKey($key)) {
        Write-Error "Unknown architecture '$a'. Use x86_64/x64, x86/i686, aarch64/arm64, aarch/arm or all."
    }
    if (-not $archList.Contains($map[$key])) { $archList.Add($map[$key]) }
}

# Keep architectures splatted earlier: xwin splat rewrites the output tree.
$stamp = Join-Path $out ".xwin-arch"
if (Test-Path $stamp) {
    foreach ($a in (Get-Content $stamp) -split ",") {
        if ($a -and -not $archList.Contains($a)) { $archList.Add($a) }
    }
}
Write-Host ("Architectures: " + ($archList -join ", "))

$xargs = @("--accept-license", "--cache-dir", $cache, "--arch", ($archList -join ","), "--variant", $Variant)
# clang /winsysroot expects MS arch names (x64, arm64); Windows needs no case-fix symlinks.
$splat = @("splat", "--use-winsysroot-style", "--preserve-ms-arch-notation", "--disable-symlinks", "--output", $out)
if ($DebugLibs) { $splat += "--include-debug-libs" }
& $Xwin @xargs @splat
if ($LASTEXITCODE -ne 0) { Write-Error "xwin failed with exit code $LASTEXITCODE" }

foreach ($p in @("VC\Tools\MSVC", "Windows Kits\10\Include", "Windows Kits\10\Lib")) {
    if (-not (Test-Path (Join-Path $out $p))) { Write-Error "Unexpected layout: missing $p" }
}
# Every architecture needs its CRT and SDK import libraries (MS arch names).
$msName = @{ "x86_64" = "x64"; "x86" = "x86"; "aarch64" = "arm64"; "aarch" = "arm" }
$crt = Get-ChildItem (Join-Path $out "VC\Tools\MSVC") -Directory | Select-Object -Last 1
$sdk = Get-ChildItem (Join-Path $out "Windows Kits\10\Lib") -Directory | Select-Object -Last 1
foreach ($a in $archList) {
    $m = $msName[$a]
    foreach ($p in @((Join-Path $crt.FullName "lib\$m"), (Join-Path $sdk.FullName "um\$m"), (Join-Path $sdk.FullName "ucrt\$m"))) {
        if (-not (Test-Path $p)) { Write-Error "Missing libraries for ${a}: $p" }
    }
}
Set-Content -Encoding UTF8 -NoNewline $stamp ($archList -join ",")
Write-Host "Sysroot ready: $out"
Write-Host "The download cache can be removed: $cache"
