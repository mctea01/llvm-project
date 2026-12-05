# Windows development sysroot. Each user must accept the Microsoft license.
# pwsh -File setup-sysroot.ps1 -Prefix D:/Toolchain -AcceptLicense -Arch x64,x86,arm64 -Full -SaveRedist
# The default configuration includes ATL, DIA, release CRT, debug libs and available PDBs.
# -Full adds MFC and local debug runtimes. Export always excludes development files.
param(
    [string]$Prefix = "D:\Toolchain",
    [string[]]$Arch = @(),
    [string]$Xwin = "xwin",
    [string]$Variant = "desktop",
    [switch]$AcceptLicense,
    [switch]$DebugLibs = $true,
    [ValidateSet("x64", "x86", "arm64", "arm")]
    [string]$HostArch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant(),
    [switch]$ATL = $true,
    [switch]$DIA = $true,
    [switch]$Runtime = $true,
    [switch]$DebugSymbols = $true,
    [switch]$DebugRuntime,
    [switch]$MFC,
    [switch]$Full,
    [switch]$SaveRedist,
    [string]$RedistDir,
    [switch]$ReuseSysroot
)
$HostArch = $HostArch.ToLowerInvariant()
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8

if ($Full) {
    $ATL = $DIA = $Runtime = $DebugLibs = $DebugSymbols = $DebugRuntime = $MFC = $true
}
if (!$ATL -and ($DIA -or $MFC)) { throw 'DIA and MFC require ATL. Disable DIA and MFC before disabling ATL.' }
if ($RedistDir) { $SaveRedist = $true }
if (-not $AcceptLicense) {
    Write-Error ("The MSVC CRT, ATL, MFC, DIA SDK and Windows SDK are subject to the Microsoft license. " +
        "Read https://go.microsoft.com/fwlink/?LinkId=2086102 and rerun with -AcceptLicense.")
}
if ($PSVersionTable.PSVersion.Major -lt 6) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
}
if (!$ReuseSysroot -and -not (Get-Command $Xwin -ErrorAction SilentlyContinue)) {
    Write-Error "xwin not found. Download it from https://github.com/Jake-Shadle/xwin/releases and pass -Xwin <path>."
}

$Prefix = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Prefix)
if (!$RedistDir) { $RedistDir = Join-Path $Prefix 'redist' }
$RedistDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($RedistDir)
$out = Join-Path $Prefix "sysroot\msvc"
$cache = Join-Path $Prefix "sysroot\.xwin-cache"
New-Item -ItemType Directory -Force -Path $out | Out-Null

# List every target to retain when rebuilding the sysroot. The host is always included.
$map = @{
    "x86_64" = "x86_64"; "x64" = "x86_64"; "amd64" = "x86_64"
    "x86" = "x86"; "i386" = "x86"; "i686" = "x86"; "win32" = "x86"
    "aarch64" = "aarch64"; "arm64" = "aarch64"
    "aarch" = "aarch"; "arm" = "aarch"; "armv7" = "aarch"; "thumbv7" = "aarch"
}
$all = @("x86_64", "x86", "aarch64", "aarch")
$requested = @($Arch | ForEach-Object { $_ -split "[,\s]+" } | Where-Object { $_ })
if ($requested.Count -eq 0) {
    $requested = @($hostArch)
}
$archList = [System.Collections.Generic.List[string]]::new()
foreach ($a in ($requested + @($HostArch))) {
    $key = $a.ToLower()
    if ($key -eq "all") { $all | ForEach-Object { if (-not $archList.Contains($_)) { $archList.Add($_) } }; continue }
    if (-not $map.ContainsKey($key)) {
        Write-Error "Unknown architecture '$a'. Use x86_64/x64, x86/i686, aarch64/arm64, aarch/arm or all."
    }
    if (-not $archList.Contains($map[$key])) { $archList.Add($map[$key]) }
}

Write-Host ("Architectures: " + ($archList -join ", "))

if ($ReuseSysroot) {
    Write-Host "Reusing existing xwin sysroot: $out"
} else {
    $xargs = @("--accept-license", "--manifest-version", "17", "--cache-dir", $cache, "--arch", ($archList -join ","), "--variant", $Variant)
    if ($ATL) { $xargs += '--include-atl' }
    if ($DebugRuntime) { $xargs += '--include-debug-runtime' }
    # clang /winsysroot expects MS arch names (x64, arm64); Windows needs no case-fix symlinks.
    $splat = @("splat", "--use-winsysroot-style", "--preserve-ms-arch-notation", "--disable-symlinks", "--output", $out)
    if ($DebugLibs) { $splat += "--include-debug-libs" }
    if ($DebugSymbols) { $splat += '--include-debug-symbols' }
    & $Xwin @xargs @splat
    if ($LASTEXITCODE -ne 0) { Write-Error "xwin failed with exit code $LASTEXITCODE" }
}

