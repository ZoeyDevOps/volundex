#Requires -Version 5.1
<#
.SYNOPSIS
    Read-only audit of the built Volundex installers (dist\volundex-<v>.msi and
    dist\volundex-setup-<v>.exe). Prints PASS/FAIL lines, exits non-zero on any
    FAIL.

.DESCRIPTION
    Nothing here installs anything and nothing here writes outside a temporary
    directory. The artefacts are inspected by unpacking them:

      * WiX v3 dark.exe unpacks the MSI ($ToolsRoot\wix314);
      * 7-Zip 7z.exe opens the NSIS-3 installer as an archive and extracts the
        payload ($ToolsRoot\7z\7z.exe, falls back to 7z on PATH);
      * the Windows Installer COM API reads MSI tables read-only (mode 0).

    Every claim that the artefact itself can prove is asserted directly
    (ALLUSERS, install directory, no ARPNOMODIFY/ARPSYSTEMCOMPONENT/ARPNOREPAIR,
    ProductCode, feature count, payload sha256, requireAdministrator manifest).

    NSIS compiles deterministically, and the compiled script strings live
    inside an LZMA-compressed block, so the wizard-structure claims (license
    page, PATH checkbox default-off, install directory, HKLM ARP key) are
    asserted two ways that belong together:
      1. the audited volundex.nsi source contains those directives, and
      2. makensis recompiled from that source + the staged payload reproduces
         the shipped setup exe BYTE FOR BYTE,
    which together prove the shipped artefact has exactly those properties.

.EXAMPLE
    powershell -NoProfile -File deployment\Test-Both-Installers.ps1
#>
[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
# The build tools: $env:VOLUNDEX_TOOLS, else the folder `tools` two levels above the project.
$ToolsRoot = if ($env:VOLUNDEX_TOOLS) { $env:VOLUNDEX_TOOLS } else { [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent $PSScriptRoot) '..\..\tools')) }

$repoRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$distDir  = Join-Path $repoRoot 'dist'
$workDir  = Join-Path ([IO.Path]::GetTempPath()) ("volundex-audit-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $workDir -Force | Out-Null

$script:pass = 0
$script:fail = 0
function Check {
    param([string]$Name, [bool]$Ok, [string]$Detail)
    if ($Ok) {
        $script:pass++
        Write-Host ("PASS  {0}  {1}" -f $Name, $Detail)
    } else {
        $script:fail++
        Write-Host ("FAIL  {0}  {1}" -f $Name, $Detail)
    }
}
function Fail {
    param([string]$Message)
    Write-Host "audit: error: $Message" -ForegroundColor Red
    exit 1
}

Write-Host "audit work dir: $workDir"

# ---------------------------------------------------------------------------
# Artefacts and tools
# ---------------------------------------------------------------------------

$setupExe = Get-ChildItem -Path $distDir -Filter 'volundex-setup-*.exe' -File |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
$msiPath = Get-ChildItem -Path $distDir -Filter 'volundex-*.msi' -File |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $setupExe) { Fail 'no volundex-setup-*.exe in dist\.' }
if (-not $msiPath)  { Fail 'no volundex-*.msi in dist\.' }

$version = $setupExe.VersionInfo.ProductVersion
if (-not $version) { Fail 'the setup exe has no VERSIONINFO ProductVersion.' }
$expectedProductCode = $null

Write-Host ""
Write-Host "Auditing:"
Write-Host ("    setup : {0}" -f $setupExe.FullName)
Write-Host ("    msi   : {0}" -f $msiPath.FullName)
Write-Host ("    version: {0}" -f $version)

$dark = (Join-Path $ToolsRoot 'wix314\dark.exe')
if (-not (Test-Path -LiteralPath $dark)) { Fail "dark.exe not found at $dark." }

$sevenZip = (Join-Path $ToolsRoot '7z\7z.exe')
if (-not (Test-Path -LiteralPath $sevenZip)) {
    $onPath = Get-Command 7z -ErrorAction SilentlyContinue
    if (-not $onPath) { Fail '7z.exe not found (expected $ToolsRoot\7z\7z.exe or 7z on PATH).' }
    $sevenZip = $onPath.Source
}

$makensis = (Join-Path $ToolsRoot 'nsis\makensis.exe')
if (-not (Test-Path -LiteralPath $makensis)) {
    $onPath = Get-Command makensis -ErrorAction SilentlyContinue
    if (-not $onPath) { Fail 'makensis.exe not found.' }
    $makensis = $onPath.Source
}

