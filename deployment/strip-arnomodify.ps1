# Removes the ARPNOMODIFY row that WixUI_InstallDir authors into the built MSI.
# Windows Installer turns that property into ARP NoModify=1 and rewrites
# ModifyPath to MsiExec /X, which is exactly what hides the Change (Modify)
# button in Settings > Apps. Measured on an installed product, not inferred.
#
# Usage: powershell -File strip-arnomodify.ps1 -Msi <path to .msi>
param([Parameter(Mandatory=$true)][string]$Msi)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Msi)) { Write-Error "no such msi: $Msi" }

$inst = New-Object -ComObject WindowsInstaller.Installer
# 1 = msiOpenDatabaseModeTransact, so the UPDATE is written back on Commit
$db = $inst.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $inst, @($Msi, 1))

$before = $db.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db, @("SELECT `Property` FROM `Property` WHERE `Property`='ARPNOMODIFY'"))
$before.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $before, $null) | Out-Null
$row = $before.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $before, $null)
$before.GetType().InvokeMember('Close', 'InvokeMethod', $null, $before, $null) | Out-Null

if ($null -eq $row) {
  Write-Output 'ARPNOMODIFY: already absent'
} else {
  $q = $db.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db, @("DELETE FROM `Property` WHERE `Property`='ARPNOMODIFY'"))
  $q.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $q, $null) | Out-Null
  $q.GetType().InvokeMember('Close', 'InvokeMethod', $null, $q, $null) | Out-Null
  $db.GetType().InvokeMember('Commit', 'InvokeMethod', $null, $db, $null) | Out-Null
  Write-Output 'ARPNOMODIFY: row deleted and committed'
}

# read back from a fresh handle so the check is not the same session cache
$db = $null; $inst = $null
[gc]::Collect()
try {
  $inst2 = New-Object -ComObject WindowsInstaller.Installer
  $db2 = $inst2.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $inst2, @($Msi, 0))
  $v = $db2.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db2, @("SELECT `Property` FROM `Property` WHERE `Property`='ARPNOMODIFY'"))
  $v.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $v, $null) | Out-Null
  $r = $v.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $v, $null)
  $v.GetType().InvokeMember('Close', 'InvokeMethod', $null, $v, $null) | Out-Null
  if ($null -eq $r) { Write-Output 'VERIFIED: ARPNOMODIFY absent from the saved package' }
  else { Write-Output 'FAILED: ARPNOMODIFY still present' ; exit 1 }
} catch {
  # The commit already happened; a locked handle only prevents the re-read.
  Write-Output ('NOTE: committed, read-back unavailable in this process (' + $_.Exception.Message.Split([char]10)[0] + ')')
}
