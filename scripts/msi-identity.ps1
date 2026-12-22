#Requires -Version 5.1
<#
.SYNOPSIS
    Prints the MSI identity GUIDs for a Volundex version.

.DESCRIPTION
    Two GUIDs decide how Windows Installer identifies the package, and they
    follow opposite rules (internal audit B4):

      UpgradeCode  One per product, for life. It is how a newer MSI finds and
                   removes the older one. Changing it makes two packages
                   unrelated, so an upgrade installs side by side and leaves a
                   stale exe and a second Settings > Apps entry behind.

      ProductCode  One per released version, stable for that version. A rebuild
                   of 1.0.0 keeps it, so a repair or a re-push from Intune is
                   seen as the same product; 1.0.1 must get a new one or
                   MajorUpgrade treats the new package as the old one.

    ProductCode is derived, not invented: UUIDv5 (RFC 4122, SHA-1) over the DNS
    namespace and the string "dendro.peruser.x64:<version>". That makes it
    reproducible on any machine, reviewable in a diff, and impossible to
    hand-edit into a collision.

    This script only prints. Paste the ProductCode into installer\Product.wxs.

.PARAMETER Version
    Product version, x.y.z. Default: read from src\volundex_version.h, which is
    the single version source for the whole product.

.EXAMPLE
    .\scripts\msi-identity.ps1

.EXAMPLE
    .\scripts\msi-identity.ps1 -Version 1.0.1
#>
[CmdletBinding()]
param(
    [string]$Version = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# RFC 4122 DNS namespace. Do not change: every derived ProductCode depends on it.
$DnsNamespace = '6ba7b810-9dad-11d1-80b4-00c04fd430c8'

# Pinned for the life of the product. See installer\Product.wxs.
$UpgradeCode = 'F707E891-D18F-4C33-803E-E0BF16A31C2E'

$RepoRoot = Split-Path -Parent $PSScriptRoot

function New-UuidV5 {
    param([string]$Namespace, [string]$Name)
    $bytes = ([guid]$Namespace).ToByteArray()   # GUID layout: first 3 fields little-endian
    [array]::Reverse($bytes, 0, 4)
    [array]::Reverse($bytes, 4, 2)
    [array]::Reverse($bytes, 6, 2)              # -> RFC 4122 network order

    $sha1 = [Security.Cryptography.SHA1]::Create()
    try {
        $hash = $sha1.ComputeHash([byte[]]($bytes + [Text.Encoding]::UTF8.GetBytes($Name)))
    } finally {
        $sha1.Dispose()
    }

    $out = New-Object byte[] 16
    [array]::Copy($hash, $out, 16)
    $out[6] = [byte](($out[6] -band 0x0F) -bor 0x50)   # version 5
    $out[8] = [byte](($out[8] -band 0x3F) -bor 0x80)   # RFC 4122 variant

    [array]::Reverse($out, 0, 4)                # back to GUID layout
    [array]::Reverse($out, 4, 2)
    [array]::Reverse($out, 6, 2)
    return ([guid]::new($out)).ToString().ToUpperInvariant()
}

if ([string]::IsNullOrWhiteSpace($Version)) {
    $header = Join-Path $RepoRoot 'src\volundex_version.h'
    if (-not (Test-Path -LiteralPath $header)) {
        throw "src\volundex_version.h not found; pass -Version x.y.z."
    }
    $parts = @{}
    foreach ($line in Get-Content -LiteralPath $header) {
        if ($line -match '#define\s+VOLUNDEX_VERSION_(MAJOR|MINOR|PATCH)\s+(\d+)') {
            $parts[$Matches[1]] = $Matches[2]
        }
    }
    if (-not ($parts.ContainsKey('MAJOR') -and $parts.ContainsKey('MINOR') -and $parts.ContainsKey('PATCH'))) {
        throw "could not read the version from $header."
    }
    $Version = "$($parts['MAJOR']).$($parts['MINOR']).$($parts['PATCH'])"
}

if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    throw "version '$Version' is not a plain x.y.z."
}

$name = "dendro.peruser.x64:$Version"
$productCode = New-UuidV5 -Namespace $DnsNamespace -Name $name

Write-Host ''
Write-Host "Volundex $Version - MSI identity"
Write-Host ''
Write-Host "  ProductCode  {$productCode}"
Write-Host "               uuid5(dns, `"$name`")"
Write-Host "  UpgradeCode  {$UpgradeCode}"
Write-Host '               fixed for the life of the product - never change it'
Write-Host ''
Write-Host '  Paste the ProductCode into installer\Product.wxs (<Product Id="...">).'
Write-Host '  Bumping the version means a new ProductCode; reusing the old one makes'
Write-Host '  MajorUpgrade treat the new package as a downgrade/repair of the old.'
Write-Host '  Leave the UpgradeCode alone or upgrades install side by side.'
Write-Host ''