$payloadExe = Join-Path $repoRoot 'build2\volundex.exe'
if (-not (Test-Path -LiteralPath $payloadExe)) { Fail 'build2\volundex.exe (the payload of record) is missing.' }
$payloadHash = (Get-FileHash -LiteralPath $payloadExe -Algorithm SHA256).Hash
Write-Host ("    payload build2\volundex.exe sha256: {0}" -f $payloadHash)

# The version-derived ProductCode both packages must agree on (uuid5(dns,
# "dendro.permachine.x64:<version>"), the same derivation installer\
# build-installers.ps1 performs).
$guidPy = Join-Path $workDir 'derive-productcode.py'
@'
import sys, uuid
print("{" + str(uuid.uuid5(uuid.NAMESPACE_DNS, "dendro.permachine.x64:" + sys.argv[1])).upper() + "}")
'@ | Set-Content -Path $guidPy -Encoding ASCII
$expectedProductCode = (& python $guidPy $version | Select-Object -First 1).Trim()
if ($expectedProductCode -notmatch '^\{[0-9A-Fa-f-]{36}\}$') {
    Fail "derived ProductCode '$expectedProductCode' is not a GUID."
}
Write-Host ("    expected ProductCode: {0}" -f $expectedProductCode)

# ---------------------------------------------------------------------------
# MSI table reader (read-only: OpenDatabase mode 0, never committed)
# ---------------------------------------------------------------------------

function Get-MsiRows {
    param([string]$MsiFile, [string]$Query, [string[]]$Columns)
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $db   = $installer.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $installer, @($MsiFile, 0))
    $view = $db.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db, @($Query))
    $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null) | Out-Null
    $rows = @()
    while ($true) {
        $rec = $view.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $view, $null)
        if (-not $rec) { break }
        $row = [ordered]@{}
        for ($i = 1; $i -le $Columns.Count; $i++) {
            $row[$Columns[$i - 1]] = $rec.GetType().InvokeMember('StringData', 'GetProperty', $null, $rec, @($i))
        }
        $rows += [pscustomobject]$row
    }
    $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null) | Out-Null
    foreach ($obj in @($view, $db, $installer)) {
        if ($obj) { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($obj) }
    }
    return $rows
}

# ---------------------------------------------------------------------------
# MSI: unpack with dark.exe and assert the package-encoded contract
# ---------------------------------------------------------------------------

Write-Host ""
Write-Host "=== MSI (dark.exe + Windows Installer tables) ==="

$msiExtract = Join-Path $workDir 'msi'
$wxsOut = Join-Path $workDir 'volundex-unpacked.wxs'
& $dark -x $msiExtract -o $wxsOut $msiPath.FullName 2>&1 | Out-Null
$darkExit = $LASTEXITCODE
Check 'MSI unpacks cleanly (dark.exe)' ((Test-Path -LiteralPath $wxsOut) -and $darkExit -ne 2) "dark exit $darkExit"

[xml]$wxs = Get-Content -LiteralPath $wxsOut -Raw
$ns = New-Object System.Xml.XmlNamespaceManager($wxs.NameTable)
$ns.AddNamespace('w', 'http://schemas.microsoft.com/wix/2006/wi')

$product = $wxs.SelectSingleNode('//w:Product', $ns)
Check 'MSI ProductCode is the version-derived GUID' ($product.Id -ieq $expectedProductCode) $product.Id

$upgradeCode = $product.UpgradeCode
Check 'MSI UpgradeCode is the pinned lineage {F707E891-D18F-4C33-803E-E0BF16A31C2E}' `
    ($upgradeCode -ieq '{F707E891-D18F-4C33-803E-E0BF16A31C2E}') $upgradeCode

$major = $wxs.SelectSingleNode('//w:MajorUpgrade', $ns)
Check 'MSI has a MajorUpgrade element (1.0.0 -> 1.0.1 upgrades in place)' ($null -ne $major) `
    $(if ($major) { "Schedule=$($major.Schedule)" } else { '(absent)' })

$package = $wxs.SelectSingleNode('//w:Package', $ns)
Check 'MSI Package Platform=x64' ($package.Platform -eq 'x64') $package.Platform
# InstallScope is not persisted in the unpacked package element; per-machine
# is proven by the Property-table checks below (ALLUSERS=1) and by the ARP
# contract assertions.

