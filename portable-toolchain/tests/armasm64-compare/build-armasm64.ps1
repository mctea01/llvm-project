# Build llvm-armasm64 and the few tools its tests need, without the full
# portable toolchain build. Only the AArch64 target is configured, so the
# first build takes a few minutes and later ones only rebuild what changed.
#
# Usage (from any directory; the build goes to .\build-armasm by default):
#   pwsh -File llvm-project\portable-toolchain\tests\armasm64-compare\build-armasm64.ps1
#   pwsh -File ...\build-armasm64.ps1 -Test          # also build and run the lit tests
#   pwsh -File ...\build-armasm64.ps1 -Compiler D:\Toolchain\bin\clang-cl.exe
#
# The compiler is clang-cl or cl from PATH unless -Compiler names one. When
# the MSVC environment is missing or is not the x64 one, vcvars64.bat from
# the newest Visual Studio that vswhere finds is loaded. After a failed
# configure, delete the build directory or pass -Reconfigure.
param(
    [string]$SourceDir = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path,
    [string]$BuildDir = (Join-Path (Get-Location).Path "build-armasm"),
    [string]$Compiler = "",
    [switch]$Test,
    [switch]$Reconfigure,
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
function Find([string]$name) {
    $c = Get-Command $name -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    return ""
}

foreach ($t in "cmake", "ninja") {
    if (-not (Find $t)) { throw "$t is not in PATH." }
}

# The tools are built for the x64 host, so the MSVC environment must be the
# x64 one. A shell opened for ARM64 (or one that ran vcvarsarm64.bat) sets
# LIB to the ARM64 libraries, and linking then fails with "machine type
# arm64 conflicts with x64". In that case, or when no environment is set,
# load vcvars64.bat from a clean INCLUDE, LIB and LIBPATH.
function Test-X64Env {
    if (-not $env:INCLUDE -or -not $env:LIB) { return $false }
    if ($env:VSCMD_ARG_TGT_ARCH -and $env:VSCMD_ARG_TGT_ARCH -ne "x64") { return $false }
    foreach ($d in $env:LIB.Split(";")) {
        if ($d -match '\\(arm64|arm64ec|arm|x86)\\?$') { return $false }
    }
    return $true
}
if (-not (Test-X64Env)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = ""
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * -property installationPath
    }
    $vcvars = if ($vs) { Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat" } else { "" }
    if ($vcvars -and (Test-Path $vcvars)) {
        Write-Host ">> loading $vcvars (LIB was: $env:LIB)"
        $clear = "set INCLUDE=& set LIB=& set LIBPATH=& set VSCMD_ARG_TGT_ARCH=& set VSCMD_ARG_HOST_ARCH=& set VSCMD_VER="
        cmd /s /c "$clear& call `"$vcvars`" >nul && set" | ForEach-Object {
            if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2] }
        }
        if (-not (Test-X64Env)) { throw "vcvars64.bat did not set up an x64 environment (LIB=$env:LIB)." }
    } elseif ($env:INCLUDE) {
        throw "The MSVC environment is not the x64 one (LIB=$env:LIB) and no Visual Studio was found. Open an x64 Native Tools prompt."
    } else {
        Write-Warning "INCLUDE is not set and no Visual Studio was found; the compiler must find the Windows headers by itself."
    }
}

if (-not $Compiler) {
    $Compiler = Find "clang-cl"
    if (-not $Compiler) { $Compiler = Find "cl" }
}
if (-not $Compiler) {
    throw "No compiler found. Open a Developer PowerShell for VS, add clang-cl to PATH, or pass -Compiler."
}
$SourceDir = (Resolve-Path $SourceDir).Path
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
$BuildDir = (Resolve-Path $BuildDir).Path

if ($Reconfigure -or -not (Test-Path (Join-Path $BuildDir "build.ninja"))) {
    # Start from a clean cache, so a failed compiler check is not reused.
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue (Join-Path $BuildDir "CMakeCache.txt"), (Join-Path $BuildDir "CMakeFiles")
    $argv = @("-S", (Join-Path $SourceDir "llvm"), "-B", $BuildDir, "-G", "Ninja",
              "-DCMAKE_BUILD_TYPE=Release",
              "-DLLVM_ENABLE_ASSERTIONS=ON",
              "-DLLVM_TARGETS_TO_BUILD=AArch64",
              "-DLLVM_ENABLE_PROJECTS=",
              "-DLLVM_INCLUDE_BENCHMARKS=OFF",
              "-DLLVM_INCLUDE_EXAMPLES=OFF",
              "-DLLVM_ENABLE_ZLIB=OFF",
              "-DLLVM_ENABLE_ZSTD=OFF",
              "-DLLVM_ENABLE_LIBXML2=OFF",
              "-DCMAKE_C_COMPILER=$(CMakePath $Compiler)",
              "-DCMAKE_CXX_COMPILER=$(CMakePath $Compiler)")
    # A clang-cl without Visual Studio needs the LLVM linker and tools.
    if ((Split-Path -Leaf $Compiler) -like "clang-cl*") {
        $lld = Find "lld-link"
        if ($lld) { $argv += "-DCMAKE_LINKER=$(CMakePath $lld)" }
        if (-not (Find "rc")) {
            $rc = Find "llvm-rc"
            if ($rc) { $argv += "-DCMAKE_RC_COMPILER=$(CMakePath $rc)" }
        }
        if (-not (Find "mt")) {
            $mt = Find "llvm-mt"
            if ($mt) { $argv += "-DCMAKE_MT=$(CMakePath $mt)" }
        }
    }
    Run cmake $argv
}

$targets = @("llvm-armasm64", "llvm-readobj", "llvm-objdump")
if ($Test) {
    # lit itself runs llvm-config to read the build mode.
    $targets += @("llvm-config", "FileCheck", "not", "count", "yaml2obj",
                  "llvm-objcopy", "llvm-dwarfdump", "llvm-pdbutil",
                  "llvm-msvc-shim")
}
$ninjaJobs = if ($Jobs -gt 0) { @("-j", "$Jobs") } else { @() }
Run ninja (@("-C", $BuildDir) + $ninjaJobs + $targets)

if ($Test) {
    $python = Find "py"
    $pyArgs = @()
    if ($python) { $pyArgs = @("-3") } else { $python = Find "python" }
    if (-not $python) { throw "Python 3 is needed to run the tests." }
    $t = Join-Path $SourceDir "llvm\test\tools"
    Run $python ($pyArgs + @((Join-Path $BuildDir "bin\llvm-lit.py"), "-sv",
                             (Join-Path $t "llvm-armasm64"),
                             (Join-Path $t "llvm-msvc-shim"),
                             (Join-Path $t "llvm-readobj\COFF\codeview-arm64ec-registers.test"),
                             (Join-Path $t "llvm-pdbutil\register-records-arm64ec.test")))
}
Write-Host ""
Write-Host "llvm-armasm64: $(Join-Path $BuildDir 'bin\llvm-armasm64.exe')"
