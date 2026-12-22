# Volundex release pipeline: binary -> installers -> both SBOMs -> re-pinned docs -> verified artefacts.
# Non-elevating. Runs the whole chain that has been done by hand so far, and
# stops on the first failure. The elevated acceptance battery is separate
# (deployment\Installer-Battery3.ps1) because it needs UAC.
# 'Continue', not 'Stop': volundex's selftest prints EXPECTED error lines on
# stderr (a refused path, a bad format) and PowerShell with 'Stop' turns any
# native stderr into a terminating NativeCommandError - the first run died on
# the paths selftest's own "target does not exist" line. Native steps are
# judged by $LASTEXITCODE / $? instead, which every Check below does.
#
# Signed release (review O55-02):
#   deployment\Release.ps1 -Sign -SignArgs '/fd','SHA256','/tr','http://timestamp.digicert.com','/td','SHA256','/sha1','<thumbprint>'
# passes -Sign/-SignTool/-SignArgs to installer\build-installers.ps1, which signs
# volundex.exe, volundex-path.exe, uninstall.exe, the setup and the MSI in that
# order, and adds three checks here: the publisher URL is set (no <owner>
# placeholder), every release binary carries a valid signature, and the SIGNED
# volundex.exe passes the selftest. An unsigned build reports a pending URL as a note.
param(
    [switch]$Sign,
    [string]$SignTool = '',
    [string[]]$SignArgs = @()
)
# `powershell -File Release.ps1 -SignArgs a,b,c` delivers one string "a,b,c";
# only a PowerShell prompt (or -Command) builds the array. Accept both.
if ($SignArgs.Count -eq 1 -and $SignArgs[0] -match ',') { $SignArgs = $SignArgs[0] -split ',' }
$ErrorActionPreference = 'Continue'
$Repo = Split-Path -Parent $PSScriptRoot
# The build tools: $env:VOLUNDEX_TOOLS, else the folder `tools` two levels above the project.
$ToolsRoot = if ($env:VOLUNDEX_TOOLS) { $env:VOLUNDEX_TOOLS } else { [IO.Path]::GetFullPath((Join-Path $Repo '..\..\tools')) }
$Dist = Join-Path $Repo 'dist'
$Msi  = Join-Path $Dist 'volundex-1.0.0.msi'
$Setup = Join-Path $Dist 'volundex-setup-1.0.0.exe'
$Exe  = Join-Path $Repo 'build2\volundex.exe'
$pass = 0; $fail = 0
function Step($s) { Write-Host "`n== $s" -ForegroundColor Cyan }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Write-Host "PASS  $n  $d" } else { $script:fail++; Write-Host "FAIL  $n  $d" -ForegroundColor Red } }

Step '1/6 build the release binary'
$env:PATH = "$ToolsRoot\re\toolchain\llvm-mingw-20261104-ucrt-x86_64\bin;" +
            "$ToolsRoot\re\toolchain\cmake-4.4.5-windows-x86_64\bin;" +
            "$ToolsRoot\re\toolchain\ninja;" + $env:PATH
if (Test-Path $Exe) { Move-Item $Exe "$Exe.held" -Force -ErrorAction SilentlyContinue }
# From nothing: a build that only links again has no warnings to show.
$out = & cmake --build (Join-Path $Repo 'build2') --clean-first 2>&1
$rc = $LASTEXITCODE
Remove-Item "$Exe.held" -Force -ErrorAction SilentlyContinue
$warn = ($out | Select-String 'warning:').Count
Check 'build2 exits 0' ($rc -eq 0) "rc=$rc"
$compiled = ($out | Select-String 'Building CXX object').Count
Check 'every source file was compiled' ($compiled -ge 40) "files=$compiled"
Check 'no compiler warnings' ($warn -eq 0) "warnings=$warn"
if ($rc -ne 0 -or $fail) { $out | Select-String 'error' | Select-Object -First 5 | ForEach-Object { Write-Host $_ }; exit 1 }