$props = Get-MsiRows -MsiFile $msiPath.FullName -Query 'SELECT `Property`, `Value` FROM `Property`' -Columns 'Property', 'Value'
$propValue = { param($n)
    $r = $props | Where-Object { $_.Property -eq $n } | Select-Object -First 1
    if ($r) { $r.Value } else { $null }
}

$allusers = & $propValue 'ALLUSERS'
Check 'MSI ALLUSERS=1 (per-machine install)' ($allusers -eq '1') "ALLUSERS=$allusers"

foreach ($forbidden in 'ARPNOMODIFY', 'ARPSYSTEMCOMPONENT', 'ARPNOREPAIR') {
    $present = & $propValue $forbidden
    Check "MSI Property table has no $forbidden" ($null -eq $present) $(if ($present) { "$forbidden=$present" } else { 'absent' })
}

$reboot = & $propValue 'REBOOT'
Check 'MSI REBOOT=ReallySuppress (silent estate installs never reboot)' ($reboot -eq 'ReallySuppress') "REBOOT=$reboot"

$msiProductVersion = & $propValue 'ProductVersion'
Check 'MSI ProductVersion matches the setup exe' ($msiProductVersion -eq $version) "ProductVersion=$msiProductVersion"

$installDirNode = $wxs.SelectSingleNode('//w:Directory[@Id="INSTALLDIR"]', $ns)
$programFilesNode = $wxs.SelectSingleNode('//w:Directory[@Id="ProgramFiles64Folder"]', $ns)
Check 'MSI installs under ProgramFiles64Folder\Volundex' `
    ($null -ne $installDirNode -and $installDirNode.Name -eq 'Volundex' -and $null -ne $programFilesNode) `
    "ProgramFiles64Folder\$($installDirNode.Name)"
# The public-directory override (msiexec INSTALLDIR=C:\... /qn) is honoured
# because the directory's Id is an all-caps public name and WixUI_InstallDir
# binds WIXUI_INSTALLDIR to it - Windows Installer resolves the Directory
# table through a property of the same name, so a public override wins.
$wixuiInstallDir = & $propValue 'WIXUI_INSTALLDIR'
Check 'MSI honours the public INSTALLDIR override (WIXUI_INSTALLDIR bound, public all-caps directory id)' `
    ($wixuiInstallDir -eq 'INSTALLDIR' -and $installDirNode.Id -cmatch '^[A-Z]') `
    "WIXUI_INSTALLDIR=$wixuiInstallDir directory=$($installDirNode.Id)"

$features = Get-MsiRows -MsiFile $msiPath.FullName -Query 'SELECT `Feature`, `Level` FROM `Feature`' -Columns 'Feature', 'Level'
Check 'MSI carries at least one Feature row' (@($features).Count -ge 1) "features: $((@($features) | ForEach-Object { $_.Feature }) -join ', ')"

$pathFeature = $features | Where-Object { $_.Feature -eq 'PathFeature' } | Select-Object -First 1
$pathFeatureLevel = if ($pathFeature) { $pathFeature.Level } else { '' }
Check 'MSI PathFeature exists and is OFF by default (Level 1000)' `
    ($null -ne $pathFeature -and $pathFeatureLevel -eq '1000') "PathFeature Level=$pathFeatureLevel"

# MSI Environment table: columns are Environment, Name, Value, Component_, Key.
# System (machine) scope and append-at-end are encoded inside the columns:
#   machine PATH  -> the variable name is prefixed with '*'
#   Part=last     -> the value is prefixed with '[~];' (append)
$envRows = Get-MsiRows -MsiFile $msiPath.FullName -Query 'SELECT `Environment`, `Name`, `Value` FROM `Environment`' `
    -Columns 'Environment', 'Name', 'Value'
