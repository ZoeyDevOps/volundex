# Test report — Volundex 1.0.0

What we tested on the files that will become version 1.0.0, what came out, and what is not tested yet. To repeat it, see
[Test it yourself](../TEST-PLAN.md).

**The files are not signed yet.** They are built by the public [release workflow](../.github/workflows/release.yml), not on somebody's PC.

The results and file hashes appear here after the next hosted run.

## Updating from one version to the next

Tried on one Windows 11 PC, with version 1.0.0 and a test build called 1.0.1.

| Installed | You start | What happens |
|---|---|---|
| 1.0.0 MSI | 1.0.1 MSI | It updates. One entry stays, for the new version. |
| 1.0.0 setup | 1.0.1 setup | It updates. One entry stays, for the new version. |
| 1.0.0 MSI | 1.0.1 setup | It refuses (code 1638) and changes nothing. |
| 1.0.0 setup | 1.0.1 MSI | It refuses (code 1603) and changes nothing. |

So stay with the kind of installer you started with.

## Not tested yet

| What | Why it matters |
|---|---|
| Signed files | Without a signature, Windows SmartScreen and App Control may stop the program |
| Intune and the Company Portal with real, managed computers | The scripts and commands are tested, the service itself is not |
| A person with a screen reader | See [Accessibility](ACCESSIBILITY.md) |
| Windows on ARM, Windows Server, disks with other cluster sizes than 4 KB for the fast scan | Volundex may work there; we have not seen it |
| A test by an outside party | All of this is our own work |
