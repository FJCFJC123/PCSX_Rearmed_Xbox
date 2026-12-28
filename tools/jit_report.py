"""Decode the optional single-threaded Lightrec trace (Xbox CSV schemas 4 to 6)."""
import csv
import re
from collections import Counter, defaultdict
from html import escape

PARTS = ["jit_realize_us", "jit_buffer_us", "jit_emit_us", "jit_finish_us"]
PHASES = ["Build", "Realize", "Buffer", "Emit", "Finish"]
COUNTS = ["jit_prepares", "jit_first_pass", "jit_stale", "jit_retag",
          "jit_covered", "jit_alloc_retry", "jit_omitted"]
FIELDS = set(PARTS + COUNTS + ["jit_trace"])
CAPACITY = 2048
RECORD = re.compile(r"[0-9A-F]{8}:[0-9A-F]{8}:[0-9A-F]{8}:[0-9A-F]{4}:[0-9A-F]{8}:[0-9A-F]{2}")


def phases(row):
    values = [row[k] for k in PARTS]
    return [row["compile_us"] - sum(values), *values]


def decode(row):
    if row["jit_trace"]:
        for text in row["jit_trace"].split("|"):
            if not RECORD.fullmatch(text):
                raise ValueError(f"malformed JIT trace at vblank {row['vsync']}")
            yield tuple(int(t, 16) for t in text.split(":"))


def validate(row, used):
    n = row["blocks"] + row["compile_fail"]
    records = list(decode(row))
    omitted = row["jit_omitted"]
    bad = (len(records) != min(n, (2688 if row["schema"] >= 8 else CAPACITY)-used) or len(records)+omitted != n
           or row["recompiled"] > row["blocks"] or min(phases(row)) < 0
           or row["max_compile_us"] > row["compile_us"] + len(PARTS)+1)
    totals = Counter()
    peak = 0
    matched = False
    for pc, _, us, _, size, flags in records:
        if flags > 15 or us > row["max_compile_us"] or (flags & 4 and size):
            bad = True
        peak = max(peak, us)
        if pc == row["max_compile_pc"] and us == row["max_compile_us"]:
            matched = True
        totals["compile_us"] += us
        if flags & 4:
            totals["compile_fail"] += 1
        else:
            totals["blocks"] += 1
            totals["recompiled"] += flags & 1
            totals["code_bytes"] += size
    for k in ("blocks", "compile_fail", "recompiled", "code_bytes"):
        if totals[k] > row[k] or (not omitted and totals[k] != row[k]):
            bad = True
    # The parts use rounded clock boundaries. Attempts round independently.
    tolerance = (len(records)+1)//2 + len(PARTS)+1
    if totals["compile_us"] > row["compile_us"] + tolerance:
        bad = True
    if not omitted and (abs(totals["compile_us"]-row["compile_us"]) > tolerance or
                        peak != row["max_compile_us"] or (peak and not matched)):
        bad = True
    if not n and (row["max_compile_us"] or row["compile_us"]):
        bad = True
    if bad:
        raise ValueError(f"inconsistent JIT trace at vblank {row['vsync']}")
    return used + len(records)


def events(rows):
    previous = {}
    for row in rows:
        for seq, (pc, fingerprint, us, ops, size, flags) in enumerate(decode(row), 1):
            prior = previous.get(pc)
            match = "unseen" if prior is None else "same" if prior == fingerprint else "changed"
            previous[pc] = fingerprint
            yield dict(vsync=row["vsync"], attempt=seq, pc=f"{pc:08X}", block_hash=f"{fingerprint:08X}",
                       previous_hash=match, compile_us=us, guest_ops=ops, code_bytes=size,
                       replaced=int(bool(flags & 1)), requested=int(bool(flags & 2)),
                       failed=int(bool(flags & 4)), fully_tagged=int(bool(flags & 8)))


def write_events(path, captures):
    fields = ("file build disc vsync attempt pc block_hash previous_hash compile_us guest_ops "
              "code_bytes replaced requested failed fully_tagged").split()
    with path.open("w", encoding="utf-8", newline="") as stream:
        out = csv.DictWriter(stream, fieldnames=fields)
        out.writeheader()
        for s, rows in captures:
            if s["metadata"]["schema"] >= 4:
                for e in events(rows):
                    out.writerow(dict(file=s["file"], build=s["metadata"]["build"],
                                      disc=s["metadata"]["disc"], **e))


def summary(rows):
    entries = list(events(rows))
    totals = dict(zip(PHASES, map(sum, zip(*(phases(r) for r in rows)))))
    pcs = defaultdict(Counter)
    for e in entries:
        c = pcs[e["pc"]]
        c["attempts"] += 1
        c["total_us"] += e["compile_us"]
        c["peak_us"] = max(c["peak_us"], e["compile_us"])
        c["replacement_attempts"] += e["replaced"]
        c["hash_changes"] += e["previous_hash"] == "changed"
    repeated = [dict(pc=pc, **c) for pc, c in pcs.items() if c["attempts"] > 1]
    repeated.sort(key=lambda x: -x["total_us"])
    spikes = []
    for i, r in sorted(enumerate(rows), key=lambda t: -t[1]["compile_us"]):
        if not r["compile_us"] or len(spikes) == 10:
            break
        nxt = rows[i+1] if i+1 < len(rows) else None
        spikes.append(dict(vsync=r["vsync"], work_us=r["wall_us"]-r["limiter_us"],
                           compile_us=r["compile_us"], peak_pc=f'{r["max_compile_pc"]:08X}',
                           peak_us=r["max_compile_us"], blocks=r["blocks"], replacements=r["recompiled"],
                           failed=r["compile_fail"], reset=r["resyncs"], drops=r["audio_drops"],
                           next_limiter_us=nxt["limiter_us"] if nxt else None,
                           next_drops=nxt["audio_drops"] if nxt else None,
                           phases_us=dict(zip(PHASES, phases(r)))))
    return dict(phases_us=totals, captured=len(entries), unique_pcs=len(pcs),
                omitted=sum(r["jit_omitted"] for r in rows), repeated=repeated[:12], spikes=spikes,
                replacements_us=sum(e["compile_us"] for e in entries if e["replaced"] and not e["failed"]),
                fresh_us=sum(e["compile_us"] for e in entries if not e["replaced"] and not e["failed"]),
                failures_us=sum(e["compile_us"] for e in entries if e["failed"]),
                slowest=sorted(entries, key=lambda e: -e["compile_us"])[:12])


