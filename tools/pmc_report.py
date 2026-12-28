"""Pentium III event counters in schema 11 captures. Python 3.9+, standard library only.

The recorder programs one pair of events per vblank and rotates through
twelve pairs, so each event is seen on one vblank in twelve. Every figure
here is a rate over the vblanks that carried that event, never a total for
the whole capture. Counts are split the same way as the exclusive clocks.
"""
import argparse
import csv
from collections import defaultdict
from html import escape
from pathlib import Path

FIELDS = "pmc_set pmc0_lr pmc1_lr pmc0_gpu pmc1_gpu pmc0_rest pmc1_rest".split()

# (name, counts cycles rather than events, description). Order matches
# pmc_events in xbox/xbox_profile.c: pair n is SETS[n-1].
SETS = [
    (("INST_RETIRED", False, "Instructions retired"),
     ("UOPS_RETIRED", False, "Micro-operations retired")),
    (("BR_INST_RETIRED", False, "Branches retired"),
     ("BR_MISS_PRED_RETIRED", False, "Mispredicted branches retired")),
    (("BR_TAKEN_RETIRED", False, "Taken branches retired"),
     ("BR_MISS_PRED_TAKEN_RET", False, "Taken branches that were mispredicted")),
    (("IFU_IFETCH", False, "Instruction fetches"),
     ("IFU_IFETCH_MISS", False, "Instruction fetches that missed the instruction cache")),
    (("ITLB_MISS", False, "Instruction TLB misses"),
     ("IFU_MEM_STALL", True, "Cycles instruction fetch was stalled")),
    (("DATA_MEM_REFS", False, "Loads and stores"),
     ("DCU_LINES_IN", False, "Lines brought into the data cache (data cache misses)")),
    (("L2_IFETCH", False, "Instruction fetches that reached the L2 cache"),
     ("L2_LD", False, "Data loads that reached the L2 cache")),
    (("L2_LINES_IN", False, "Lines brought into the L2 cache (L2 misses)"),
     ("L2_ST", False, "Data stores that reached the L2 cache")),
    (("RESOURCE_STALLS", True, "Cycles stalled for a busy resource"),
     ("PARTIAL_RAT_STALLS", True, "Cycles or events of partial register stalls")),
    (("LD_BLOCKS", False, "Loads blocked by an earlier store"),
     ("BTB_MISSES", False, "Branches with no branch target buffer prediction")),
    (("DCU_MISS_OUTSTANDING", True, "Weighted cycles with a data cache miss outstanding"),
     ("BACLEARS", False, "Front-end restarts after a missing branch prediction")),
    (("CPU_CLK_UNHALTED", True, "Processor cycles"),
     ("INST_DECODED", False, "Instructions decoded")),
]
GROUPS = {
    "lr": ("Lightrec execution", ["lightrec_us"]),
    "gpu": ("Renderer", "gp0_us texture_us vram_us display_us replay_us blit_us present_us".split()),
    "rest": ("Everything else", None),
}
NOMINAL_MHZ = 733.33


def validate(row):
    """Called by profile_report for each schema 11 row."""
    if row["pmc_set"] > len(SETS) or (not row["pmc_set"] and any(row[k] for k in FIELDS)):
        raise ValueError(f"invalid event counter row at vblank {row['vsync']}")


def load(paths):
    """Schema 11 rows only. Leave full validation to profile_report."""
    captures = []
    for path in paths:
        with path.open(encoding="utf-8-sig", newline="") as stream:
            if csv.field_size_limit() < 262144:
                csv.field_size_limit(262144)
            reader = csv.DictReader(stream)
            if not set(FIELDS) <= set(reader.fieldnames or []):
                continue
            need = set(FIELDS) | {"vsync", "wall_us", "compile_us", "predecode_us", "cd_us", "flips"}
            for _, times in GROUPS.values():
                need |= set(times or [])
            rows = []
            disc = None
            for raw in reader:
                disc = raw["disc"]
                rows.append({k: int(raw[k]) for k in need})
            if rows:
                captures.append((path.name, disc, rows))
    return captures


def group_us(row, group):
    times = GROUPS[group][1]
    if times is None:
        used = sum(row[k] for g in ("lr", "gpu") for k in GROUPS[g][1])
        return max(row["wall_us"] - used, 0)
    return sum(row[k] for k in times)


LIGHT = ", light captures (Lightrec under half of the heaviest capture)"


def steady(row):
    return not row["compile_us"] and not row["predecode_us"] and row["cd_us"] < 1000


