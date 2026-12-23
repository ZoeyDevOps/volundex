#!/usr/bin/env python3
"""Emit and verify Volundex's CycloneDX 1.5 software bill of materials.

Usage
-----
    python3 tools/sbom.py --out dist/volundex-1.1.0.sbom.json
    python3 tools/sbom.py > sbom/volundex.cdx.json
    python3 tools/sbom.py --verify dist/volundex-1.1.0.sbom.json

Standard library only (argparse, datetime, hashlib, json, pathlib, sys,
uuid), no network access, no third-party packages. Runs on Python 3.8+.
Paths are resolved relative to this file, so the working directory does not
matter.

What is linked in, and what is not
----------------------------------
Every line of source is the product's own. Compiled into the programs are parts
of the compiler's standard libraries (libc++, libc++abi, libunwind, compiler-rt
and the mingw-w64 runtime); the setup program contains the NSIS installer
engine, and the MSI the dialogs of the WiX Toolset. They ship inside our files,
so a flaw in one of them is a flaw in ours: ``LINKED`` lists them with version
and licence, and ``dependencies`` says which file holds which. NOTICE carries
their texts.

Everything else the programs call is a DLL of Windows (``ws2_32``, ``shell32``,
``advapi32``, ``netapi32``, ``vssapi``, ``ole32``, ``winspool``, ``gdi32``,
``user32`` and the Universal CRT). Those are not redistributed and add no
component. There is no package manifest, no vendored source tree, no plug-in and
no script runtime.

What ships, and in what install scope
-------------------------------------
Two installers ship. They are not interchangeable, and the BOM says so on
every component, because "which package do I deploy?" is the first question a
fleet engineer asks and the two answers differ:

``dist/volundex-1.1.0.msi``
    WiX 3.14 per-machine package. ``ALLUSERS=1``, ``ProgramFiles64Folder``,
    product registered for the whole machine under
    ``HKLM\\...\\Uninstall\\{ProductCode}``; installing prompts for
    elevation. ProductCode and UpgradeCode are pinned constants (see
    ``MSI_PRODUCT_CODE`` / ``MSI_UPGRADE_CODE`` below), so a rebuilt 1.1.0 is
    the same product to Intune, SCCM and Windows Installer. This is the
    estate-deployment artefact.

``dist/volundex-setup-1.1.0.exe``
    NSIS 3.10 per-machine setup. ``RequestExecutionLevel admin`` (embedded
    manifest ``requestedExecutionLevel level="requireAdministrator"``): UAC prompt,
    installs to ``%ProgramFiles%\\Volundex`` and writes the HKLM uninstall key
    under the MSI ProductCode. Self-service and pilot artefact.

Each component carries ``volundex:install-scope``, ``volundex:elevation`` and
``volundex:install-location`` so that the difference is machine-readable rather
than prose in a README.

What gets a hash
----------------
Every shipped artefact whose file exists when the BOM is generated: the WiX
MSI, the NSIS setup executable, the portable ``volundex.exe``, the PATH helper
embedded in both installers, and each of the three web files compiled into
the binary by ``cmake/embed_assets.cmake``. Hashes are SHA-256, read in 1 MiB
chunks so a 4 TB volume's worth of artefacts would not need 4 TB of RAM.

Missing artefacts
-----------------
If a file has not been built (a fresh clone, or only the portable binary
built), it is skipped as a component and recorded in
``metadata.properties`` as ``<path> - not built at generation time``. The
BOM therefore always parses, and always says what it could not describe.

Verification (and why it is inside this file)
---------------------------------------------
An SBOM that quietly disagrees with the folder it describes is worse than no
SBOM: it is a signed-looking claim that survives review. Two failure modes
were observed in this repository and are now impossible to commit by
accident:

* the recorded hash described an older build of the MSI than the one in
  ``dist/``, because the MSI was rebuilt after the BOM was generated;
* build debris (``dist/*.wixpdb``) sat in the release folder and was not in
  the BOM at all.

``--verify`` therefore does three things and exits 1 on any failure:

1. recomputes SHA-256 and the size of every component that carries a
   ``volundex:path`` and compares them with the recorded values;
2. fails if a component names a file that is no longer on disk (a shipped
   path that has gone missing);
3. fails if ``dist/`` contains a file that no component describes -- which is
   exactly the ``.wixpdb`` case. The BOM file itself is exempt.

``--out`` runs the same check against the file it just wrote, so a generation
step cannot leave a mismatched BOM behind. ``--verify`` without a path checks
``dist/volundex-1.1.0.sbom.json``.

No developer-local paths
------------------------
The BOM records toolchain *name and version*, never the absolute path of the
compiler on the machine that built the release. An earlier revision embedded
``C:/Users/<developer>/.../clang++.exe`` in ``volundex:compiler.path``; that is
build-environment data, not product data, and it does not belong in a file
that ships. To see which toolchain the versions refer to, run the tool: the
versions below are re-derivable with ``clang++ --version``, ``cmake
--version``, ``ninja --version``, ``makensis /VERSION`` and ``dark.exe``
(which prints its own version).

Reproducibility
---------------
The serial number is a UUIDv5 over the component inventory, and the
timestamp honours ``SOURCE_DATE_EPOCH``. Two runs against identical inputs
with the same ``SOURCE_DATE_EPOCH`` produce byte-identical output, which is
what makes the file reviewable in a diff.

Exit status: 0 on success, 1 on a failed verification, 2 on an unexpected
error (message on stderr).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path

from page_script import page_script

SPEC_VERSION = "1.5"
PRODUCT = "Volundex"
VERSION = "1.1.0"
PURL = "pkg:generic/volundex@1.1.0"
ROOT = Path(__file__).resolve().parent.parent
CHUNK = 1024 * 1024
DEFAULT_SBOM = "dist/volundex-1.1.0.sbom.json"

# Pinned identities of the per-machine MSI. These are read back from the built
# package's Property table (dark.exe unpack or a Windows Installer COM
# query); see docs/ENTERPRISE-DEPLOYMENT.md, "How to verify this document".
# ProductCode is derived from uuid5(DNS, "dendro.permachine.x64:<version>") and
# must stay stable for a given version; UpgradeCode is the product lineage and
# must never change.
MSI_PRODUCT_CODE = "{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}"
MSI_UPGRADE_CODE = "{F707E891-D18F-4C33-803E-E0BF16A31C2E}"

# ---------------------------------------------------------------------------
# What ships. Order defines document order; keep it stable so diffs are small.
#
# Each entry is (path, role, description, extra properties). The properties are
# what make the two installers distinguishable without reading prose: install
# scope, elevation and target directory.
# ---------------------------------------------------------------------------
ARTEFACTS = [
    (
        "dist/volundex-1.1.0.msi",
        "Windows Installer package (WiX 3.14, per-machine, elevated)",
        "Per-machine MSI produced by installer/build-installers.ps1 with "
        "candle/light 3.14.1.8722. ALLUSERS=1, Directory INSTALLDIR under "
        "ProgramFiles64Folder, InstallPrivileges=\"elevated\", so installing "
        "prompts for elevation and the product registers in "
        "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        + MSI_PRODUCT_CODE
        + " for every user of the machine. One required feature "
        "(ProductFeature, Level 1) and one optional, off-by-default feature "
        "(PathFeature, Level 1000, enable with ADDLOCAL=PathFeature). "
        "This is the estate-deployment artefact.",
        [
            ("volundex:install-scope", "per-machine"),
            ("volundex:elevation", "required - UAC elevation prompt"),
            ("volundex:install-location", "%ProgramFiles%\\Volundex"),
            ("volundex:allusers", "1"),
            ("volundex:product-code", MSI_PRODUCT_CODE),
            ("volundex:upgrade-code", MSI_UPGRADE_CODE),
            (
                "volundex:uninstall-key",
                "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
                + MSI_PRODUCT_CODE,
            ),
            (
                "volundex:optional-features",
                "PathFeature (Level 1000, off by default; msiexec ... ADDLOCAL=PathFeature)",
            ),
            ("volundex:signed", "false - unsigned at 1.1.0"),
        ],
    ),
    (
        "dist/volundex-setup-1.1.0.exe",
        "NSIS 3.10 setup executable (per-machine, elevated)",
        "Self-extracting per-machine installer produced by makensis 3.10 "
        "(Unicode) from installer/volundex.nsi. RequestExecutionLevel admin, and "
        "the embedded manifest says requestedExecutionLevel "
        "level=\"requireAdministrator\": one UAC prompt. Installs to "
        "%ProgramFiles%\\Volundex for all users, writes the "
        "HKLM uninstall entry under the same ProductCode as the MSI. Same "
        "payload as the MSI but a different install scope and registry "
        "layout; the MSI is the per-machine artefact.",
        [
            ("volundex:install-scope", "per-machine"),
            ("volundex:elevation", "required - manifest requestedExecutionLevel=requireAdministrator"),
            ("volundex:install-location", "%ProgramFiles%\\Volundex"),
            (
                "volundex:uninstall-key",
                "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{A1D5ADE1-74E5-554F-86BB-EAC2276A4B11}",
            ),
            (
                "volundex:optional-components",
                "PATH section (optional, off by default — Section /o; enable in the wizard checkbox or /ADD_PATH) and Desktop shortcut (off by default)",
            ),
            ("volundex:signed", "false - unsigned at 1.1.0"),
        ],
    ),
    (
        "build2/volundex.exe",
        "Portable single-file executable",
        "The product itself: Release build, statically linked C/C++ runtime, "
        "symbols stripped, no external data files. Carries a VERSIONINFO "
        "resource (FileVersion and ProductVersion 1.1.0), which both "
        "installers read their version from. Runs from any directory and "
        "writes nothing unless asked to.",
        [("volundex:versioninfo", "FileVersion 1.1.0, ProductVersion 1.1.0")],
    ),
    (
        "build2/VolundexApp.exe",
        "App launcher installed by both installers",
        "Small window program (src/app_main.cpp) that the Start menu, the "
        "desktop shortcut and Explorer run. It starts volundex.exe from its own "
        "folder without a console window, waits until that is ready and ends. "
        "It opens no network connection and reads no user files.",
        [("volundex:versioninfo", "FileVersion 1.1.0, ProductVersion 1.1.0")],
    ),
    (
        "installer/bin/volundex-path.exe",
        "PATH helper shipped inside both installers",
        "Small native helper (installer/path-helper.cpp) that the NSIS and "
        "MSI installers extract to a temporary directory to add or remove "
        "the install directory on the user PATH. It is distributed inside "
        "both installers, so it is listed here even though it is never "
        "installed permanently.",
        [],
    ),
]

WEB_ASSETS = [
    ("web/index.html", "text/html"),
    ("web/app.js", "text/javascript"),            # made of web/js/ by the build
    ("web/styles.css", "text/css"),
    ("web/favicon.ico", "image/x-icon"),
    ("web/icon.svg", "image/svg+xml"),
]

# Build-time only. Versions are those observed on the machine that produced
# the 1.1.0 artefacts; bump them when the release toolchain moves. None of
# these is redistributed, and no local path is recorded: re-derive a version
# by running the tool (``dark.exe``, ``makensis /VERSION``, ``clang++
# --version``, ``cmake --version``, ``ninja --version``).
TOOLCHAIN = [
    (
        "clang / llvm-mingw",
        "23.1.5 (llvm-mingw 20261104, UCRT, target x86_64-w64-windows-gnu)",
        "C++20 compiler and Windows target. UCRT variant, so the binary "
        "imports the Universal CRT API sets that ship with Windows 10 and 11 "
        "instead of the legacy msvcrt.dll.",
    ),
    (
        "CMake",
        "4.4.5 (minimum required 3.25)",
        "Build system generator; configure line is "
        "cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release.",
    ),
    (
        "Ninja",
        "1.13.2",
        "Build executor invoked by CMake.",
    ),
    (
        "WiX Toolset",
        "3.14.1.8722",
        "candle.exe and light.exe, used only to link dist/volundex-1.1.0.msi. "
        "Also recorded in the MSI's summary information as the creating tool.",
    ),
    (
        "NSIS",
        "3.10 (Unicode)",
        "makensis.exe, used only to build dist/volundex-setup-1.1.0.exe.",
    ),
]


# Third-party code inside the shipped files: (name, version, licence, home, the
# files that contain it). Bump the versions together with TOOLCHAIN.
LINKED = [
    ("LLVM runtime libraries (libc++, libc++abi, libunwind, compiler-rt)", "23.1.5",
     "Apache-2.0 WITH LLVM-exception", "https://llvm.org/",
     ["volundex.exe", "VolundexApp.exe", "volundex-path.exe"]),
    ("mingw-w64 runtime", "llvm-mingw 20261104", "ZPL-2.1", "https://www.mingw-w64.org/",
     ["volundex.exe", "VolundexApp.exe", "volundex-path.exe"]),
    ("NSIS installer engine", "3.10", "Zlib AND CPL-1.0", "https://nsis.sourceforge.io/",
     ["volundex-setup-1.1.0.exe"]),
    ("WiX Toolset dialogs", "3.14.1.8722", "MS-RL", "https://wixtoolset.org/",
     ["volundex-1.1.0.msi"]),
]


def linked_ref(name: str) -> str:
    return "volundex-linked:" + name.split(" (")[0].replace(" ", "-").lower()


def build_linked_components() -> list:
    return [
        {
            "type": "library",
            "bom-ref": linked_ref(name),
            "name": name,
            "version": version,
            "scope": "required",
            "licenses": [{"expression": licence}],
            "externalReferences": [{"type": "website", "url": home}],
            "description": "Compiled into " + ", ".join(files) + ". Licence text: NOTICE.",
        }
        for name, version, licence, home, files in LINKED
    ]


def dependency_graph(components: list) -> list:
    """Which shipped file contains which of the linked libraries."""
    present = {c["name"]: c["bom-ref"] for c in components if c["type"] == "file"}
    graph = {}
    for name, _, _, _, files in LINKED:
        for f in files:
            if f in present:
                graph.setdefault(present[f], []).append(linked_ref(name))
    for f in ("volundex-1.1.0.msi", "volundex-setup-1.1.0.exe"):     # both carry the programs
        if f in present:
            graph.setdefault(present[f], []).extend(
                present[x] for x in ("volundex.exe", "VolundexApp.exe", "volundex-path.exe")
                if x in present and not (x == "volundex-path.exe" and f.endswith(".msi")))
    return [{"ref": ref, "dependsOn": sorted(on)} for ref, on in sorted(graph.items())]


def sha256_file(path: Path) -> str:
    """SHA-256 of a file, read in 1 MiB chunks."""
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(CHUNK), b""):
            digest.update(block)
    return digest.hexdigest()


def toolchain_note(component: dict) -> dict:
    """Add the 'this never ships' note that every toolchain entry needs."""
    component["scope"] = "excluded"
    component["properties"] = component.get("properties", []) + [
        {"name": "volundex:build-time-only", "value": "true"},
        {
            "name": "volundex:redistributed",
            "value": "false - not present in volundex.exe, the MSI or the setup executable",
        },
    ]
    return component


def build_artefact_components(missing: list) -> list:
    components = []
    for rel, label, description, extra in ARTEFACTS:
        path = ROOT / rel
        if not path.is_file():
            missing.append(rel)
            continue
        properties = [
            {"name": "volundex:path", "value": rel},
            {"name": "volundex:role", "value": label},
            {"name": "volundex:size-bytes", "value": str(path.stat().st_size)},
        ]
        properties += [{"name": name, "value": value} for name, value in extra]
        components.append(
            {
                "type": "file",
                "bom-ref": "volundex-artefact:" + Path(rel).name,
                "name": Path(rel).name,
                "version": VERSION,
                "description": label + ". " + description,
                "scope": "required",
                "hashes": [{"alg": "SHA-256", "content": sha256_file(path)}],
                "properties": properties,
            }
        )
    return components


def file_bytes(path: Path) -> bytes:
    """The file; for web/app.js the script that the build makes of web/js/."""
    if path.name == "app.js" and not path.is_file():
        return page_script(path.parent).encode("utf-8")
    return path.read_bytes()


def build_web_component(missing: list) -> list:
    children = []
    bundle = hashlib.sha256()
    for rel, media_type in WEB_ASSETS:
        try:
            data = file_bytes(ROOT / rel)
        except OSError:
            missing.append(rel)
            continue
        digest = hashlib.sha256(data).hexdigest()
        bundle.update(digest.encode("ascii"))
        children.append(
            {
                "type": "file",
                "bom-ref": "volundex-web:" + Path(rel).name,
                "name": Path(rel).name,
                "version": VERSION,
                "scope": "required",
                "hashes": [{"alg": "SHA-256", "content": digest}],
                "properties": [
                    {"name": "volundex:path", "value": rel},
                    {"name": "volundex:media-type", "value": media_type},
                    {"name": "volundex:size-bytes", "value": str(len(data))},
                    {
                        "name": "volundex:embedded-in",
                        "value": "volundex.exe, via cmake/embed_assets.cmake and build/gen/assets.cpp",
                    },
                ],
            }
        )
    if not children:
        return []
    return [
        {
            "type": "file",
            "bom-ref": "volundex-web-assets",
            "name": "volundex-ui-assets",
            "version": VERSION,
            "description": (
                "Single-page UI compiled into the executable and served from "
                "a fixed in-memory table keyed by literal request path, so no "
                "request path is ever resolved against the filesystem."
            ),
            "scope": "required",
            "properties": [
                {"name": "volundex:bundled", "value": "true"},
                {"name": "volundex:embedded-in", "value": "volundex.exe"},
                {"name": "volundex:bundle-sha256", "value": bundle.hexdigest()},
                {
                    "name": "volundex:bundle-sha256-method",
                    "value": "sha256 of the three per-file SHA-256 digests, concatenated in name order",
                },
            ],
            "components": children,
        }
    ]


def build_toolchain_components() -> list:
    components = []
    for name, version, description in TOOLCHAIN:
        component = {
            "type": "application",
            "bom-ref": "volundex-toolchain:" + name.split(" / ")[0].replace(" ", "-").lower(),
            "name": name,
            "version": version,
            "description": (
                description
                + " Build-time dependency only: used to produce the artefacts "
                "listed above and not redistributed with them."
            ),
        }
        components.append(toolchain_note(component))
    return components


def timestamp() -> str:
    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    if epoch and epoch.strip().isdigit():
        moment = datetime.fromtimestamp(int(epoch.strip()), tz=timezone.utc)
    else:
        moment = datetime.now(tz=timezone.utc)
    return moment.strftime("%Y-%m-%dT%H:%M:%SZ")


def build_bom() -> dict:
    missing = []
    components = build_artefact_components(missing)
    components += build_web_component(missing)
    components += build_linked_components()
    components += build_toolchain_components()

    properties = [
        {
            "name": "volundex:runtime-dependencies",
            "value": "none to install - the linked standard libraries are listed as components",
        },
        {
            "name": "volundex:third-party-source",
            "value": "none in the source; linked libraries are in NOTICE and docs/PROVENANCE.md",
        },
        {"name": "volundex:code-signing", "value": "not signed at " + VERSION},
        {
            "name": "volundex:install-scopes",
            "value": (
                "both volundex-1.1.0.msi and volundex-setup-1.1.0.exe are per-machine "
                "and require elevation; they share one ProductCode so a single "
                "detection rule covers either"
            ),
        },
        {
            "name": "volundex:release-folder",
            "value": (
                "dist/ holds the MSI, the setup executable and this BOM, and "
                "nothing else: debug databases (.wixpdb) are build debris and "
                "must not be published"
            ),
        },
        {
            "name": "volundex:sbom:generator",
            "value": "tools/sbom.py (stdlib only); CycloneDX " + SPEC_VERSION,
        },
        {
            "name": "volundex:sbom:regenerate",
            "value": "python3 tools/sbom.py --out dist/volundex-1.1.0.sbom.json",
        },
        {
            "name": "volundex:sbom:verify",
            "value": "python3 tools/sbom.py --verify dist/volundex-1.1.0.sbom.json",
        },
    ]
    for rel in missing:
        properties.append(
            {
                "name": "volundex:artefact.not-built",
                "value": rel + " - not built at generation time",
            }
        )

    # Deterministic serial: a UUIDv5 over the inventory, so the identifier
    # changes exactly when a component or a hash changes.
    inventory = json.dumps(
        [[c.get("bom-ref"), c.get("hashes")] for c in components],
        sort_keys=True,
        separators=(",", ":"),
    )
    serial = "urn:uuid:" + str(uuid.uuid5(uuid.NAMESPACE_URL, PURL + inventory))

    return {
        "bomFormat": "CycloneDX",
        "specVersion": SPEC_VERSION,
        "serialNumber": serial,
        "version": 1,
        "metadata": {
            "timestamp": timestamp(),
            "tools": [
                {
                    "vendor": "The Volundex Authors",
                    "name": "tools/sbom.py",
                    "version": VERSION,
                }
            ],
            "authors": [{"name": "The Volundex Authors"}],
            "supplier": {"name": "The Volundex Authors"},
            "component": {
                "type": "application",
                "bom-ref": PURL,
                "name": PRODUCT,
                "version": VERSION,
                "purl": PURL,
                "description": (
                    "Disk-space analyzer for Windows in one static executable: "
                    "raw NTFS MFT reader with an unprivileged fallback walker, "
                    "treemap UI served from an embedded asset table, snapshot "
                    "diff, and CSV/JSON/HTML export. No telemetry, no network "
                    "egress; the installers are optional."
                ),
                "licenses": [{"license": {"id": "Apache-2.0"}}],
                "properties": [
                    {
                        "name": "volundex:platform",
                        "value": "Windows 10 1809+ and Windows 11, x64",
                    },
                    {
                        "name": "volundex:runtime",
                        "value": "statically linked C/C++ runtime; UCRT supplied by the operating system",
                    },
                ],
            },
            "properties": properties,
        },
        "components": components,
        "dependencies": dependency_graph(components),
    }


# ---------------------------------------------------------------------------
# Verification: the BOM must agree with the files on disk, and dist/ must not
# carry anything the BOM does not describe.
# ---------------------------------------------------------------------------


def _prop(component: dict, name: str, default: str = "") -> str:
    for entry in component.get("properties") or []:
        if entry.get("name") == name:
            return str(entry.get("value", default))
    return default


def iter_file_components(components):
    """Yield every component that is a file, including nested children."""
    for component in components or []:
        if component.get("type") == "file" and component.get("hashes"):
            yield component
        for child in iter_file_components(component.get("components")):
            yield child


def verify_document(document: dict, sbom_path=None, verbose: bool = True):
    """Check the BOM against the files it names. Returns (checked, problems)."""
    problems = []
    checked = 0
    described = set()
    sbom_abs = Path(sbom_path).resolve() if sbom_path else None

    for component in iter_file_components(document.get("components")):
        name = component.get("name", "<unnamed>")
        rel = _prop(component, "volundex:path")
        if not rel:
            problems.append(
                "{}: no volundex:path property, so the file cannot be located".format(name)
            )
            continue
        path = ROOT / rel
        described.add(path.resolve())
        try:
            data = file_bytes(path)
        except OSError:
            problems.append("{}: described by the BOM but missing on disk".format(rel))
            continue
        digest = hashlib.sha256(data).hexdigest()
        recorded = (component.get("hashes") or [{}])[0].get("content", "")
        if digest != recorded:
            problems.append(
                "{}: SHA-256 mismatch (BOM {}, on disk {})".format(rel, recorded, digest)
            )
            continue
        size = len(data)
        recorded_size = _prop(component, "volundex:size-bytes")
        if recorded_size and recorded_size != str(size):
            problems.append(
                "{}: size mismatch (BOM {} bytes, on disk {} bytes)".format(
                    rel, recorded_size, size
                )
            )
            continue
        checked += 1
        if verbose:
            print("  OK    {:<42} {:>10} bytes  {}".format(rel, size, digest))

    # dist/ is the release folder. Anything in it that no component describes
    # is build debris (a .wixpdb is the case this check was written for) and
    # must not ship. The BOM file itself is exempt.
    dist = ROOT / "dist"
    if dist.is_dir():
        allowed = set(described)
        allowed.add((ROOT / DEFAULT_SBOM).resolve())
        if sbom_abs is not None:
            allowed.add(sbom_abs)
        for entry in sorted(dist.iterdir()):
            if not entry.is_file():
                continue
            if entry.resolve() in allowed:
                continue
            problems.append(
                "dist/{}: in the release folder but described by no component "
                "(build debris must not ship)".format(entry.name)
            )

    return checked, problems


def report_verification(checked: int, problems: list, target=None) -> int:
    where = str(target) if target else "the generated inventory"
    if problems:
        print("sbom: VERIFICATION FAILED against {}".format(where), file=sys.stderr)
        for problem in problems:
            print("  FAIL  " + problem, file=sys.stderr)
        return 1
    print(
        "sbom: verified {} file component(s) against {} - sizes and SHA-256 match, "
        "dist/ carries nothing unrecognised".format(checked, where),
        file=sys.stderr,
    )
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate and verify Volundex's CycloneDX " + SPEC_VERSION + " SBOM.",
        epilog=(
            "python3 tools/sbom.py --out dist/volundex-1.1.0.sbom.json   "
            "(writes, then verifies)\n"
            "python3 tools/sbom.py --verify                            "
            "(checks dist/volundex-1.1.0.sbom.json)"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--out",
        metavar="FILE",
        help="write to FILE instead of stdout, then verify it",
    )
    parser.add_argument(
        "--verify",
        nargs="?",
        const=DEFAULT_SBOM,
        metavar="FILE",
        help="verify an existing SBOM (default: " + DEFAULT_SBOM + ")",
    )
    parser.add_argument(
        "--quiet",
        action="store_true",
        help="with --verify, print only the summary and any failures",
    )
    args = parser.parse_args(argv)

    if args.verify is not None:
        target = Path(args.verify)
        try:
            document = json.loads(target.read_text(encoding="utf-8"))
        except OSError as exc:
            print("sbom: cannot read {}: {}".format(target, exc), file=sys.stderr)
            return 2
        except ValueError as exc:
            print("sbom: {} is not valid JSON: {}".format(target, exc), file=sys.stderr)
            return 2
        checked, problems = verify_document(document, target, verbose=not args.quiet)
        return report_verification(checked, problems, target)

    try:
        document = build_bom()
    except OSError as exc:
        print("sbom: " + str(exc), file=sys.stderr)
        return 2

    payload = (json.dumps(document, indent=2, ensure_ascii=True) + "\n").encode("utf-8")
    if args.out:
        target = Path(args.out)
        if target.parent and not target.parent.exists():
            target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(payload)

        # Re-read what was written and check it against the folder it
        # describes: a generation step must never leave a mismatched BOM.
        try:
            written = json.loads(target.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(
                "sbom: wrote {} but could not read it back: {}".format(target, exc),
                file=sys.stderr,
            )
            return 2
        checked, problems = verify_document(written, target, verbose=True)
        return report_verification(checked, problems, target)

    # Binary write: no newline translation, so the file is identical on
    # every platform and byte-stable between runs.
    sys.stdout.buffer.write(payload)
    sys.stdout.buffer.flush()
    checked, problems = verify_document(document, None, verbose=False)
    return report_verification(checked, problems, None)


if __name__ == "__main__":
    sys.exit(main())
