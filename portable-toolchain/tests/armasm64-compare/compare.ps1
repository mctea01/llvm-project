# Compare llvm-armasm64 with Microsoft armasm64 on the cases in .\cases.
# This runs compare.py with Python 3; see README.md for what it checks.
#
# Usage:
#   pwsh -File llvm-project\portable-toolchain\tests\armasm64-compare\compare.ps1
#   pwsh -File ...\compare.ps1 -Llvm D:\source\build-armasm\bin\llvm-armasm64.exe
#   pwsh -File ...\compare.ps1 -Ms "C:\...\bin\Hostx64\arm64\armasm64.exe" -Filter sdk
#
# Without -Llvm, .\build-armasm\bin\llvm-armasm64.exe is used, then PATH.
# Without -Ms, armasm64 is looked up in PATH and then with vswhere.
param(
    [string]$Llvm = "",
    [string]$Ms = "",
    [string]$Out = (Join-Path (Get-Location).Path "armasm64-compare-out"),
    [string]$SdkInclude = "",
    [string]$Cpp = "",
    [string]$Filter = ""
)
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8
$env:PYTHONUTF8 = "1"

if (-not $Llvm) {
    $local = Join-Path (Get-Location).Path "build-armasm\bin\llvm-armasm64.exe"
    if (Test-Path $local) { $Llvm = $local }
}
$python = Get-Command py -ErrorAction SilentlyContinue
$pyArgs = @()
if ($python) { $pyArgs = @("-3") } else { $python = Get-Command python -ErrorAction SilentlyContinue }
if (-not $python) { throw "Python 3 is needed; it is also needed to build LLVM." }

$argv = $pyArgs + @((Join-Path $PSScriptRoot "compare.py"), "--out", $Out)
if ($Llvm) { $argv += @("--llvm", $Llvm) }
if ($Ms) { $argv += @("--ms", $Ms) }
if ($SdkInclude) { $argv += @("--sdk-include", $SdkInclude) }
if ($Cpp) { $argv += @("--cpp", $Cpp) }
if ($Filter) { $argv += @("--filter", $Filter) }
& $python.Source @argv
exit $LASTEXITCODE
