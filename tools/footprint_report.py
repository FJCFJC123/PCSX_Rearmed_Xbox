"""Recompiled code footprint from block entry traces. Python 3.9+, standard library only.

After each capture is saved the recorder traces every block the Lightrec
dispatcher enters for a few vblanks and writes pcsx_NNNN.trc beside the
capture. This tool reports how much distinct recompiled code a vblank runs,
how concentrated it is, and replays the entries through a model of the Xbox
processor's instruction cache and L2 cache for the real layout and for a few
alternative layouts.

The model sees recompiled blocks only. It assumes every byte of a block is
fetched each time the block is entered, and it leaves out the emulator's own
code, all data and the renderer, which share the L2 cache on the console.
"""
import argparse
import csv
import struct
from array import array
from collections import Counter
from html import escape
from pathlib import Path

LINE = 32            # bytes per cache line
L1_SETS = 128        # 16 KiB, 4 ways
L1_WAYS = 4
L2_LINES = 4096      # 128 KiB
PAGE = 4096
ROW = 6              # words per block row


def kunseg(pc):
    return pc & 0x1FFFFFFF


def parse(path):
    """Return the trace, or raise ValueError naming what is wrong with it."""
    data = path.read_bytes()
    if len(data) % 4 or len(data) < 16:
        raise ValueError(f"{path.name}: not a block trace")
    words = array("I")
    assert words.itemsize == 4
    words.frombytes(data)
    tag = lambda at: data[at * 4:at * 4 + 4]
    if tag(0) != b"XPTR" or words[1] != 1:
        raise ValueError(f"{path.name}: not a version 1 block trace")
    trace = dict(name=path.name, capture=words[2], planned=words[3], vblanks=[], blocks={},
                 lost=0, compiles=0, entries=0)
    at, current, ended = 4, None, False
    while at < len(words):
        if ended:
            raise ValueError(f"{path.name}: data after the end of the trace")
        if at + 4 > len(words):
            raise ValueError(f"{path.name}: the trace was cut short")
        kind, a, b, c = tag(at), words[at + 1], words[at + 2], words[at + 3]
        at += 4
        if kind == b"SEG ":
            if at + b > len(words) or c > 3 or trace["blocks"]:
                raise ValueError(f"{path.name}: damaged trace piece for vblank {a}")
            if current is None:
                current = dict(vsync=a, pcs=array("I"), lost=False)
            elif current["vsync"] != a:
                raise ValueError(f"{path.name}: vblank {current['vsync']} has no end")
            current["pcs"].extend(words[at:at + b])
            current["lost"] |= bool(c & 2)
            at += b
            if c & 1:
                trace["vblanks"].append(current)
                current = None
        elif kind == b"BLK ":
            if at + a * ROW > len(words) or b or c:
                raise ValueError(f"{path.name}: damaged block table")
            for i in range(a):
                pc, code, first, last, size, ops = words[at + i * ROW:at + (i + 1) * ROW]
                if not size:
                    raise ValueError(f"{path.name}: empty block at {pc:08X}")
                trace["blocks"][kunseg(pc)] = (code, first, last, size, ops)
            at += a * ROW
        elif kind == b"END ":
            trace["entries"], trace["compiles"], trace["lost"] = a, b, c
            ended = True
        else:
            raise ValueError(f"{path.name}: unknown record {kind!r}")
    if not ended or current is not None:
        raise ValueError(f"{path.name}: the trace was cut short")
    if sum(len(v["pcs"]) for v in trace["vblanks"]) != trace["entries"]:
        raise ValueError(f"{path.name}: entry count does not match")
    if len(trace["vblanks"]) != trace["planned"]:
        raise ValueError(f"{path.name}: {len(trace['vblanks'])} of {trace['planned']} vblanks")
    return trace


def disc_of(path):
    """The disc id from the capture this trace follows, when it is alongside."""
    capture = path.with_suffix(".csv")
    try:
        with capture.open(encoding="utf-8-sig", newline="") as stream:
            reader = csv.reader(stream)
            header = next(reader)
            return next(reader)[header.index("disc")]
    except (OSError, StopIteration, ValueError, IndexError):
        return ""