foreach ($p in @("VC\Tools\MSVC", "Windows Kits\10\Include", "Windows Kits\10\Lib")) {
    if (-not (Test-Path (Join-Path $out $p))) { Write-Error "Unexpected layout: missing $p" }
}
# Every architecture needs its CRT and SDK import libraries (MS arch names).
$msName = @{ "x86_64" = "x64"; "x86" = "x86"; "aarch64" = "arm64"; "aarch" = "arm" }
$crt = Get-ChildItem (Join-Path $out "VC\Tools\MSVC") -Directory | Sort-Object { [version]$_.Name } | Select-Object -Last 1
$sdk = Get-ChildItem (Join-Path $out "Windows Kits\10\Lib") -Directory | Sort-Object { [version]$_.Name } | Select-Object -Last 1
foreach ($a in $archList) {
    $m = $msName[$a]
    foreach ($p in @((Join-Path $crt.FullName "lib\$m"), (Join-Path $sdk.FullName "um\$m"), (Join-Path $sdk.FullName "ucrt\$m"))) {
        if (-not (Test-Path $p)) { Write-Error "Missing libraries for ${a}: $p" }
    }
}
if ($ATL -and -not (Test-Path -LiteralPath (Join-Path $crt.FullName 'include/atlbase.h'))) {
    throw "Missing atlbase.h. Use xwin 0.10.0 with --include-atl."
}

# Use the catalog selected by this xwin run, never an arbitrary older .vsman.
$dl = Join-Path $cache 'dl'
$channelPath = Join-Path $dl 'manifest_17.json'
if (![IO.File]::Exists($channelPath)) { throw "Missing $channelPath. Run setup without -ReuseSysroot." }
$channel = Get-Content -Raw -Encoding UTF8 -LiteralPath $channelPath | ConvertFrom-Json
$item = $channel.channelItems | Where-Object { $_.type -eq 'Manifest' -and $_.payloads } | Select-Object -First 1
if (!$item -or !$item.version) { throw "Missing package manifest entry in $channelPath" }
$payload = $item.payloads[0]
$catalogId = ([string]$payload.sha256).ToLowerInvariant()
if ($catalogId -notmatch '^[0-9a-f]{64}$') { throw "Invalid catalog ID in $channelPath" }
$catalog = Join-Path $dl "pkg_manifest_$catalogId.vsman"

