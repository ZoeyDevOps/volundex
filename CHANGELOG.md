# Changelog

What is new in Volundex, newest first. The layout follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the
numbers follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

Everything below is ready for the first public version, 1.0.0.

### Look at your disk

- Five pictures of the same scan: rings, blocks, 3D blocks, cushion and pie.
- Folders and sizes fill in while the scan is still running.
- Views for file types, owners, ages, the biggest files, double files and what changed.
- An age strip that shows what nobody has touched for years.
- Light and dark, in English, Dutch, German, French and Spanish.

### Scan

- Reads a whole NTFS drive from its index when you are administrator, and folder by folder when you are not.
- Counts a file with several names (hard links) once.
- Says which folders it could not open, and counts them apart from other errors.
- Handles paths longer than 259 characters, and folder lists from a file.
- Can scan a shadow copy and a VHD or VHDX image.
- `volundex refresh` brings a saved scan of a drive up to date from the change journal of Windows, and gives the same
  result as a new scan.

### Work with the results

- Search by name, size, date, type, owner and text inside files. Save a search as a template.
- Save a scan and compare it with a later one, down to single files.
- Export to CSV, JSON, HTML, PDF, XLSX, XLS, XML, SQLite, text and RTF.
- A command line for everything, a local web API, and Prometheus metrics.

### For companies

- MSI and setup for silent installation, with scripts for Microsoft Intune and Configuration Manager.
- A Group Policy template with 12 settings that users cannot loosen.
- Scheduled scans, an optional Windows service, an audit log and Windows Event Log messages.
- A parts list (SBOM) in CycloneDX, and builds that anyone can repeat byte for byte.

### Safety

- Volundex only reads. It has no function to delete, move or rename what it scans.
- No account, tracking, update check or other traffic to the internet.
- The local web API asks for an access token and listens on your own computer only.
- The sign-in link that `volundex serve` shows works once, for ten minutes. After that you enter the access token in the
  page. When the output goes to a file, neither the link nor the token is written.
- `--token-file` reads a token from a file, so that it is not on the command line.
- The audit log records every sign-in.
- Every file format that Volundex reads is tested with damaged input at every change, and disk images at every release.
- No search pattern can block it. Regular expressions have their own matcher, whose work grows with the text and not faster.

### Linux

- The program, the page and the web API also run on Ubuntu and Debian, as a `.deb` or a `.tar.gz`.
- The systemd service keeps its token in a file that only it can read, not in the journal.

[Unreleased]: https://github.com/ZoeyDevOps/volundex/commits/main