def lines_of(start, size):
    return range(start // LINE, (start + size - 1) // LINE + 1)


def page_map(blocks):
    """Virtual page to physical page, from the first and last byte of each block."""
    pages = {}
    for code, first, last, size, _ in blocks.values():
        pages[code // PAGE] = first // PAGE
        pages[(code + size - 1) // PAGE] = last // PAGE
    return pages


def real_layout(blocks):
    """Block to (virtual lines, physical lines). Pages inside a block that
    spans more than two are assumed to follow its first page."""
    pages = page_map(blocks)
    layout, guessed = {}, 0
    for pc, (code, first, _, size, _) in blocks.items():
        virtual = list(lines_of(code, size))
        physical = []
        for line in virtual:
            page = line * LINE // PAGE
            if page in pages:
                frame = pages[page]
            else:
                frame = first // PAGE + page - code // PAGE
                guessed += 1
            physical.append(frame * (PAGE // LINE) + line % (PAGE // LINE))
        layout[pc] = (virtual, physical)
    return layout, guessed


def scaled_layout(blocks, scale):
    """Every block shrunk in place. Addresses keep their relative positions."""
    base = min(b[0] for b in blocks.values())
    layout = {}
    for pc, (code, _, _, size, _) in blocks.items():
        lines = list(lines_of(int((code - base) * scale), max(int(size * scale + 0.5), 1)))
        layout[pc] = (lines, lines)
    return layout


def packed_layout(blocks, order, scale=1.0):
    """Blocks laid end to end in the given order, then the rest by address."""
    placed = set(order)
    rest = sorted((pc for pc in blocks if pc not in placed), key=lambda pc: blocks[pc][0])
    layout, at = {}, 0
    for pc in list(order) + rest:
        size = max(int(blocks[pc][3] * scale + 0.5), 1)
        lines = list(lines_of(at, size))
        layout[pc] = (lines, lines)
        at += size
    return layout


def simulate(vblanks, layout):
    """Replay block entries. Returns per vblank (line fetches, instruction
    cache misses, L2 misses with 8 ways, L2 misses with 4 ways). The L2
    caches see only what misses the instruction cache."""
    l1 = [[] for _ in range(L1_SETS)]
    l2 = {8: [[] for _ in range(L2_LINES // 8)], 4: [[] for _ in range(L2_LINES // 4)]}
    out = []
    for pcs in vblanks:
        fetches = miss1 = 0
        miss2 = {8: 0, 4: 0}
        previous = None
        for pc in pcs:
            entry = layout.get(pc)
            if entry is None:
                continue
            virtual, physical = entry
            fetches += len(virtual)
            if pc == previous:
                continue          # a block re-entering itself is still cached
            previous = pc
            for v, p in zip(virtual, physical):
                ways = l1[v % L1_SETS]
                if ways and ways[-1] == p:
                    continue
                if p in ways:
                    ways.remove(p)
                    ways.append(p)
                    continue
                miss1 += 1
                ways.append(p)
                if len(ways) > L1_WAYS:
                    del ways[0]
                for n, cache in l2.items():
                    ways2 = cache[p % len(cache)]
                    if p in ways2:
                        if ways2[-1] != p:
                            ways2.remove(p)
                            ways2.append(p)
                    else:
                        miss2[n] += 1
                        ways2.append(p)
                        if len(ways2) > n:
                            del ways2[0]
        out.append((fetches, miss1, miss2[8], miss2[4]))
    return out


def cover(counts, sizes, share):
    """Code bytes of the most entered blocks that give this share of entries."""
    total = sum(counts.values())
    need, seen, size = total * share, 0, 0
    for pc, n in counts.most_common():
        if seen >= need:
            break
        seen += n
        size += sizes.get(pc, 0)
    return size


SCENARIOS = [
    ("real", "As laid out on the console"),
    ("packed", "Same code, most entered blocks packed together"),
    ("three_quarters", "Code 25% smaller, same positions"),
    ("half", "Code half the size, same positions"),
    ("packed_half", "Half the size and packed together"),
]


def analyse(trace):
    blocks = trace["blocks"]
    sizes = {pc: b[3] for pc, b in blocks.items()}
    vblanks = [array("I", (kunseg(pc) for pc in v["pcs"])) for v in trace["vblanks"]]
    rows, everything = [], Counter()
    for v, pcs in zip(trace["vblanks"], vblanks):
        counts = Counter(pcs)
        everything.update(counts)
        known = [pc for pc in counts if pc in blocks]
        lines, pages = set(), set()
        for pc in known:
            code, _, _, size, _ = blocks[pc]
            lines.update(lines_of(code, size))
            pages.update(range(code // PAGE, (code + size - 1) // PAGE + 1))
        rows.append(dict(vsync=v["vsync"], entries=len(pcs), lost=v["lost"], blocks=len(counts),
                         unknown=sum(n for pc, n in counts.items() if pc not in blocks),
                         code=sum(sizes[pc] for pc in known), lines=len(lines), pages=len(pages),
                         ops=sum(blocks[pc][4] for pc in known),
                         fetched=sum(n * len(lines_of(blocks[pc][0], sizes[pc]))
                                     for pc, n in counts.items() if pc in blocks)))
    known_all = Counter({pc: n for pc, n in everything.items() if pc in blocks})
    result = dict(name=trace["name"], disc=trace["disc"], rows=rows, compiles=trace["compiles"],
                  lost=trace["lost"], table=len(blocks), table_bytes=sum(sizes.values()),
                  entries=sum(everything.values()), unknown=sum(everything.values()) - sum(known_all.values()),
                  run_blocks=len(known_all), run_bytes=sum(sizes[pc] for pc in known_all),
                  run_ops=sum(blocks[pc][4] for pc in known_all),
                  cover={s: cover(known_all, sizes, s) for s in (0.5, 0.9, 0.99)},
                  sims={}, guessed=0)
    if not known_all:
        return result
    span = [b[0] for pc, b in blocks.items() if pc in known_all]
    result["span"] = max(span) - min(span)
    hot = [pc for pc, _ in known_all.most_common()]
    real, result["guessed"] = real_layout(blocks)
    layouts = dict(real=real, packed=packed_layout(blocks, hot),
                   three_quarters=scaled_layout(blocks, 0.75), half=scaled_layout(blocks, 0.5),
                   packed_half=packed_layout(blocks, hot, 0.5))
    for key, _ in SCENARIOS:
        per = simulate(vblanks, layouts[key])
        # The first traced vblank only warms the model.
        kept = per[1:] or per
        result["sims"][key] = tuple(sum(p[i] for p in kept) / len(kept) for i in range(4))
    return result


def kib(value):
    return f"{value / 1024:,.1f}"


def summary(r):
    """Plain sentences for one trace."""
    rows = r["rows"]
    n = len(rows)
    if not r["entries"]:
        return ["The trace holds no block entries."]
    mean = lambda key: sum(row[key] for row in rows) / n
    out = [f"{mean('entries'):,.0f} block entries per vblank, into {mean('blocks'):,.0f} distinct blocks.",
           f"{kib(mean('code'))} KiB of distinct recompiled code per vblank on {mean('lines'):,.0f} cache "
           f"lines and {mean('pages'):,.0f} pages. The instruction cache holds 16 KiB and the L2 cache 128 KiB.",
           f"Over all {n} vblanks: {r['run_blocks']:,} blocks and {kib(r['run_bytes'])} KiB ran, out of "
           f"{r['table']:,} compiled blocks and {kib(r['table_bytes'])} KiB.",
           f"Half of all entries go to {kib(r['cover'][0.5])} KiB of code, 90% to {kib(r['cover'][0.9])} KiB "
           f"and 99% to {kib(r['cover'][0.99])} KiB."]
    if r["run_ops"]:
        out.append(f"{r['run_bytes'] / r['run_ops']:.1f} host bytes per guest instruction in the blocks that ran.")
    if mean("lines"):
        out.append(f"Each of those lines is fetched {mean('fetched') / mean('lines'):,.1f} times per vblank on average.")
    if "span" in r:
        out.append(f"The blocks that ran are spread over {kib(r['span'])} KiB of the code buffer.")
    return out


def warnings(r):
    out = []
    if r["lost"]:
        out.append(f"{r['lost']} trace piece(s) filled the buffer, so entries are missing.")
    if r["compiles"]:
        out.append(f"{r['compiles']} block(s) were compiled while tracing. Their earlier code is not in the table.")
    if r["entries"] and r["unknown"] / r["entries"] > 0.01:
        out.append(f"{100 * r['unknown'] / r['entries']:.1f}% of entries are to blocks without compiled code.")
    if r["guessed"]:
        out.append(f"{r['guessed']} cache line(s) inside long blocks have an assumed physical address.")
    return out


def write_html(results, failed, path):
    h = ["<!doctype html><meta charset=utf-8><title>Recompiled code footprint</title><style>"
         "body{font:15px/1.5 system-ui,sans-serif;max-width:1040px;margin:24px auto;padding:0 16px;color:#1c2b2e;background:#f4f7f7}"
         "section{background:white;padding:20px;margin:18px 0;border:1px solid #cddadd;border-radius:10px}"
         "table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums;margin:8px 0 16px}"
         "th,td{padding:5px 9px;border-bottom:1px solid #e3eaeb;text-align:right}"
         "th:first-child,td:first-child{text-align:left}h1,h2,h3{margin:.4em 0}p.note{color:#51666a}"
         "p.warn{color:#8a4b00}</style><h1>Recompiled code footprint</h1>"
         "<p class=note>Block entries traced for a few vblanks straight after each capture was saved. "
         "The cache figures come from a model that replays those entries. It holds recompiled blocks only, "
         "assumes a block is fetched whole each time it is entered, and leaves out the emulator's own code, "
         "all data and the renderer. Treat its misses as the least the console could see, and compare the "
         "layouts with each other.</p>"]
    if not results and not failed:
        h.append("<section><p>No block traces (pcsx_*.trc) were found.</p></section>")
    for r in results:
        title = r["name"] + (f", {r['disc']}" if r["disc"] else "")
        h.append(f"<section><h2>{escape(title)}</h2><ul>")
        h += [f"<li>{escape(line)}</li>" for line in summary(r)]
        h.append("</ul>")
        h += [f"<p class=warn>{escape(line)}</p>" for line in warnings(r)]
        if r["sims"]:
            h.append("<h3>Cache model, per vblank</h3><table><tr><th>Layout<th>Line fetches"
                     "<th>Instruction cache misses<th>L2 misses, 8 ways<th>L2 misses, 4 ways</tr>")
            for key, text in SCENARIOS:
                f, a, b, c = r["sims"][key]
                h.append(f"<tr><td>{escape(text)}<td>{f:,.0f}<td>{a:,.0f}<td>{b:,.0f}<td>{c:,.0f}</tr>")
            h.append("</table>")
        h.append("<h3>Traced vblanks</h3><table><tr><th>Vblank<th>Block entries<th>Distinct blocks"
                 "<th>Code KiB<th>Cache lines<th>Pages<th>Entries without code</tr>")
        for row in r["rows"]:
            h.append(f"<tr><td>{row['vsync']}{' (entries lost)' if row['lost'] else ''}<td>{row['entries']:,}"
                     f"<td>{row['blocks']:,}<td>{kib(row['code'])}<td>{row['lines']:,}<td>{row['pages']:,}"
                     f"<td>{row['unknown']:,}</tr>")
        h.append("</table></section>")
    for name, why in failed:
        h.append(f"<section><h2>{escape(name)}</h2><p class=warn>{escape(why)}</p></section>")
    path.write_text("\n".join(h), encoding="utf-8")


def write_csv(results, path):
    with path.open("w", newline="", encoding="utf-8") as stream:
        out = csv.writer(stream)
        out.writerow("file disc kind name entries distinct_blocks code_bytes cache_lines pages "
                     "line_fetches l1i_misses l2_misses_8way l2_misses_4way".split())
        for r in results:
            for row in r["rows"]:
                out.writerow([r["name"], r["disc"], "vblank", row["vsync"], row["entries"], row["blocks"],
                              row["code"], row["lines"], row["pages"], row["fetched"], "", "", ""])
            for key, _ in SCENARIOS:
                if key in r["sims"]:
                    f, a, b, c = r["sims"][key]
                    out.writerow([r["name"], r["disc"], "model", key, "", "", "", "", "",
                                  f"{f:.0f}", f"{a:.0f}", f"{b:.0f}", f"{c:.0f}"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path, help="trace files or folders")
    parser.add_argument("--out", type=Path, required=True, help="HTML report")
    parser.add_argument("--csv", type=Path, help="one row per traced vblank and per modelled layout")
    args = parser.parse_args()
    paths = []
    for item in args.inputs:
        paths += sorted(item.glob("*.trc")) if item.is_dir() else [item]
    results, failed = [], []
    for path in paths:
        try:
            trace = parse(path)
        except (ValueError, OSError) as error:
            failed.append((path.name, str(error)))
            continue
        trace["disc"] = disc_of(path)
        results.append(analyse(trace))
    write_html(results, failed, args.out)
    if args.csv:
        write_csv(results, args.csv)
    for r in results:
        print(f"{r['name']}{' ' + r['disc'] if r['disc'] else ''}:")
        for line in summary(r) + warnings(r):
            print("  " + line)
        for key, text in SCENARIOS:
            if key in r["sims"]:
                f, a, b, c = r["sims"][key]
                print(f"  {text}: {a:,.0f} instruction cache misses, {b:,.0f} L2 misses (8 ways), "
                      f"{c:,.0f} (4 ways) per vblank")
    for name, why in failed:
        print(f"{name}: {why}")
    if not paths:
        print("No block traces found.")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