# xwin 0.10.0 src/manifest.rs uses the channel hash as a cache key. The
# published .vsman may differ. Pin the actual Microsoft 17.14.37906.3 file
# verified from its HTTPS URL, and recheck unrecognized versions against the CDN.
$known = @{
    'da49c304df0fff4e75c20849171840a06840e845ce814104d709dfb5cd461668' = 'd1d8109899558618035724949673f69f8c1b5704f542a2e76f31d87e425d5710'
}
$catalogHash = ''
if ([IO.File]::Exists($catalog)) { $catalogHash = (Get-FileHash -LiteralPath $catalog -Algorithm SHA256).Hash.ToLowerInvariant() }
$checked = "$catalog.checked.sha256"
$previous = if ([IO.File]::Exists($checked)) { [IO.File]::ReadAllText($checked).Trim() } else { '' }
$trusted = $catalogHash -and ($catalogHash -eq $catalogId -or $catalogHash -eq $known[$catalogId] -or $catalogHash -eq $previous)
$source = $catalog
try {
    if (!$trusted) {
        $uri = [uri]$payload.url
        if ($uri.Scheme -ne 'https' -or $uri.Host -ne 'download.visualstudio.microsoft.com' -or
            !$uri.IsDefaultPort -or $uri.AbsolutePath -notlike "*/$catalogId/*.vsman") {
            throw "Cannot verify the Microsoft catalog URL in $channelPath"
        }
        $source = "$catalog.$([guid]::NewGuid()).part"
        Write-Host "Checking catalog $($item.version) against Microsoft. Existing xwin packages are retained."
        Invoke-WebRequest -UseBasicParsing -Uri $uri -OutFile $source -MaximumRedirection 0
        $catalogHash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    $json = [IO.File]::ReadAllText($source, [Text.Encoding]::UTF8)
    if ($PSVersionTable.PSVersion.Major -ge 6) {
        $document = ConvertFrom-Json -InputObject $json -AsHashtable
    } else {
        Add-Type -AssemblyName System.Web.Extensions
        $reader = New-Object System.Web.Script.Serialization.JavaScriptSerializer
        $reader.MaxJsonLength = [int]::MaxValue
        $document = $reader.DeserializeObject($json)
    }
    $packages = $document['packages']
    $build = $document['info']['buildVersion']
    if (!$packages.Count -or $build -ne $item.version) {
        throw "Catalog build '$build' does not match channel build '$($item.version)', or the package list is empty."
    }
    if (!$trusted) {
        if (![IO.File]::Exists($catalog) -or (Get-FileHash -LiteralPath $catalog).Hash -ne $catalogHash) {
            [IO.File]::Copy($source, $catalog, $true)
        }
        [IO.File]::WriteAllText($checked, $catalogHash, [Text.Encoding]::ASCII)
    }
    Write-Host "Microsoft catalog $build verified (SHA-256 $catalogHash)"
} finally {
    if ($source -ne $catalog -and [IO.File]::Exists($source)) { [IO.File]::Delete($source) }
    $json = $document = $null
}
$index = @{}
foreach ($pkg in $packages) {
    if ($pkg.type -eq 'Vsix' -and $pkg.id -match '^Microsoft\.(VisualCpp\.DIA\.SDK|VC\.[\d.]+\.(CRT\.Redist|MFC)\..+\.base)$') {
        $index[$pkg.id] = $pkg.payloads[0]
    } elseif ($pkg.id -eq 'Microsoft.VisualCpp.Redist.14.Latest' -and $pkg.chip -in @('x64','x86','arm64')) {
        $name = "VC_redist.$($pkg.chip).exe"
        $index[$name] = $pkg.payloads | Where-Object { $_.fileName -eq $name } | Select-Object -First 1
    }
}
$packages = $null
Add-Type -AssemblyName System.IO.Compression.FileSystem

function Get-Payload([string]$Id) {
    $payload = $index[$Id]
    if (!$payload) { throw "Package missing from the xwin catalog: $Id" }
    $sha = [string]$payload.sha256
    $uri = [uri]$payload.url
    if ($sha -notmatch '^[a-f0-9]{64}$' -or $uri.Scheme -ne 'https' -or
        $uri.Host -ne 'download.visualstudio.microsoft.com') { throw "Invalid Microsoft payload: $Id" }
    $ext = if ($Id -like '*.exe') { 'exe' } else { 'vsix' }
    $file = Join-Path $dl "$sha.$ext"
    if ((Test-Path -LiteralPath $file) -and (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $sha) {
        return $file
    }
    $tmp = "$file.$([guid]::NewGuid()).part"
    try {
        Write-Host "Downloading $Id"
        Invoke-WebRequest -UseBasicParsing -Uri $uri -OutFile $tmp
        if ((Get-FileHash -LiteralPath $tmp -Algorithm SHA256).Hash -ne $sha) {
            throw "SHA-256 mismatch: $Id"
        }
        Move-Item -LiteralPath $tmp -Destination $file -Force
    } finally {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force }
    }
    return $file
}

function Expand-Selected([string]$Id, [string]$Pattern, [string]$Dest) {
    $zip = [IO.Compression.ZipFile]::OpenRead((Get-Payload $Id))
    try {
        foreach ($entry in $zip.Entries) {
            $name = [uri]::UnescapeDataString($entry.FullName).Replace('\','/')
            if ($name -notmatch $Pattern) { continue }
            $relative = $Matches[1]
            if ($relative -match '(^/|:|(^|/)\.\.?(/|$))') { throw "Unsafe archive entry: $name" }
            if (!$DebugSymbols -and $relative -like '*.pdb') { continue }
            $path = Join-Path $Dest $relative
            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $path, $true)
        }
    } finally { $zip.Dispose() }
}

function Assert-File([string]$Path) {
    if (![IO.File]::Exists($Path)) { throw "Required file missing: $Path" }
}

function Copy-Changed([string]$Source, [string]$Target) {
    if ([IO.File]::Exists($Target) -and
        (Get-FileHash -LiteralPath $Target).Hash -eq (Get-FileHash -LiteralPath $Source).Hash) { return }
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Target))
    [IO.File]::Copy($Source, $Target, $true)
}