Step '2/6 self-tests'
# Zero FAIL lines alone is not a pass: a suite that crashed half-way prints
# none either. Require exit 0, the ALL TESTS PASSED trailer and at least 1420
# distinct passing checks. Elevated VSS coverage varies by host.
function Test-Suite($exePath) {
    $st = & $exePath selftest 2>&1
    $rc = $LASTEXITCODE
    $p = @($st | Select-String '^PASS ').Count
    $unique = $st | python3 (Join-Path $Repo 'tools\check_docs_truth.py') --native-ids
    if ($LASTEXITCODE -ne 0) { throw 'Duplicate native test ID or malformed VSS evidence' }
    $unique = [int]$unique
    $f = ($st | Select-String '^FAIL').Count
    $done = [bool]($st | Select-String -SimpleMatch 'ALL TESTS PASSED')
    return [pscustomobject]@{ Ok = ($rc -eq 0 -and $f -eq 0 -and $p -ge 1420 -and $p -eq $unique -and $done); Detail = "pass=$p unique=$unique fail=$f rc=$rc" }
}
$suite = Test-Suite $Exe
Check 'suite has no failures' $suite.Ok $suite.Detail
if (-not $suite.Ok) { exit 1 }

$errorsTest = & python3 (Join-Path $Repo 'tools\check_scan_errors.py') --exe $Exe 2>&1
$errorsRc = $LASTEXITCODE
$probes = @($errorsTest | Select-String '^PASS ').Count
Check 'denied opens and long scan targets' ($errorsRc -eq 0 -and $probes -ge 15) "probes=$probes rc=$errorsRc"
if ($fail) { $errorsTest | ForEach-Object { Write-Host $_ }; exit 1 }

# The page, measured in a browser: sizes, columns, targets, keyboard, languages.
$ui = & python -X utf8 (Join-Path $Repo 'tools\check_ui.py') --exe $Exe 2>&1
$uiRc = $LASTEXITCODE
Check 'page measured in a browser' ($uiRc -eq 0) (($ui | Select-Object -Last 1) -join '')
if ($uiRc -ne 0) { $ui | Select-Object -Last 25 | ForEach-Object { Write-Host "  $_" }; exit 1 }

$aclTest = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo 'deployment\Elevated-Checks.ps1') -AclSelftest 2>&1
Check 'service ACL acceptance fixtures' ($LASTEXITCODE -eq 0) ($aclTest -join ' ')
if ($fail) { exit 1 }

$benchTest = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo 'scripts\bench-mft.ps1') -Selftest 2>&1
Check 'benchmark evidence fixtures' ($LASTEXITCODE -eq 0 -and $benchTest -contains 'Benchmark fixtures 12 passed') ($benchTest -join ' ')
if ($fail) { exit 1 }

$pinTest = & python3 (Join-Path $Repo 'tools\pin_release.py') --selftest 2>&1
Check 'pin preview leaves documents intact' ($LASTEXITCODE -eq 0) ($pinTest -join ' ')
if ($fail) { exit 1 }

$upTest = & python3 (Join-Path $Repo 'tools\check_setup_upgrade.py') 2>&1
Check 'setup replaces an older version' ($LASTEXITCODE -eq 0) (($upTest | Select-Object -Last 1) -join '')
if ($fail) { $upTest | ForEach-Object { Write-Host "  $_" }; exit 1 }

Step '3/6 stage the installer payload'
$payload = Join-Path $Repo 'build\installer-payload'
New-Item -ItemType Directory -Force -Path $payload | Out-Null
foreach ($f in @('volundex.exe', 'VolundexApp.exe')) { Copy-Item (Join-Path $Repo "build2\$f") (Join-Path $payload $f) -Force }
foreach ($f in @('README.md', 'LICENSE', 'NOTICE')) { Copy-Item (Join-Path $Repo $f) (Join-Path $payload $f) -Force }
Check 'payload exe matches build2' ((Get-FileHash (Join-Path $payload 'volundex.exe')).Hash -eq (Get-FileHash $Exe).Hash) ''

