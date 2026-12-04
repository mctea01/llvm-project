# Finish a portable install:
#  1. copy the MSVC runtime DLLs the toolchain itself needs (/MD build) into bin
#  2. replace identical copies of executables (clang++, clang-cl, as, windres,
#     lld-link, ...) with hardlinks to save space
#
# Usage: pwsh -File post-install.ps1 -Prefix D:\Toolchain
param([string]$Prefix = "D:\Toolchain")
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

$bin = Join-Path $Prefix "bin"
if (-not (Test-Path $bin)) { Write-Error "Not found: $bin" }

# 1. Runtime DLLs (redistributable under the Visual C++ Redistributable terms).
$sys = Join-Path $env:WINDIR "System32"
foreach ($dll in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll",
                   "msvcp140_1.dll", "msvcp140_2.dll", "concrt140.dll")) {
    $src = Join-Path $sys $dll
    if (Test-Path $src) { Copy-Item -Force $src $bin }
    else { Write-Warning "Missing $src (install the VC++ Redistributable or copy it manually)" }
}

# 2. Hardlink identical executables.
$groups = Get-ChildItem -Path $bin -Filter *.exe | Group-Object Length | Where-Object Count -gt 1
$saved = 0
foreach ($g in $groups) {
    $byHash = $g.Group | Group-Object { (Get-FileHash $_.FullName -Algorithm SHA256).Hash }
    foreach ($h in $byHash | Where-Object Count -gt 1) {
        $first = $h.Group[0]
        foreach ($f in $h.Group | Select-Object -Skip 1) {
            Remove-Item -Force $f.FullName
            New-Item -ItemType HardLink -Path $f.FullName -Target $first.FullName | Out-Null
            $saved += $f.Length
        }
    }
}
Write-Host ("Hardlinked duplicates, saved {0:N0} MB" -f ($saved / 1MB))