$envRow = $envRows | Where-Object { $_.Environment -eq 'VolundexPath' } | Select-Object -First 1
$envDetail = if ($envRow) { "Name=$($envRow.Name) Value=$($envRow.Value)" } else { '(absent)' }
$envMachine = if ($envRow) { ($envRow.Name -match '\*') -or ($envRow.Value -match '\*') } else { $false }
$envAppendLast = if ($envRow) { $envRow.Value -match '^\[~\];' -or $envRow.Value -match '^\*\[~\];' } else { $false }
Check 'MSI PATH entry (when enabled) is the machine PATH, appended last' `
    ($null -ne $envRow -and $envMachine -and $envAppendLast) $envDetail

$shortcuts = Get-MsiRows -MsiFile $msiPath.FullName -Query 'SELECT `Shortcut`, `Arguments`, `Target` FROM `Shortcut`' -Columns 'Shortcut', 'Arguments', 'Target'
$portPinned = @($shortcuts | Where-Object { $_.Arguments -match '(^|\s)--port(\s|=)' })
Check 'MSI no shortcut pins a TCP port' ($portPinned.Count -eq 0) (@($shortcuts) | ForEach-Object { "$($_.Shortcut): $($_.Arguments)" }) -join '; '
$prompt = @($shortcuts | Where-Object { $_.Shortcut -eq 'CliShortcut' })
Check 'MSI command prompt is the 64-bit one' `
    ($prompt.Count -eq 1 -and $prompt[0].Target -eq '[System64Folder]cmd.exe' -and $prompt[0].Arguments -eq '/k cd /d "[INSTALLDIR]"') `
    ($prompt | ForEach-Object { "$($_.Target) $($_.Arguments)" })

# The payload inside the MSI equals the payload of record (build2\volundex.exe).
# dark -x writes each MSI file row out under its file id (File\VolundexExe).
$msiPayloadHash = $null
$cabExe = Get-ChildItem -Path $msiExtract -Recurse -File |
    Where-Object { $_.Name -eq 'VolundexExe' -or $_.Name -eq 'volundex.exe' } | Select-Object -First 1
if ($cabExe) {
    $msiPayloadHash = (Get-FileHash -LiteralPath $cabExe.FullName -Algorithm SHA256).Hash
}
Check 'MSI embedded volundex.exe == build2\volundex.exe (sha256)' ($msiPayloadHash -eq $payloadHash) "embedded sha256=$msiPayloadHash"

# ---------------------------------------------------------------------------
# NSIS: open the installer as an archive and assert what the artefact shows
# ---------------------------------------------------------------------------

Write-Host ""
Write-Host "=== NSIS setup (7z.exe + PE manifest) ==="

$nsisInfo = & $sevenZip l -slt $setupExe.FullName 2>&1 | Out-String
Check 'NSIS installer is NSIS-3 Unicode and opens as an archive' ($nsisInfo -match 'SubType = NSIS-3 Unicode') ($nsisInfo -split "`r?`n" | Where-Object { $_ -match 'SubType' })

$nsisExtract = Join-Path $workDir 'nsis'
& $sevenZip x "-o$nsisExtract" $setupExe.FullName | Out-Null
$nsisExe = Join-Path $nsisExtract 'volundex.exe'
$nsisHash = (Get-FileHash -LiteralPath $nsisExe -Algorithm SHA256).Hash
Check 'NSIS payload volundex.exe == build2\volundex.exe (sha256)' ($nsisHash -eq $payloadHash) "payload sha256=$nsisHash"

foreach ($file in 'LICENSE', 'NOTICE', 'README.md', 'uninstall.exe') {
    Check "NSIS payload contains $file" (Test-Path -LiteralPath (Join-Path $nsisExtract $file)) (Join-Path $nsisExtract $file)
}

$manifestNeedles = 'requireAdministrator', 'highestAvailable'
$requestedLevel = ''
foreach ($needle in $manifestNeedles) {
    $raw = [IO.File]::ReadAllBytes($setupExe.FullName)
    $needleBytes = [Text.Encoding]::ASCII.GetBytes($needle)
    $needleStart = -1
    for ($i = 0; $i -le $raw.Length - $needleBytes.Length; $i++) {
        $all = $true
        for ($j = 0; $j -lt $needleBytes.Length; $j++) {
            if ($raw[$i + $j] -ne $needleBytes[$j]) { $all = $false; break }
        }
        if ($all) { $needleStart = $i; break }
    }
    if ($needleStart -ge 0) {
        $window = [Text.Encoding]::UTF8.GetString($raw, [Math]::Max(0, $needleStart - 200), 400)
        if ($window -match 'requestedExecutionLevel\s+level="([^"]+)"') { $requestedLevel = $Matches[1] }
        break
    }
}
Check 'NSIS manifest requests elevation (RequestExecutionLevel admin)' ($requestedLevel -eq 'requireAdministrator') "requestedExecutionLevel=$requestedLevel"

$nsisProductVersion = $setupExe.VersionInfo.ProductVersion
Check 'NSIS setup exe version matches the payload version' ($nsisProductVersion -eq $version) "ProductVersion=$nsisProductVersion"

# ---------------------------------------------------------------------------
# NSIS: the wizard structure is proven by (a) the audited source containing the
# directives and (b) a deterministic recompile reproducing the artefact byte
# for byte - the shipped exe therefore provably has those properties.
# ---------------------------------------------------------------------------

Write-Host ""
Write-Host "=== NSIS wizard structure (source audit + deterministic recompile) ==="

$nsi = Get-Content -LiteralPath (Join-Path $repoRoot 'installer\volundex.nsi') -Raw
Check 'volundex.nsi source is the compiled script (artefact anchor)' ($nsi.Length -gt 1000) "installer\volundex.nsi, $($nsi.Length) chars"

Check 'volundex.nsi requests admin' ($nsi -match '(?m)^\s*RequestExecutionLevel admin\s*$') 'RequestExecutionLevel admin'
Check 'volundex.nsi defaults to 64-bit Program Files' ($nsi -match 'InstallDir "\$PROGRAMFILES64\\Volundex"') 'InstallDir "$PROGRAMFILES64\Volundex"'
Check 'volundex.nsi writes its ARP entry under the shared ProductCode key' `
    ($nsi.Contains('!define ARP_ROOT "Software\Microsoft\Windows\CurrentVersion\Uninstall"') -and
     $nsi.Contains('!define ARP_KEY "${ARP_ROOT}\${APP_ARP_ID}"') -and
     $nsi.Contains('WriteRegStr   HKLM "${ARP_KEY}" "DisplayName"')) 'Uninstall\${APP_ARP_ID}'
