# Finish a portable install:
#  1. merge the prebuilt dependencies (D:\source\LLVM: zlib, zstd, libxml2,
#     icu, python 3.14, lua, ...) into the toolchain: DLLs and tools into bin,
#     headers into include, import/static libraries, the Python standard
#     library and CMake/pkg-config files into lib, data into share. Files the
#     LLVM install already provides are never overwritten.
#  2. copy the MSVC runtime DLLs the toolchain itself needs (/MD build) into bin
#  3. install the MSVC tool names (cl, link, lib, ml, ml64, rc, cvtres, mt,
#     undname, nmake, dumpbin, editbin, armasm64) as hardlinks to
#     llvm-msvc-shim, which runs the real Microsoft tool inside a Visual Studio
#     developer environment and the LLVM tool otherwise
#     (LLVM_MSVC_TOOLS=auto|llvm|msvc)
#     nasm, yasm and ndisasm become hardlinks to llvm-nasm and llvm-ndisasm
#  4. replace identical copies of executables (clang++, clang-cl, as, windres,
#     lld-link, ...) with hardlinks to save space
#
# Usage:
#   pwsh -File post-install.ps1 -Prefix D:\Toolchain
#   pwsh -File post-install.ps1 -Prefix D:\Toolchain -DepDir D:\source\LLVM
#   pwsh -File post-install.ps1 -Prefix D:\Toolchain -SkipDeps
param(
    [string]$Prefix = "D:\Toolchain",
    [string]$DepDir = "D:\source\LLVM",
    [switch]$SkipDeps,
    [switch]$SkipMsvcAliases
)
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

$bin = Join-Path $Prefix "bin"
if (-not (Test-Path $bin)) { Write-Error "Not found: $bin" }

# 1. Prebuilt dependencies.
if (-not $SkipDeps) {
    if (-not (Test-Path $DepDir)) { Write-Error "Not found: $DepDir (pass -DepDir or -SkipDeps)" }
    $copied = 0
    foreach ($sub in @("bin", "include", "lib", "share", "etc")) {
        $src = Join-Path $DepDir $sub
        if (-not (Test-Path $src)) { continue }
        $dst = Join-Path $Prefix $sub
        # /E recurse, /XC /XN /XO skip files that already exist in the install
        # (changed, newer or older), so LLVM's own files always win.
        $log = robocopy $src $dst /E /XC /XN /XO /NFL /NDL /NJH /NJS /NP /R:1 /W:1
        if ($LASTEXITCODE -ge 8) { Write-Error "robocopy $src -> $dst failed ($LASTEXITCODE)" }
        $copied++
    }
    # Python reads python3XX._pth next to python.exe; keep its relative paths
    # valid by checking that the standard library landed where it points.
    Get-ChildItem -Path (Join-Path $Prefix "bin") -Filter "python*._pth" -ErrorAction SilentlyContinue | ForEach-Object {
        $binDir = $_.DirectoryName
        foreach ($line in Get-Content $_.FullName) {
            $t = $line.Trim()
            if (-not $t -or $t.StartsWith("#") -or $t -eq "import site") { continue }
            $resolved = if ([System.IO.Path]::IsPathRooted($t)) { $t } else { Join-Path $binDir $t }
            if (-not (Test-Path $resolved)) { Write-Warning "$($_.Name): path '$t' does not exist under the install" }
        }
    }
    Write-Host "Merged prebuilt dependencies from $DepDir ($copied directories)"
}

# 2. Runtime DLLs (redistributable under the Visual C++ Redistributable terms).
$sys = Join-Path $env:WINDIR "System32"
foreach ($dll in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll",
                   "msvcp140_1.dll", "msvcp140_2.dll", "concrt140.dll")) {
    $src = Join-Path $sys $dll
    if (Test-Path $src) { Copy-Item -Force $src $bin }
    else { Write-Warning "Missing $src (install the VC++ Redistributable or copy it manually)" }
}

# 3. MSVC tool names. llvm-msvc-shim looks at its own name and runs either
# the Microsoft tool (when vcvars set VCToolsInstallDir) or the LLVM tool
# next to it. A file with an MSVC name that is neither the shim nor an LLVM
# tool is left alone.
if (-not $SkipMsvcAliases) {
    $shim = Join-Path $bin "llvm-msvc-shim.exe"
    $tools = [ordered]@{
        "cl.exe"      = "clang-cl.exe"
        "link.exe"    = "lld-link.exe"
        "lib.exe"     = "llvm-lib.exe"
        "ml.exe"      = "llvm-ml.exe"
        "ml64.exe"    = "llvm-ml64.exe"
        "rc.exe"      = "llvm-rc.exe"
        "cvtres.exe"  = "llvm-cvtres.exe"
        "mt.exe"      = "llvm-mt.exe"
        "undname.exe" = "llvm-undname.exe"
        "nmake.exe"   = "llvm-nmake.exe"
        "dumpbin.exe" = "llvm-dumpbin.exe"
        "editbin.exe" = "llvm-editbin.exe"
        "armasm64.exe" = "llvm-armasm64.exe"
    }
    if (-not (Test-Path $shim)) {
        Write-Warning "Missing $shim, MSVC tool names not created"
    } else {
        $shimHash = (Get-FileHash $shim -Algorithm SHA256).Hash
        $made = 0
        foreach ($name in $tools.Keys) {
            $target = Join-Path $bin $tools[$name]
            $path = Join-Path $bin $name
            if (-not (Test-Path $target)) { Write-Warning "Missing $target, $name not created"; continue }
            if (Test-Path $path) {
                $h = (Get-FileHash $path -Algorithm SHA256).Hash
                if ($h -eq $shimHash) { continue }
                if ($h -ne (Get-FileHash $target -Algorithm SHA256).Hash) {
                    Write-Warning "$path is not an LLVM tool, left unchanged"
                    continue
                }
                Remove-Item -Force $path
            }
            New-Item -ItemType HardLink -Path $path -Target $shim | Out-Null
            $made++
        }
        Write-Host "Installed $made MSVC tool name(s)"
    }
}

# 3b. NASM/YASM tool names. These are plain hardlinks: llvm-nasm reads its
# own name to switch to YASM's command line, and there is no Microsoft tool
# to dispatch to.
if (-not $SkipMsvcAliases) {
    $asmTools = [ordered]@{
        "nasm.exe"    = "llvm-nasm.exe"
        "yasm.exe"    = "llvm-nasm.exe"
        "ndisasm.exe" = "llvm-ndisasm.exe"
    }
    $made = 0
    foreach ($name in $asmTools.Keys) {
        $target = Join-Path $bin $asmTools[$name]
        $path = Join-Path $bin $name
        if (-not (Test-Path $target)) { Write-Warning "Missing $target, $name not created"; continue }
        $targetHash = (Get-FileHash $target -Algorithm SHA256).Hash
        if (Test-Path $path) {
            if ((Get-FileHash $path -Algorithm SHA256).Hash -ne $targetHash) {
                Write-Warning "$path is not an LLVM tool, left unchanged"
                continue
            }
            Remove-Item -Force $path
        }
        New-Item -ItemType HardLink -Path $path -Target $target | Out-Null
        $made++
    }
    Write-Host "Installed $made NASM/YASM tool name(s)"
}

# 4. Hardlink identical executables.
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