# Use a fresh export tree. Never scan the installed bin, sysroot or download cache.
function Publish-Redist([string]$Source) {
    $records = @(foreach ($f in Get-ChildItem -LiteralPath $Source -File -Recurse | Sort-Object FullName) {
        $rel = $f.FullName.Substring($Source.Length + 1).Replace('\','/')
        if ($rel -notmatch '^(installers/VC_redist\.(x64|x86|arm64)\.exe|app-local/(x64|x86|arm64|arm)/[\w.-]+\.dll)$') {
            throw "Invalid export entry: $rel"
        }
        [ordered]@{ path=$rel; size=$f.Length; sha256=(Get-FileHash -LiteralPath $f.FullName).Hash.ToLowerInvariant() }
    })
    if (!$records.Count) { throw 'No redistributable files selected.' }
    $meta = [ordered]@{
        crt=$crt.Name; catalogId=$catalogId; catalogSha256=$catalogHash; catalogBuild=$build; hostArch=$HostArch
        architectures=@($archList | ForEach-Object { $msName[$_] })
        runtime=[bool]$Runtime; dia=[bool]$DIA; mfc=[bool]$MFC
        license='https://learn.microsoft.com/visualstudio/releases/2022/redistribution'
        files=$records
    }
    $utf8 = [Text.UTF8Encoding]::new($false)
    [IO.File]::WriteAllText((Join-Path $Source 'manifest.json'), ($meta | ConvertTo-Json -Depth 6), $utf8)
    [void][IO.Directory]::CreateDirectory($RedistDir)
    $label = "VC-$($crt.Name)-$([DateTime]::UtcNow.ToString('yyyyMMdd-HHmmssfff'))"
    $final = Join-Path $RedistDir $label
    $temp = Join-Path $RedistDir ('.pending-' + [guid]::NewGuid())
    try {
        [void][IO.Directory]::CreateDirectory($temp)
        $folder = Join-Path $temp 'files'
        Copy-Item -LiteralPath $Source -Destination $folder -Recurse
        $zip = Join-Path $temp 'redist.zip'
        [IO.Compression.ZipFile]::CreateFromDirectory($folder, $zip, [IO.Compression.CompressionLevel]::Fastest, $false)
        $digest = (Get-FileHash -LiteralPath $zip).Hash.ToLowerInvariant()
        [IO.File]::WriteAllText("$zip.sha256", "$digest  redist.zip", $utf8)
        [IO.Directory]::Move($temp, $final)
        Write-Host "Redistributables saved: $final"
    } finally {
        if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp -Force -Recurse }
    }
}

