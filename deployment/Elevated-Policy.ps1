#Requires -Version 5.1
<#
.SYNOPSIS
    Proves that every setting of the Group Policy template takes effect in Volundex.

.DESCRIPTION
    Writes, for each policy in deployment\policy\Volundex.admx, the registry value
    that Windows writes when the policy is enabled, and reads the result back
    with `volundex settings show --json`. The values go to a test key under HKCU,
    never to HKLM\SOFTWARE\Policies; Volundex reads that key only because the
    process is elevated (VOLUNDEX_POLICY_REGISTRY, see docs\POLICY.md). The test
    key is removed at the end.
#>
param([string]$Exe = (Join-Path $PSScriptRoot '..\build2\volundex.exe'),
      [string]$Admx = (Join-Path $PSScriptRoot 'policy\Volundex.admx'))
$ErrorActionPreference = 'Stop'
$pass = 0; $fail = 0
function Check($n, $ok, $d) { if ($ok) { $script:pass++; "PASS  $n  $d" } else { $script:fail++; "FAIL  $n  $d" } }
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { 'This script needs an elevated PowerShell.'; exit 2 }
"PACKAGE-HEADER utc=$((Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))"
"PACKAGE-HEADER volundex.exe sha256=$((Get-FileHash $Exe).Hash.ToLower()) bytes=$((Get-Item $Exe).Length)"

$sample = @{ threads = 3; 'max-depth' = 12; 'schedule-minutes' = 720; 'only-ext' = 'jpg,png'; 'only-newer' = '30d'
             'only-owner' = 'DOMAIN\someone'; exclude = @('*\node_modules\*', '*\Temp\*') }
$key = 'HKCU:\Software\VolundexPolicyTemplateTest'
[xml]$x = Get-Content -LiteralPath $Admx -Raw
$old = $env:VOLUNDEX_POLICY_REGISTRY
try {
    foreach ($p in $x.policyDefinitions.policies.policy) {
        Remove-Item $key -Recurse -Force -ErrorAction SilentlyContinue
        New-Item $key -Force | Out-Null
        if ($p.valueName) {
            $name = $p.valueName; $want = 'true'
            New-ItemProperty $key -Name $name -PropertyType DWord -Value ([int]$p.enabledValue.decimal.value) | Out-Null
        } else {
            $e = $p.elements.ChildNodes | Where-Object { $_.NodeType -eq 'Element' } | Select-Object -First 1
            $name = $e.valueName
            switch ($e.LocalName) {
                'decimal'   { $want = "$($sample[$name])"; New-ItemProperty $key -Name $name -PropertyType DWord -Value $sample[$name] | Out-Null }
                'text'      { $want = $sample[$name]; New-ItemProperty $key -Name $name -PropertyType String -Value $want | Out-Null }
                'multiText' { $want = $sample[$name][0]; New-ItemProperty $key -Name $name -PropertyType MultiString -Value $sample[$name] | Out-Null }
                'enum'      { $want = @($e.item)[-1].value.string; New-ItemProperty $key -Name $name -PropertyType String -Value $want | Out-Null }
            }
        }
        $env:VOLUNDEX_POLICY_REGISTRY = 'HKCU\Software\VolundexPolicyTemplateTest'
        $out = & $Exe settings show --json 2>&1 | Out-String
        $rc = $LASTEXITCODE
        $env:VOLUNDEX_POLICY_REGISTRY = $old
        $row = $null
        try { $j = $out | ConvertFrom-Json; $rows = if ($j -is [array]) { $j } elseif ($j.settings) { $j.settings } elseif ($j.keys) { $j.keys } else { $j }; $row = $rows | Where-Object { $_.key -eq $name } } catch { }
        $value = if ($row) { ($row.value | Out-String).Trim() } else { $out.Trim() }
        Check $p.name ($rc -eq 0 -and $row -and $row.source -eq 'policy' -and $value -like "*$([Management.Automation.WildcardPattern]::Escape($want))*") "$name = $value (source: $($row.source))"
    }
} finally {
    $env:VOLUNDEX_POLICY_REGISTRY = $old
    Remove-Item $key -Recurse -Force -ErrorAction SilentlyContinue
}
"RESULT $pass passed, $fail failed"
exit [int]($fail -gt 0)