Step '4/6 build both installers (this runs strip-arnomodify and the ARP assertions)'
# Publisher URL (review O55-01): a signed release must not carry the
# github.com/<owner> placeholder in Settings > Apps, the README or SECURITY.md.
$urlOut = & python3 (Join-Path $Repo 'tools\publisher_url.py') --check 2>&1
$urlOk = ($LASTEXITCODE -eq 0)
if ($Sign) {
    $urlOut | ForEach-Object { Write-Host "  $_" }
    Check 'publisher URL set (no <owner> placeholder)' $urlOk 'tools\publisher_url.py --check'
    if (-not $urlOk) { exit 1 }
} elseif (-not $urlOk) {
    Write-Host '  NOTE  publisher URL is still the <owner> placeholder (allowed unsigned; -Sign refuses it)'
}
$biArgs = @{}
if ($Sign) {
    $biArgs.Sign = $true
    $biArgs.SignArgs = $SignArgs
    if ($SignTool) { $biArgs.SignTool = $SignTool }
}
$out = & (Join-Path $Repo 'installer\build-installers.ps1') @biArgs 2>&1
$installersOk = $?
$out | ForEach-Object { Write-Host "  $_" }
Check 'build-installers.ps1 completed without error' $installersOk ''
Check 'MSI written' (Test-Path $Msi) ''
Check 'setup written' (Test-Path $Setup) ''
if ($Sign) {
    # build-installers already ran `signtool verify /pa` on each file; this is
    # the independent read-back through the Windows trust API.
    $helper = Join-Path $Repo 'installer\bin\volundex-path.exe'
    $bad = @()
    foreach ($f in @($Exe, (Join-Path (Split-Path $Exe) 'VolundexApp.exe'), $helper, $Setup, $Msi)) {
        $sig = Get-AuthenticodeSignature -LiteralPath $f
        if ($sig.Status -ne 'Valid') { $bad += "$(Split-Path $f -Leaf)=$($sig.Status)" }
        else { Write-Host ("  signed  {0,-28} {1}" -f (Split-Path $f -Leaf), $sig.SignerCertificate.Subject) }
    }
    Check 'release binaries carry a valid Authenticode signature' ($bad.Count -eq 0) ($bad -join ', ')
    $signedSuite = Test-Suite $Exe
    Check 'signed volundex.exe passes the selftest' $signedSuite.Ok $signedSuite.Detail
}

Step '5/6 regenerate both SBOMs, verify them, re-pin docs and check doc truth'
# The truth gate's measured selftest count must come from the binary this run
# ships (build2), not from build-cli, which this script never rebuilds.
$env:VOLUNDEX_SELFTEST_EXE = $Exe
$sb = Join-Path $Dist 'volundex-1.0.0.sbom.json'
$sbRepo = Join-Path $Repo 'sbom\volundex.cdx.json'
& python3 (Join-Path $Repo 'tools\sbom.py') --out $sb | ForEach-Object { Write-Host "  $_" }
$sbomOut = & python3 (Join-Path $Repo 'tools\sbom.py') --verify 2>&1
$sbomOk = ($LASTEXITCODE -eq 0)   # $? after an assignment is not the exit code
$sbomOut | ForEach-Object { Write-Host "  $_" }
Check 'SBOM verify passed' $sbomOk ''

& python3 (Join-Path $Repo 'tools\sbom.py') --out $sbRepo | ForEach-Object { Write-Host "  $_" }
$repoSbomOut = & python3 (Join-Path $Repo 'tools\sbom.py') --verify $sbRepo 2>&1
$repoSbomOk = ($LASTEXITCODE -eq 0)
$repoSbomOut | ForEach-Object { Write-Host "  $_" }
Check 'repo SBOM regenerated and verified' $repoSbomOk 'sbom\volundex.cdx.json'

$pinOut = & python3 (Join-Path $Repo 'tools\pin_release.py') 2>&1
$pinOk = ($LASTEXITCODE -eq 0)
$pinOut | ForEach-Object { Write-Host "  $_" }
Check 'docs re-pinned to the new artefacts' $pinOk 'tools\pin_release.py'

$truthOut = & python3 (Join-Path $Repo 'tools\check_docs_truth.py') --selftest 2>&1
$truthOk = ($LASTEXITCODE -eq 0)
$truthOut | ForEach-Object { Write-Host "  $_" }
Check 'check_docs_truth --selftest clean' $truthOk ''

