#!/usr/bin/env python3
"""Check compatibility/games.csv and rebuild COMPATIBILITY.md from it.

    python tools/compat.py           rebuild COMPATIBILITY.md and docs/index.html
    python tools/compat.py --check   only check the CSV; exit 1 on problems

games.csv columns:
    serial   disc serial as printed on the case / shown in the game list, e.g. SLUS-00493
    title    game title
    status   one of STATUSES below
    tags     zero or more of TAGS below, separated by ';'
    notes    free text
    tested   emulator build the result is from (release name or commit), if known
"""
import csv
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CSV_PATH = os.path.join(ROOT, "compatibility", "games.csv")
MD_PATH = os.path.join(ROOT, "COMPATIBILITY.md")
HTML_PATH = os.path.join(ROOT, "docs", "index.html")
TEMPLATE_PATH = os.path.join(ROOT, "tools", "compat_page.html")
REPO_URL = "https://github.com/FJCFJC123/PCSX_Rearmed_Xbox"

STATUSES = [
    ("Playable", "Works. At most small menu glitches or a required setting, as noted."),
    ("Boots", "Starts, but has problems, from small glitches to being unplayable. See the notes."),
    ("Broken", "Does not start, or freezes or crashes early."),
]
TAGS = {
    "input": "controller input",
    "rendering": "wrong or missing graphics",
    "menu-flicker": "menus flash or flicker",
    "performance": "low or uneven frame rate",
    "audio": "wrong or missing sound",
    "memory": "runs out of, or close to, console memory",
    "freeze": "freezes the game or the console",
    "memcard": "memory card problems",
    "disc": "disc reading or disc detection",
    "settings": "needs a non-default setting",
}
REGIONS = {
    "SLUS": "NTSC-U", "SCUS": "NTSC-U", "SLPS": "NTSC-J", "SLPM": "NTSC-J",
    "SCPS": "NTSC-J", "SIPS": "NTSC-J", "SLES": "PAL", "SCES": "PAL",
}
COLUMNS = ["serial", "title", "status", "tags", "notes", "tested"]
SERIAL_RE = re.compile(r"^[A-Z]{4}-\d{5}$")


def load():
    errors, rows, seen = [], [], {}
    with open(CSV_PATH, newline="", encoding="utf-8-sig") as f:
        reader = csv.DictReader(f)
        if reader.fieldnames != COLUMNS:
            return [], ["header must be exactly: " + ",".join(COLUMNS)]
        for line, row in enumerate(reader, start=2):
            row = {k: (v or "").strip() for k, v in row.items() if k}
            where = "line %d (%s)" % (line, row.get("serial") or row.get("title") or "?")
            if not SERIAL_RE.match(row["serial"]):
                errors.append(where + ": serial must look like SLUS-00493")
            elif row["serial"] in seen:
                errors.append(where + ": serial already used on line %d" % seen[row["serial"]])
            seen.setdefault(row["serial"], line)
            if not row["title"]:
                errors.append(where + ": title is empty")
            if row["status"] not in [s for s, _ in STATUSES]:
                errors.append(where + ": status must be one of " + ", ".join(s for s, _ in STATUSES))
            row["taglist"] = [t.strip() for t in row["tags"].split(";") if t.strip()]
            for t in row["taglist"]:
                if t not in TAGS:
                    errors.append(where + ": unknown tag '%s' (known: %s)" % (t, ", ".join(TAGS)))
            rows.append(row)
    return rows, errors


def cell(text):
    return text.replace("|", "\\|")