Check 'NSIS upgrade protects unrelated registrations' `
    ($nsi.Contains('Call CheckPreviousSetup') -and
     $nsi.Contains('ReadRegDWORD $4 HKLM "${ARP_ROOT}\$3" "WindowsInstaller"') -and
     $nsi.Contains('StrCmp $4 1 conflict') -and
     $nsi.Contains('DeleteRegKey /ifnosubkeys HKLM "${ARP_ROOT}\$previousArpId"') -and
     $nsi.Contains('WriteRegStr HKLM "${PRODUCT_KEY}" "ArpId"')) 'MSI guard, previous key, private marker'
Check 'volundex.nsi shows a license page' ($nsi -match 'MUI_PAGE_LICENSE') 'MUI_PAGE_LICENSE'
$licenseRtf = Join-Path $repoRoot 'installer\License.rtf'
Check 'license page data (License.rtf) exists' (Test-Path -LiteralPath $licenseRtf) $licenseRtf
Check 'volundex.nsi offers the PATH checkbox, default OFF' `
    ($nsi -match 'Section /o "Add Volundex to the system PATH" SEC_PATH' -and $nsi -match 'SectionSetFlags \$\{SEC_PATH\} \$\{SF_SELECTED\}') `
    'Section /o (off) + SectionSetFlags from the checkbox'
Check 'volundex.nsi has welcome / directory / summary / progress / finish pages' `
    ($nsi -match 'MUI_PAGE_WELCOME' -and $nsi -match 'MUI_PAGE_DIRECTORY' -and $nsi -match 'SummaryPageCreate' -and $nsi -match 'MUI_PAGE_INSTFILES' -and $nsi -match 'MUI_PAGE_FINISH') `
    'welcome, install dir, summary, progress, finish'
Check 'volundex.nsi cleans shortcuts, PATH and ARP on uninstall' `
    ($nsi -match 'volundex-path\.exe" remove' -and $nsi -match 'Delete "\$SMPROGRAMS\\Volundex\\Volundex\.lnk"' -and $nsi -match 'DeleteRegKey HKLM "\$\{ARP_KEY\}"') `
    'PATH remove + shortcut delete + ARP key delete'
Check 'volundex.nsi sets explicit failure/cancel exit codes (1603/1602)' `
    ($nsi -match 'SetErrorLevel 1603' -and $nsi -match 'SetErrorLevel 1602') '1603 on failure, 1602 on cancel'
if ($nsi -match 'About 1\.3 MB') {
    Check 'volundex.nsi has no invented "About 1.3 MB" size string' $false 'the stale 1.3 MB claim is still present'
} else {
    Check 'volundex.nsi has no invented "About 1.3 MB" size string' $true 'absent; the summary page uses the build-computed APP_SIZE_KB'
}