$triples = @{ x64='x86_64'; x86='i686'; arm64='aarch64'; arm='armv7' }
$diaSub = @{ x64='amd64/'; x86=''; arm64='arm64/'; arm='arm/' }
$stage = Join-Path $cache ("stage-" + [guid]::NewGuid())
$diaRoot = Join-Path $stage 'DIA SDK'
$mfcRoot = Join-Path $stage 'mfc-dev'
$exportRoot = Join-Path $stage 'redist'
$bin = Join-Path $Prefix 'bin'
$vc = "Microsoft.VC.$($crt.Name)"
try {
    if ($DIA) {
        Expand-Selected 'Microsoft.VisualCpp.DIA.SDK' '^Contents/DIA SDK/(include/[\w.-]+\.h|(?:bin|lib)/(?:amd64/|arm64/|arm/)?(?:msdia140\.dll|diaguids\.lib))$' $diaRoot
        foreach ($h in 'dia2.h','diacreate.h','cvconst.h') { Assert-File (Join-Path $diaRoot "include/$h") }
    }
    if ($MFC) {
        Expand-Selected "$vc.MFC.Headers.base" '^Contents/VC/Tools/MSVC/[\d.]+/atlmfc/(include/.+[^/])$' $mfcRoot
        foreach ($h in 'afxwin.h','afxres.h') { Assert-File (Join-Path $mfcRoot "include/$h") }
    }
    foreach ($a in $archList) {
        $m = $msName[$a]
        $sub = $diaSub[$m]
        $release = Join-Path $exportRoot "app-local/$m"
        $debug = Join-Path $stage "debug/$m"
        $suffix = if ($m -eq 'arm') { 'arm.OneCore.Desktop' } else { $m }
        $crtId = "$vc.CRT.Redist.$suffix.base"
        $redist = '^Contents/VC/Redist/MSVC/[\d.]+/(?:onecore/)?'
        if ($Runtime) {
            Expand-Selected $crtId "$redist$m/Microsoft\.VC\d+\.CRT/([\w.-]+\.dll)$" $release
            foreach ($dll in 'vcruntime140.dll','msvcp140.dll') { Assert-File (Join-Path $release $dll) }
        }
        if ($DIA) {
            Assert-File (Join-Path $diaRoot "lib/${sub}diaguids.lib")
            Copy-Changed (Join-Path $diaRoot "bin/${sub}msdia140.dll") (Join-Path $release 'msdia140.dll')
        }
        if ($MFC) {
            $mb = if ($m -eq 'x86') { 'MBCS' } else { "MBCS.$m" }
            $parts = @($m,$mb)
            if ($DebugLibs) { $parts += @("$m.Debug","$mb.Debug") }
            foreach ($part in $parts) {
                Expand-Selected "$vc.MFC.$part.base" "^Contents/VC/Tools/MSVC/[\d.]+/atlmfc/(lib/$m/[\w.-]+\.(?:lib|pdb|dll))$" $mfcRoot
            }
            $libs = @('mfc140u.lib','uafxcw.lib','mfc140.lib','nafxcw.lib')
            if ($DebugLibs) { $libs += @('mfc140ud.lib','uafxcwd.lib','mfc140d.lib','nafxcwd.lib') }
            foreach ($lib in $libs) { Assert-File (Join-Path $mfcRoot "lib/$m/$lib") }
            $mfcId = "$vc.MFC.Redist.$m.base"
            if ($Runtime) {
                Expand-Selected $mfcId "$redist$m/Microsoft\.VC\d+\.MFC(?:LOC)?/(mfc[\w.-]+\.dll)$" $release
                Assert-File (Join-Path $release 'mfc140u.dll')
            }
            if ($DebugRuntime) {
                Expand-Selected $mfcId "${redist}debug_nonredist/$m/Microsoft\.VC\d+\.DebugMFC/(mfc[\w.-]+\.dll)$" $debug
                Assert-File (Join-Path $debug 'mfc140ud.dll')
            }
        }
        if ($DebugRuntime) {
            Expand-Selected $crtId "${redist}debug_nonredist/$m/Microsoft\.VC\d+\.DebugCRT/([\w.-]+\.dll)$" $debug
            Assert-File (Join-Path $debug 'vcruntime140d.dll')
            $vcr = Join-Path $out 'VCR'
            if (Test-Path -LiteralPath $vcr) {
                foreach ($f in Get-ChildItem -LiteralPath $vcr -Recurse -File -Filter 'ucrtbased.dll') {
                    if ($f.FullName.Replace('\','/') -match "/bin/($a|$m)/") {
                        Copy-Changed $f.FullName (Join-Path $debug 'ucrtbased.dll')
                    }
                }
            }
            if (!(Test-Path -LiteralPath (Join-Path $debug 'ucrtbased.dll'))) {
                Write-Warning "No ucrtbased.dll for $m in xwin VCR. /MDd programs may need the matching debug UCRT."
            }
        }
        if ($SaveRedist) {
            if ($m -eq 'arm') {
                Write-Warning 'No standalone ARM32 VC_redist installer in this catalog. Only selected DLLs are saved for ARM32.'
            } else {
                $installer = "VC_redist.$m.exe"
                Copy-Changed (Get-Payload $installer) (Join-Path $exportRoot "installers/$installer")
            }
        }
    }
    if ($DIA) { Copy-Item -LiteralPath $diaRoot -Destination $out -Recurse -Force }
    if ($MFC) {
        # Merge into the same search paths xwin uses for ATL, retaining resource subfolders.
        foreach ($f in Get-ChildItem -LiteralPath $mfcRoot -File -Recurse) {
            Copy-Changed $f.FullName (Join-Path $crt.FullName $f.FullName.Substring($mfcRoot.Length + 1))
        }
    }
    foreach ($a in $archList) {
        $m = $msName[$a]
        $dest = if ($m -eq $HostArch) { $bin } else { Join-Path $bin "$($triples[$m])-pc-windows-msvc" }
        $release = Join-Path $exportRoot "app-local/$m"
        if (Test-Path -LiteralPath $release) {
            foreach ($f in Get-ChildItem -LiteralPath $release -File -Filter '*.dll') {
                Copy-Changed $f.FullName (Join-Path $dest $f.Name)
            }
        }
        if ($DebugRuntime) {
            foreach ($f in Get-ChildItem -LiteralPath (Join-Path $stage "debug/$m") -File -Filter '*.dll') {
                Copy-Changed $f.FullName (Join-Path $out "debug_nonredist/$m/$($f.Name)")
            }
        }
    }
    if ($SaveRedist) { Publish-Redist $exportRoot }
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
Write-Host "Sysroot ready: $out"
Write-Host "The download cache can be removed: $cache"