def render(rows):
    order = {s: i for i, (s, _) in enumerate(STATUSES)}
    out = ["# Game compatibility", ""]
    out.append("Results reported so far for PCSX-ReARMed on the original Xbox. This page is")
    out.append("generated from [`compatibility/games.csv`](compatibility/games.csv); do not edit")
    out.append("it by hand. See [Reporting a game](#reporting-a-game) to add a result.")
    out.append("")
    out.append("A searchable, sortable version is at")
    out.append("<https://fjcfjc123.github.io/PCSX_Rearmed_Xbox/docs/>.")
    out += ["", "## Summary", "", "| Status | Games | Meaning |", "|--------|------:|---------|"]
    for s, meaning in STATUSES:
        out.append("| %s | %d | %s |" % (s, sum(1 for r in rows if r["status"] == s), meaning))
    out.append("| **Total tested** | **%d** | |" % len(rows))

    counts = {}
    for r in rows:
        for t in r["taglist"]:
            counts[t] = counts.get(t, 0) + 1
    if counts:
        out += ["", "Most common problems:", "", "| Tag | Games | Meaning |", "|-----|------:|---------|"]
        for t, n in sorted(counts.items(), key=lambda kv: (-kv[1], kv[0])):
            out.append("| `%s` | %d | %s |" % (t, n, TAGS[t]))

    out += ["", "## Games", "",
            "| Title | Serial | Region | Status | Problems | Notes | Tested with |",
            "|-------|--------|--------|--------|----------|-------|-------------|"]
    for r in sorted(rows, key=lambda r: (r["title"].lower(), r["serial"])):
        out.append("| %s | %s | %s | %s | %s | %s | %s |" % (
            cell(r["title"]), r["serial"], REGIONS.get(r["serial"][:4], "?"), r["status"],
            ", ".join("`%s`" % t for t in r["taglist"]), cell(r["notes"]), cell(r["tested"])))

    out += ["", "## By status"]
    for s, _ in STATUSES:
        names = sorted((r["title"] for r in rows if r["status"] == s), key=str.lower)
        out += ["", "**%s (%d):** %s" % (s, len(names), "; ".join(cell(n) for n in names) or "none")]

    out += ["", "## Reporting a game", "",
            "Results from other consoles and other discs are welcome, including for games",
            "already listed.", "",
            "- **Easiest:** open a *Compatibility report* issue on GitHub and fill in the form.",
            "- **Or send a pull request** that adds or updates one line in",
            "  `compatibility/games.csv`, then run `python tools/compat.py` to rebuild this page.",
            "", "The serial is the code on the disc case or spine, such as `SLUS-00493`. The emulator's",
            "game list also matches covers by it. Please say which build you tested and whether",
            "you used a BIOS file or the built-in HLE BIOS, since both change results.", ""]
    return "\n".join(out)


def render_html(rows):
    """Fill tools/compat_page.html with the data. The page is self-contained."""
    data = {
        "repo": REPO_URL,
        "statuses": [{"name": s, "meaning": m} for s, m in STATUSES],
        "tags": TAGS,
        "games": [{
            "serial": r["serial"], "title": r["title"],
            "region": REGIONS.get(r["serial"][:4], "?"), "status": r["status"],
            "tags": r["taglist"], "notes": r["notes"], "tested": r["tested"],
        } for r in sorted(rows, key=lambda r: (r["title"].lower(), r["serial"]))],
    }
    blob = json.dumps(data, ensure_ascii=False, separators=(",", ":")).replace("</", "<\\/")
    with open(TEMPLATE_PATH, encoding="utf-8") as f:
        return f.read().replace("/*__DATA__*/null", blob)


def main():
    rows, errors = load()
    if errors:
        print("compatibility/games.csv has problems:")
        for e in errors:
            print("  " + e)
        return 1
    if "--check" in sys.argv:
        print("ok: %d games" % len(rows))
        return 0
    with open(MD_PATH, "w", newline="\n", encoding="utf-8") as f:
        f.write(render(rows))
    os.makedirs(os.path.dirname(HTML_PATH), exist_ok=True)
    with open(HTML_PATH, "w", newline="\n", encoding="utf-8") as f:
        f.write(render_html(rows))
    print("wrote COMPATIBILITY.md and docs/index.html (%d games)" % len(rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
