See what fills your disk. Fast, free and open source.

### Which file do I need?

| You want to… | Download |
|---|---|
| install Volundex on your own PC | `volundex-setup-VERSION.exe` |
| roll it out with Intune or Group Policy | `volundex-VERSION.msi` |
| use it without installing | `volundex-VERSION-win-x64.zip` |

### Good to know

- **Windows may ask if you trust it.** These files are not signed yet, so Windows does not know them. Check your download first, as shown below.
- **It only reads.** Volundex never deletes, moves or changes your files.

### Check your download

```powershell
Get-FileHash .\volundex-setup-VERSION.exe
```

The code must be the same as the one for that file in `SHA256SUMS`. `volundex-VERSION.cdx.json` lists every part inside (SBOM).