$admxOut = & python3 (Join-Path $Repo 'tools\check_admx.py') 2>&1
$admxOk = ($LASTEXITCODE -eq 0)
$admxOut | ForEach-Object { Write-Host "  $_" }
Check 'Group Policy template matches the code' $admxOk 'tools\check_admx.py'

# Pin convergence (R5-01 / R4-03). pin_release.py at step 5 can rewrite the
# repo README after step 4 already packaged the previous copy, so the installed
# README would misstate the payload. If the staged README no longer matches
# the repo README, re-stage, rebuild both installers, regenerate the SBOMs and
# re-pin once, then require the packaged copy to match.
$pkgReadme = Join-Path $Repo 'build\installer-payload\README.md'
$readmeMatch = { (Test-Path $pkgReadme) -and
    ((Get-FileHash -LiteralPath $pkgReadme -Algorithm SHA256).Hash -eq
     (Get-FileHash -LiteralPath (Join-Path $Repo 'README.md') -Algorithm SHA256).Hash) }
if (-not (& $readmeMatch)) {
    Copy-Item -LiteralPath (Join-Path $Repo 'README.md') -Destination $pkgReadme -Force
    $reOut = & (Join-Path $Repo 'installer\build-installers.ps1') @biArgs 2>&1
    $reOk = $?
    $reOut | ForEach-Object { Write-Host "  $_" }
    Check 'installers rebuilt after README re-pin' $reOk ''
    & python3 (Join-Path $Repo 'tools\sbom.py') --out $sb | ForEach-Object { Write-Host "  $_" }
    & python3 (Join-Path $Repo 'tools\sbom.py') --out $sbRepo | ForEach-Object { Write-Host "  $_" }
    $v1 = & python3 (Join-Path $Repo 'tools\sbom.py') --verify 2>&1
    Check 'SBOM verify passed (post-repin)' ($LASTEXITCODE -eq 0) ''
    $v2 = & python3 (Join-Path $Repo 'tools\sbom.py') --verify $sbRepo 2>&1
    Check 'repo SBOM verify passed (post-repin)' ($LASTEXITCODE -eq 0) ''
    $pin2 = & python3 (Join-Path $Repo 'tools\pin_release.py') 2>&1
    Check 'docs re-pinned (post-repin)' ($LASTEXITCODE -eq 0) ''
    $t2 = & python3 (Join-Path $Repo 'tools\check_docs_truth.py') --selftest 2>&1
    Check 'check_docs_truth --selftest clean (post-repin)' ($LASTEXITCODE -eq 0) ''
}
Check 'packaged README matches repo README' (& $readmeMatch) ''

# R6-06: the staged payload is not the shipped article. Open both packages and
# hash the README + volundex.exe they embed (MSI via dark.exe, NSIS via 7z).
$pkgOut = & python3 (Join-Path $Repo 'tools\verify_packaged.py') 2>&1
$pkgOut | ForEach-Object { Write-Host "  $_" }
Check 'packaged README/volundex.exe match the repo' ($LASTEXITCODE -eq 0) ''

Step '6/6 artefact inventory'
foreach ($f in @($Exe, $Msi, $Setup, $sb, $sbRepo)) {
    if (Test-Path $f) {
        $h = (Get-FileHash $f -Algorithm SHA256).Hash
        Write-Host ("  {0,-34} {1,10} bytes  {2}" -f (Split-Path $f -Leaf), (Get-Item $f).Length, $h.Substring(0,16))
    } else { Check "present: $(Split-Path $f -Leaf)" $false $f }
}
$stale = Get-ChildItem $Dist -File | Where-Object { $_.Extension -in '.wixpdb', '.pdb' }
Check 'no build debris in dist/' ($stale.Count -eq 0) (($stale.Name -join ', '))

Write-Host ''
Write-Host ("RESULT " + $pass + " passed, " + $fail + " failed")
Write-Host 'Next: run deployment\Installer-Battery3.ps1 elevated for the live install acceptance.'
exit $(if ($fail -eq 0) { 0 } else { 1 })