def measure(rows, group):
    """Per event: vblanks, total count and total scope microseconds."""
    out = {}
    acc = defaultdict(lambda: [0, 0, 0])
    for row in rows:
        if not row["pmc_set"]:
            continue
        us = group_us(row, group)
        for slot in (0, 1):
            a = acc[(row["pmc_set"] - 1, slot)]
            a[0] += 1
            a[1] += row[f"pmc{slot}_{group}"]
            a[2] += us
    for (index, slot), (n, count, us) in acc.items():
        name, cycles, text = SETS[index][slot]
        out[name] = dict(n=n, count=count, us=us, cycles=cycles, text=text,
                         per_vblank=count / n, per_us=count / us if us else 0.0)
    return out


def derive(events):
    """Rates per 1,000 instructions and as a share of processor cycles."""
    inst = events.get("INST_RETIRED", {}).get("per_us", 0.0)
    clock = events.get("CPU_CLK_UNHALTED", {}).get("per_us", 0.0)
    measured = clock > 0
    if not measured:
        clock = NOMINAL_MHZ
    for e in events.values():
        e["per_kinst"] = e["per_us"] / inst * 1000 if inst else None
        e["cycle_share"] = e["per_us"] / clock * 100 if e["cycles"] else None
    return inst, clock, measured


def rate(events, name):
    return events[name]["per_us"] if name in events else None


def findings(events, inst, clock, measured):
    """Plain statements for the report. Each needs its events to be present."""
    lines = []
    if inst:
        mhz = f"{clock:.1f} MHz measured" if measured else f"{clock:.1f} MHz assumed"
        lines.append(f"{inst/clock:.2f} instructions per cycle ({mhz}). "
                     f"{clock/inst:.2f} cycles per host instruction.")
    uops = rate(events, "UOPS_RETIRED")
    if inst and uops:
        lines.append(f"{uops/inst:.2f} micro-operations per instruction.")
    br, miss = rate(events, "BR_INST_RETIRED"), rate(events, "BR_MISS_PRED_RETIRED")
    if br and miss is not None:
        low, high = miss * 10 / clock * 100, miss * 15 / clock * 100
        lines.append(f"{miss/br*100:.1f}% of branches were mispredicted, "
                     f"{events['BR_MISS_PRED_RETIRED']['per_vblank']:,.0f} per vblank. "
                     f"At an assumed 10 to 15 cycles each that is {low:.1f}% to {high:.1f}% of the cycles in this scope.")
    taken, taken_miss = rate(events, "BR_TAKEN_RETIRED"), rate(events, "BR_MISS_PRED_TAKEN_RET")
    if taken and taken_miss is not None:
        lines.append(f"{taken_miss/taken*100:.1f}% of taken branches were mispredicted.")
    fetch, fetch_miss = rate(events, "IFU_IFETCH"), rate(events, "IFU_IFETCH_MISS")
    if fetch and fetch_miss is not None:
        lines.append(f"{fetch_miss/fetch*100:.2f}% of instruction fetches missed the instruction cache.")
    for name, label in (("IFU_MEM_STALL", "waiting on instruction fetch"),
                        ("RESOURCE_STALLS", "in resource stalls"),
                        ("PARTIAL_RAT_STALLS", "in partial register stalls (the counter mixes cycles and events)"),
                        ("DCU_MISS_OUTSTANDING", "with a data cache miss outstanding (weighted, overlapping misses count more than once)")):
        if name in events:
            lines.append(f"{events[name]['cycle_share']:.1f}% of cycles {label}.")
    refs, lines_in = rate(events, "DATA_MEM_REFS"), rate(events, "DCU_LINES_IN")
    if refs and lines_in is not None:
        lines.append(f"{lines_in/refs*100:.2f}% of loads and stores brought a new line into the data cache.")
    if "L2_LINES_IN" in events:
        lines.append(f"{events['L2_LINES_IN']['per_vblank']:,.0f} L2 misses per vblank reached main memory.")
    if "ITLB_MISS" in events:
        lines.append(f"{events['ITLB_MISS']['per_vblank']:,.0f} instruction TLB misses per vblank. "
                     "The Pentium III has no data TLB miss event.")
    return lines


def number(value, digits=1):
    return "" if value is None else f"{value:,.{digits}f}"


def build(captures):
    """One section per disc, pooling its captures. Steady vblanks only.

    A menu and a race give very different rates, so captures whose Lightrec
    time is under half of the disc's heaviest capture get their own section.
    """
    load_of = {}
    for name, disc, rows in captures:
        kept = [r for r in rows if steady(r)]
        load_of[name] = sum(group_us(r, "lr") for r in kept) / len(kept) if kept else 0.0
    heaviest = defaultdict(float)
    for name, disc, _ in captures:
        heaviest[disc] = max(heaviest[disc], load_of[name])
    by_disc = defaultdict(list)
    for name, disc, rows in captures:
        light = load_of[name] < heaviest[disc] / 2
        by_disc[disc + LIGHT if light else disc].append((name, rows))
    sections = []
    for disc, items in sorted(by_disc.items()):
        rows = [r for _, rs in items for r in rs]
        counted = [r for r in rows if r["pmc_set"]]
        kept = [r for r in counted if steady(r)]
        groups = {}
        for group in GROUPS:
            events = measure(kept, group)
            inst, clock, measured = derive(events)
            groups[group] = dict(events=events, lines=findings(events, inst, clock, measured),
                                 us=sum(group_us(r, group) for r in kept) / len(kept) if kept else 0.0)
        sections.append(dict(disc=disc, files=[n for n, _ in items], total=len(rows),
                             counted=len(counted), steady=len(kept), groups=groups))
    return sections


