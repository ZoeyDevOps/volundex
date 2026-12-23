# Why Volundex

One page for the person who decides.

**The problem.** Full disks cost time: slow computers, failed updates, calls to the help desk. Someone has to find out what takes the
space, on one computer or on thousands.

**What Volundex does.** It shows what fills a disk, in seconds. A scan only reads, so it cannot make things worse. It sends nothing
anywhere. And it is free, for one computer and for all of them.

## The short comparison

| | Volundex | TreeSize Professional |
|---|---|---|
| Full `C:` scan in [our test](COMPARISON.md#speed-measured) | 2.8 s | 44.4 s |
| Price | Free | From €41 per user a year |
| Size | One file of 6 MB | An installed application of 77 MB |
| Can delete files | Only an administrator, in a mode that is off by default and that you can forbid | Yes |
| Web API and Prometheus metrics | Yes | No |
| Open source | Yes, Apache 2.0 | No |
| Cloud storage such as SharePoint and S3 | No | Yes |

TreeSize is a good program with more functions. If you need cloud storage, moving files or automatic clean-up, it is the
better choice. The [full comparison](COMPARISON.md) also has WizTree and WinDirStat, and the rows we lose.

## For your endpoint team

- An MSI and a setup, both silent and for the whole computer, with [Intune scripts and detection](ENTERPRISE-DEPLOYMENT.md).
- One [Group Policy template](POLICY.md) with 14 settings that a user cannot loosen. One switches deleting off for everyone.
- Exit codes that say enough: `0` within the limit, `2` over it, `1` when the scan failed.
- You decide when it is updated. Volundex never updates itself.
- Nothing stays behind in the background: no service, driver or start-up item, unless you choose the service.

## For your security team

- It listens on the computer itself only, and asks for a sign-in.
- Deleting is off until an administrator turns it on, asks every time, and uses the Recycle Bin first. [What it refuses](DELETE.md).
- It holds no code for a web connection. [Check that in one minute](SECURITY-POSTURE.md#8-check-it-yourself).
- Anyone can build the same file and compare it, [byte for byte](REPRODUCIBLE-BUILDS.md).
- There is a [parts list](../sbom/volundex.cdx.json), a [threat model](THREAT-MODEL.md) and a [mapping to ISO 27001](COMPLIANCE.md).

## What is not there yet

- **The files are not signed.** Allow them by hash, or sign them with your own certificate.
- **No outside party has tested it.**
- **No large rollout yet.** Installing, updating and removing are tested on one computer. Start with a pilot group.
- **No test with a screen reader** by a person.
- **No version for ARM64 or Mac.**

## A sensible start

1. Try it on your own computer: scan `C:` and look.
2. Let your security team go through the [check list](SECURITY-POSTURE.md#8-check-it-yourself).
3. Roll it out to ten computers with Intune, then to a hundred.
4. Use the weekly scan with a limit, so that you hear about a full disk before the user does.
