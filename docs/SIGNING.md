# Signing a release

An unsigned Volundex works, but Windows SmartScreen warns about it, and many companies block unsigned programs with
AppLocker, App Control for Business or Intune rules. A signed release names your company as the publisher and shows
that nobody changed the files after you built them.

`deployment\Release.ps1 -Sign` signs `volundex.exe`, `VolundexApp.exe`, the MSI and the setup with `signtool`, adds a
time stamp, checks each signature with `signtool verify /pa`, and runs the self-test on the signed `volundex.exe`. It
refuses a password on the command line, because that would end up in a build file.

## Before the first signed release

1. **Set the publisher address** that Windows shows under Apps & features. Until then `-Sign` refuses to start:
   `python tools\publisher_url.py --set https://github.com/OWNER/volundex`
2. **Install `signtool`** on the computer that builds the release: the Windows SDK, part *Signing Tools for Desktop
   Apps*. For Azure Artifact Signing its client tools bring a suitable `signtool` along (below).
3. **Choose one of the three ways below.** All three give the same result for Windows. They differ in price, in what
   your company has to prove and in where the key is kept.

| | Azure Artifact Signing | OV certificate | EV certificate |
|---|---|---|---|
| **Who can get it** | Companies in the USA, Canada, the EU and the UK | Any registered company | Any registered company |
| **What the company provides** | An Azure subscription; identity check of the company by Microsoft | Company registration, address, a phone check by the certificate seller | As OV, plus stricter checks; sometimes a signed letter |
| **Where the key lives** | At Microsoft; nobody can copy it | On a hardware token or in a cloud HSM of the seller | On a hardware token or in a cloud HSM of the seller |
| **SmartScreen** | Warns at first; trust grows with clean installs | The same | The same: an EV certificate no longer skips this |
| **Ongoing** | A monthly fee | A yearly fee | A higher yearly fee |

Prices, availability and checks change: confirm them with the provider before you buy.
[Microsoft's comparison](https://learn.microsoft.com/windows/msix/package/signing-package-overview) is a good start.

## The command for each way

### Azure Artifact Signing (formerly Trusted Signing)

Once: install the client tools, which bring `signtool`, the plug-in and the .NET runtime,
`winget install -e --id Microsoft.Azure.ArtifactSigningClientTools`, and create `metadata.json` with the account name
and certificate profile from the Azure portal. The endpoint must be the one of your account's region:

```json
{
  "Endpoint": "https://<region>.codesigning.azure.net/",
  "CodeSigningAccountName": "<account name>",
  "CertificateProfileName": "<certificate profile name>"
}
```

Sign in with `az login`, or set `AZURE_CLIENT_ID`, `AZURE_TENANT_ID` and `AZURE_CLIENT_SECRET` for a build server.
The signing identity needs the role *Artifact Signing Certificate Profile Signer*. Then:

```powershell
deployment\Release.ps1 -Sign -SignTool 'C:\Program Files (x86)\Microsoft\ArtifactSigningClientTools\bin\signtool.exe' -SignArgs '/fd','SHA256','/tr','http://timestamp.acs.microsoft.com','/td','SHA256','/dlib','C:\Program Files (x86)\Microsoft\ArtifactSigningClientTools\bin\Azure.CodeSigning.Dlib.dll','/dmdf','C:\path\to\metadata.json'
```

These certificates are valid for three days, so the time stamp is not optional: it keeps the signature valid after
that. Instructions: [Set up signing integrations](https://learn.microsoft.com/azure/artifact-signing/how-to-signing-integrations).

### OV or EV certificate

Install the certificate (or plug in the token) so that it shows in the certificate store of the account that builds,
and note its thumbprint. Then, with the time stamp server of your certificate seller:

```powershell
deployment\Release.ps1 -Sign -SignArgs '/fd','SHA256','/tr','http://timestamp.digicert.com','/td','SHA256','/sha1','<thumbprint>'
```

A certificate in a cloud HSM of the seller is used through the seller's own `signtool` plug-in (`/dlib`), as above.

## After signing

- The release run checks every signature and reports the signer. `Get-AuthenticodeSignature` on any of the four files
  shows the same.
- Give the signer's name to whoever manages AppLocker or App Control: a rule on the publisher covers every later version.
- The deployment scripts (`deployment\*.ps1`) are not signed by the release run. Where PowerShell requires signed
  scripts (`AllSigned`), sign them with the same certificate before you hand them out:
  `signtool sign /fd SHA256 /tr <time stamp server> /td SHA256 /sha1 <thumbprint> deployment\*.ps1`
- **Ubuntu:** the `.deb` and the `.tar.gz` are not signed. Publish their SHA-256 from `docs/LINUX.md` next to them; a
  signed apt repository comes later.

## Not tested yet

The signing path has been reviewed, but no release has been signed yet: there is no certificate, and this build
computer has no `signtool`. The first signed release run is the real test. Check its output and one signed file
(`signtool verify /pa /v`) before you hand anything out.