def write_csv(sections, path):
    with path.open("w", newline="", encoding="utf-8") as stream:
        out = csv.writer(stream)
        out.writerow("disc files group event vblanks scope_us per_vblank per_1000_instructions cycle_share_pct".split())
        for s in sections:
            for group, g in s["groups"].items():
                for pair in SETS:
                    for name, _, _ in pair:
                        e = g["events"].get(name)
                        if e:
                            out.writerow([s["disc"], len(s["files"]), group, name, e["n"],
                                          f"{e['us']/e['n']:.1f}", f"{e['per_vblank']:.2f}",
                                          "" if e["per_kinst"] is None else f"{e['per_kinst']:.4f}",
                                          "" if e["cycle_share"] is None else f"{e['cycle_share']:.3f}"])


def write_html(sections, path, skipped):
    h = ["<!doctype html><meta charset=utf-8><title>Xbox event counters</title><style>"
         "body{font:15px/1.5 system-ui,sans-serif;max-width:1040px;margin:24px auto;padding:0 16px;color:#1c2b2e;background:#f4f7f7}"
         "section{background:white;padding:20px;margin:18px 0;border:1px solid #cddadd;border-radius:10px}"
         "table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}"
         "th,td{padding:5px 9px;border-bottom:1px solid #e3eaeb;text-align:right}"
         "th:first-child,td:first-child,td:nth-child(2){text-align:left}"
         "td:nth-child(2){color:#51666a}h1,h2,h3{margin:.4em 0}p.note{color:#51666a}"
         "</style><h1>Xbox event counters</h1>"
         "<p class=note>Each vblank carried one pair of events, so every figure is a rate over the vblanks "
         "that carried that event. Steady vblanks only: no compilation, no block preparation and under 1 ms of disc reads. "
         "Counts include interrupts and other threads that ran inside the scope.</p>"]
    if not sections:
        h.append("<section><p>No schema 11 captures were found.</p></section>")
    for s in sections:
        h.append(f"<section><h2>{escape(s['disc'])}</h2><p>{len(s['files'])} capture(s): {escape(', '.join(s['files']))}. {s['total']:,} vblanks, "
                 f"{s['counted']:,} with counters, {s['steady']:,} steady.</p>")
        if not s["counted"]:
            h.append("<p><b>The counters were unavailable in these captures.</b> The recorder found no "
                     "working Pentium III counters, which is expected under an emulator.</p></section>")
            continue
        for group, (title, _) in GROUPS.items():
            g = s["groups"][group]
            h.append(f"<h3>{title}</h3><p>{g['us']/1000:.2f} ms per steady vblank.</p>")
            if g["lines"]:
                h.append("<ul>" + "".join(f"<li>{escape(line)}</li>" for line in g["lines"]) + "</ul>")
            h.append("<table><tr><th>Event<th>Meaning<th>Vblanks<th>Per vblank<th>Per 1,000 instructions<th>% of cycles</tr>")
            for pair in SETS:
                for name, _, text in pair:
                    e = g["events"].get(name)
                    if e:
                        h.append(f"<tr><td>{name}<td>{escape(text)}<td>{e['n']}<td>{number(e['per_vblank'], 0)}"
                                 f"<td>{number(e['per_kinst'], 2)}<td>{number(e['cycle_share'], 1)}</tr>")
            h.append("</table>")
        h.append("</section>")
    if skipped:
        h.append(f"<p class=note>{skipped} capture(s) without counter columns were ignored.</p>")
    path.write_text("\n".join(h), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path, help="capture files or folders")
    parser.add_argument("--out", type=Path, required=True, help="HTML report")
    parser.add_argument("--csv", type=Path, help="one row per group and event")
    args = parser.parse_args()
    paths = []
    for item in args.inputs:
        paths += sorted(item.glob("*.csv")) if item.is_dir() else [item]
    captures = load(paths)
    sections = build(captures)
    write_html(sections, args.out, len(paths) - len(captures))
    if args.csv:
        write_csv(sections, args.csv)
    for s in sections:
        print(f"{s['disc']}: {s['steady']} steady vblanks with counters from {len(s['files'])} capture(s)")
        for line in s["groups"]["lr"]["lines"]:
            print("  Lightrec:", line)
    if not sections:
        print("No schema 11 captures found.")


if __name__ == "__main__":
    main()