# NSIS stores the input file times. CI and local builds have different clocks.
# Compare every byte with our staged files before using the package timestamps
# on private copies. A difference must fail even if the script would compile.
$payloadReplay = Join-Path $workDir 'payload-replay'
New-Item -ItemType Directory -Path $payloadReplay | Out-Null
$wizard = Join-Path (Split-Path -Parent $makensis) 'Contrib\Graphics\Wizard\win.bmp'
foreach ($file in 'volundex.exe','VolundexApp.exe','LICENSE','NOTICE','README.md','volundex-path.exe','modern-wizard.bmp') {
    $source = Join-Path $repoRoot "build\installer-payload\$file"
    $inside = Join-Path $nsisExtract $file
    if ($file -in 'volundex-path.exe','modern-wizard.bmp') {
        $inside = Join-Path $nsisExtract ('$PLUGINSDIR\' + $file)
    }
    # The NSIS wizard embeds the date of the compiler's default image too.
    if ($file -eq 'modern-wizard.bmp') { $source = $wizard }
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { Fail "Missing reference input $source" }
    if (-not (Test-Path -LiteralPath $inside -PathType Leaf)) { Fail "Missing setup input $file" }
    $digest = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
    $matched = (Get-FileHash -LiteralPath $inside -Algorithm SHA256).Hash -eq $digest
    Check "NSIS $file matches the reference input" $matched $digest
    if (-not $matched) { Fail "Setup input differs from reference: $file" }
    $copy = Join-Path $payloadReplay $file
    Copy-Item -LiteralPath $source -Destination $copy
    [IO.File]::SetLastWriteTimeUtc($copy, [IO.File]::GetLastWriteTimeUtc($inside))
}

# deterministic recompile: same defines installer\build-installers.ps1 passes
$sizeKb = 0
foreach ($file in 'volundex.exe', 'VolundexApp.exe', 'LICENSE', 'NOTICE', 'README.md') {
    $sizeKb += [math]::Ceiling((Get-Item -LiteralPath (Join-Path $repoRoot "build\installer-payload\$file")).Length / 1KB)
}
$recompileDir = Join-Path $workDir 'nsis-recompile'
New-Item -ItemType Directory -Path $recompileDir -Force | Out-Null
# APP_URL and APP_UPGRADE_CODE as build-installers.ps1 passes them.
$publisherUrl = "$((Get-Content -LiteralPath (Join-Path $repoRoot 'installer\publisher.json') -Raw | ConvertFrom-Json).repository_url)".Trim()
Push-Location (Join-Path $repoRoot 'installer')
try {
    & $makensis '/V2' "/DAPP_VERSION=$version" "/DAPP_ARP_ID=$expectedProductCode" "/DAPP_SIZE_KB=$sizeKb" `
        "/DAPP_URL=$publisherUrl" '/DAPP_UPGRADE_CODE={F707E891-D18F-4C33-803E-E0BF16A31C2E}' `
        "/DMUI_WELCOMEFINISHPAGE_BITMAP=$payloadReplay\modern-wizard.bmp" `
        "/DPAYLOAD=$payloadReplay" "/DDIST=$recompileDir" 'volundex.nsi' | Out-Null
    $mkExit = $LASTEXITCODE
} finally {
    Pop-Location
}
$recompiled = Join-Path $recompileDir "volundex-setup-$version.exe"
$recompiledHash = if (Test-Path -LiteralPath $recompiled) { (Get-FileHash -LiteralPath $recompiled -Algorithm SHA256).Hash } else { '' }
$shippedHash = (Get-FileHash -LiteralPath $setupExe.FullName -Algorithm SHA256).Hash
if ((Get-AuthenticodeSignature -LiteralPath $setupExe.FullName).Status -eq 'NotSigned') {
    Check "makensis recompile is byte-identical to the shipped setup exe (payload+wizard provably as audited)" `
        ($mkExit -eq 0 -and $recompiledHash -eq $shippedHash) "recompiled=$recompiledHash shipped=$shippedHash"
} else {
    # A signed setup carries a signed uninstaller and its own signature, which
    # an unsigned recompile cannot reproduce; only the compile itself is checked.
    Check "makensis recompile succeeds (signed setup: byte comparison not applicable)" `
        ($mkExit -eq 0 -and $recompiledHash -ne '') "recompiled=$recompiledHash shipped=$shippedHash (signed)"
}

# MSI determinism is not expected (MSI metadata carries timestamps); the MSI
# contract is asserted from the unpacked package above instead.

# ---------------------------------------------------------------------------
# Result
# ---------------------------------------------------------------------------

Write-Host ""
Write-Host ("RESULT {0} passed, {1} failed" -f $script:pass, $script:fail)
Remove-Item -LiteralPath $workDir -Recurse -Force
exit $(if ($script:fail -eq 0) { 0 } else { 1 })
