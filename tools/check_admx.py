#!/usr/bin/env python3
"""Check the Group Policy template against the policy code.

deployment/policy/Volundex.admx is written by hand, so this compares it with
src/runsettings.cpp: the same keys, the same limits, a text for every label and
a control for every value. With --windows it also compares the shape of both
files with the templates that ship with Windows, because the policy editor
rejects an element in an unexpected place.

Exit 0 when everything matches, 1 with a list of what does not.
"""
import argparse
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

NS = "{http://schemas.microsoft.com/GroupPolicy/2006/07/PolicyDefinitions}"
KEY = "SOFTWARE\\Policies\\Volundex"
ROOT = Path(__file__).resolve().parent.parent
# Not offered: the file format version, and a second name for allow-bind.
NOT_OFFERED = {"version", "allow-remote"}


def source_rules(text, depth_text):
    keys = set(re.findall(r'"([a-z-]+)"', re.search(r"kPolicyKeys\[\] = \{(.*?)\};", text, re.S)[1]))
    depth = int(re.search(r"kWalkMaxDepth = (\d+)", depth_text)[1])
    minutes = int(re.search(r"s\.schedule_minutes > (\d+)", text)[1])
    return keys, {"max-depth": depth, "schedule-minutes": minutes}


def shape(elem, parent=""):
    """Every (parent, child) pair, attribute and child order used in a tree."""
    name = elem.tag.replace(NS, "")
    yield ("child", parent, name)
    for a in elem.attrib:
        yield ("attr", name, a)
    last = None
    for c in elem:
        n = c.tag.replace(NS, "")
        if last and last != n:
            yield ("order", name, last + ">" + n)
        last = n
        yield from shape(c, name)


def check(admx, adml, keys, limits, threads_max):
    bad = []
    strings = {s.get("id"): (s.text or "").strip() for s in adml.iter(NS + "string")}
    shown = {p.get("id"): p for p in adml.iter(NS + "presentation")}
    used = set()

    def text(ref, where):
        m = re.fullmatch(r"\$\(string\.(\w+)\)", ref or "")
        if not m or not strings.get(m[1]):
            bad.append(f"{where}: no text for {ref}")
        else:
            used.add(m[1])

    for e in admx.iter():
        for attr in ("displayName", "explainText"):
            if e.get(attr):
                text(e.get(attr), e.get("name") or e.tag.replace(NS, ""))
    categories = {c.get("name") for c in admx.iter(NS + "category")}
    supported = {d.get("name") for d in admx.iter(NS + "definition")}

    offered = {}
    for p in admx.iter(NS + "policy"):
        name = p.get("name")
        if p.get("key") != KEY or p.get("class") != "Machine":
            bad.append(f"{name}: must be a machine policy under {KEY}")
        if p.find(NS + "parentCategory").get("ref") not in categories:
            bad.append(f"{name}: unknown category")
        if p.find(NS + "supportedOn").get("ref") not in supported:
            bad.append(f"{name}: unknown supportedOn")
        elements = p.findall(f"{NS}elements/*")
        values = [(p.get("valueName"), p)] if p.get("valueName") else []
        values += [(e.get("valueName"), e) for e in elements]
        for value, e in values:
            if value in offered:
                bad.append(f"{value}: offered twice")
            offered[value] = e
        if p.get("valueName"):
            on, off = (p.find(f"{NS}{w}/{NS}decimal") for w in ("enabledValue", "disabledValue"))
            if on is None or off is None or (on.get("value"), off.get("value")) != ("1", "0"):
                bad.append(f"{name}: must write 1 when enabled and 0 when disabled")
        if elements:
            m = re.fullmatch(r"\$\(presentation\.(\w+)\)", p.get("presentation") or "")
            controls = {c.get("refId") for c in shown[m[1]]} if m and m[1] in shown else set()
            for e in elements:
                if e.get("id") not in controls:
                    bad.append(f"{name}: no control for {e.get('id')}")

    want = keys - NOT_OFFERED
    bad += [f"{k}: in the code, not in the template" for k in sorted(want - set(offered))]
    bad += [f"{k}: in the template, not in the code" for k in sorted(set(offered) - want)]
    for k, top in {**limits, "threads": threads_max}.items():
        e = offered.get(k)
        if e is not None and (e.get("minValue"), e.get("maxValue")) != ("0", str(top)):
            bad.append(f"{k}: the code allows 0 to {top}, the template {e.get('minValue')} to {e.get('maxValue')}")
    bad += [f"text {s} is never used" for s in sorted(set(strings) - used)]
    return bad, len(offered)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--windows", metavar="DIR", help=r"compare the shape with DIR, e.g. C:\Windows\PolicyDefinitions")
    a = ap.parse_args()
    admx = ET.parse(ROOT / "deployment/policy/Volundex.admx").getroot()
    adml = ET.parse(ROOT / "deployment/policy/en-US/Volundex.adml").getroot()
    code = (ROOT / "src/runsettings.cpp").read_text(encoding="utf-8")
    keys, limits = source_rules(code, (ROOT / "src/common.h").read_text(encoding="utf-8"))
    threads = int(re.search(r"p\.threads > (\d+)", (ROOT / "src/profile.cpp").read_text(encoding="utf-8"))[1])
    bad, n = check(admx, adml, keys, limits, threads)

    compared = ""
    if a.windows:
        for ours, pattern in ((admx, "*.admx"), (adml, "en-US/*.adml")):
            seen, files = set(), 0
            for f in Path(a.windows).glob(pattern):
                try:
                    seen.update(shape(ET.parse(f).getroot()))
                    files += 1
                except (ET.ParseError, LookupError):
                    pass          # a few of them name an encoding Python does not know
            bad += [f"{pattern}: Windows never uses {' '.join(x)}" for x in sorted(set(shape(ours)) - seen)]
            compared += f", shape compared with {files} {pattern}"
    for b in bad:
        print("FAIL ", b)
    if not bad:
        print(f"policy template OK: {n} settings{compared}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