def render(s, table):
    info, counters = s["jit"], s["totals"]
    def ms(us):
        return f"{us/1000:.3f}" if us is not None else "-"
    html = ["<h3>Lightrec compilation</h3>"]
    if info["omitted"]:
        html.append(f'<p class="warn">Detail buffer full. {info["omitted"]:,} attempts omitted. '
                    'Phase totals and vblank counters still cover the whole recording.</p>')
    html.append(f'<p>{info["captured"]:,} attempts recorded at {info["unique_pcs"]:,} guest addresses. '
                f'Successful compiles with no prior JIT on the block took {ms(info["fresh_us"])} ms. '
                f'Replacements took {ms(info["replacements_us"])} ms. '
                f'Failed attempts took {ms(info["failures_us"])} ms.</p>')
    html.append(table(["Block preparations", "First passes", "Changed blocks", "Tag requests",
                       "Covered blocks", "Buffer retries"], [[counters[k] for k in COUNTS[:-1]]]))
    html.append(table(["Compile total", *PHASES],
                      [[ms(sum(info["phases_us"].values())), *map(ms, info["phases_us"].values())]]))
    html.append("<small>Build includes block setup and intermediate instructions. Realize is Lightning preparation. "
                "Buffer includes data and code storage. Emit writes native code. Finish includes installation and cleanup. "
                "These five parts already count toward compile time. Predecode is separate.</small>")
    if info["spikes"]:
        html.append("<h3>Vblanks with the most compilation</h3>")
        html.append(table(["Vblank", "Work", "Compile", "Blocks", "Replaced", "Failed", "Peak PC", "Peak ms",
                           *PHASES, "Resets", "Next limiter", "Drops", "Next drops"],
                          [[r["vsync"], ms(r["work_us"]), ms(r["compile_us"]), r["blocks"], r["replacements"],
                            r["failed"], r["peak_pc"], ms(r["peak_us"]), *map(ms, r["phases_us"].values()),
                            r["reset"], ms(r["next_limiter_us"]), r["drops"],
                            "-" if r["next_drops"] is None else r["next_drops"]] for r in info["spikes"]]))
    if info["repeated"]:
        html.append("<h3>Repeated addresses by total compile time</h3>")
        html.append(table(["Guest PC","Attempts","Replacements tried","Hash changes","Total ms","Peak ms"],
                          [[r["pc"],r["attempts"],r["replacement_attempts"],r["hash_changes"],
                            ms(r["total_us"]),ms(r["peak_us"])] for r in info["repeated"]]))
        html.append("<small>History begins with this capture. A repeated address can belong to a new block. "
                    "A changed hash indicates a different guest block fingerprint, which can include a change in length.</small>")
    if info["slowest"]:
        html.append("<details><summary>Slowest individual compilations</summary>")
        html.append(table(["Vblank","PC","Compile ms","Guest ops","Output bytes","Previous hash",
                           "Replacing","Requested","Fully tagged","Failed"],
                          [[r["vsync"],r["pc"],ms(r["compile_us"]),r["guest_ops"],r["code_bytes"],
                            r["previous_hash"],r["replaced"],r["requested"],r["fully_tagged"],r["failed"]]
                           for r in info["slowest"]]))
        html.append("</details>")
    return "".join(html)


def index_html(reports, table):
    latest = [(i, s) for i, s in enumerate(reports) if s.get("jit")]
    if not latest:
        return ""
    data = []
    for i, s in latest:
        info = s["jit"]
        parts = info["phases_us"]
        peak = info["spikes"][0] if info["spikes"] else None
        mode = s["metadata"].get("run_mode")
        data.append([s["file"], s["metadata"]["disc"], s["metadata"].get("pool_mode","-"),
                     ("Base","Fast","Wait")[mode] if mode is not None else "-", s["totals"]["blocks"],
                     s["totals"]["recompiled"], info["omitted"],
                     f'{sum(parts.values())/1000:.3f}', max(parts, key=parts.get) if sum(parts.values()) else "-",
                     peak["vsync"] if peak else "-", f'{peak["compile_us"]/1000:.3f}' if peak else "-"])
    links = " &middot; ".join(f'<a href="#recording-{i}">{escape(s["file"])}</a>' for i, s in latest)
    return ("<h2>Lightrec traces</h2><p>Jump to a recording &nbsp; " + links + "</p>"
            + table(["Capture", "Disc", "Pool", "Mode", "Blocks", "Replaced", "Omitted", "Compile ms", "Largest stage",
                     "Peak vblank", "Peak vblank JIT ms"], data)
            + "<small>Peak vblank ranks total compilation across all blocks. "
              "Open a recording to compare individual blocks, repeated addresses and limiter recovery.</small>")
