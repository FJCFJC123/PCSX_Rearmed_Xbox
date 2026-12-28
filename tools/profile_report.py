"""Analyze the PS1 Xbox vblank recorder. Python 3.9+, standard library only."""
import argparse
import csv
import json
import math
import re
import statistics
from collections import Counter
from html import escape
from pathlib import Path

if __package__:
    from . import jit_report, combined_report, device_report, pmc_report
else:
    import jit_report, combined_report, device_report, pmc_report

SCOPE = {
    "lightrec": ("Lightrec execution", "libpcsxcore/lightrec/plugin.c · lightrec_execute"),
    "compile": ("JIT compile", "lightrec/lightrec.c · lightrec_compile_block"),
    "predecode": ("Block preparation", "lightrec/lightrec.c · lightrec_precompile_block"),
    "gp0": ("GPU commands", "xbox_gpu_dx8_glue.c · renderer_do_cmd_list"),
    "texture": ("Cache refills", "xbox_gpu_dx8_glue.c · texture, index and palette misses"),
    "vram": ("VRAM updates", "xbox_gpu_dx8_glue.c · renderer_update_caches"),
    "spu": ("SPU mix", "dfsound/spu.c · timed do_samples"),
    "audio_out": ("Sound output", "xbox_sound.c · xdsound_feed"),
    "input": ("Controller reads", "xbox_input.c · PAD1_readPort"),
    "cd": ("Disc reads", "xbox_cdra.c · readTrack and readCDDA"),
    "display": ("Display setup", "xbox_gpu_dx8.cpp · flush, overlay and scene setup"),
    "replay": ("VRAM replay", "xbox_gpu_dx8.cpp · rt_flush"),
    "blit": ("Final copy", "xbox_gpu_dx8.cpp · rotating back buffer"),
    "present": ("Present", "xbox_gpu_dx8.cpp · Present including blocking"),
    "limiter": ("Pacing", "xbox_frametime.c · xbox_frame_limit"),
    "other": ("Unscoped", "Outside named scopes, including interpreter fallback and accounting"),
}
META = "schema build disc pal interpreter hle clock_mode pgxp video aspect hw_spu ram_mb window".split()
COUNTS = """lr_calls blocks recompiled code_bytes compile_fail invalidate_all lists words
prims tex_hits tex16_miss index_miss pal_miss tex_invalid pal_invalid tex_skips pal_fallback
uploads flushes feedback flips pad_reads sectors cdda_reads cd_errors mixes audio_bytes
audio_drops spu_desync resyncs reg_stores reg_temp_fail reg_out_fail reg_in_fail""".split()
FIELDS = set(META + COUNTS + "wall_us vsync max_compile_us max_compile_pc reg_fail_pc".split()
             + [name + "_us" for name in SCOPE])
ALERTS = "reg_in_fail reg_out_fail reg_temp_fail compile_fail tex_skips cd_errors audio_drops spu_desync resyncs".split()


# Extra times are already included in texture_us and other_us respectively.
REFILL_TIMES = ["idx_decode_us", "idx_flush_us", "idx_lock_us",
                "idx_swizzle_us", "idx_unlock_us", "pal_fill_us"]
PROBE_COUNTS = """idx4_miss idx_evict tex16_evict pal_evict idx_invalid idx_wide
idx_masked idx_wrap_missed idx_after_write idx_after_broad idx_after_evict
idx_alias idx_history_lost pal_wide pal_upgrade vram_writes idx_lock_fail idx_blocked""".split()
WAIT_COUNTS = ["wait_batches", "wait_loops"]
PROBE_FIELDS = set(REFILL_TIMES + PROBE_COUNTS + ["cache_probe_us", "idx_capacity", "idx_peak"])


def check_probe(d, line):
    if (sum(d[k] for k in REFILL_TIMES) > d["texture_us"] or d["cache_probe_us"] > d["other_us"]
            or d["idx_peak"] > d["idx_capacity"]
            or d["idx_wide"] + d["idx_masked"] > d["idx_invalid"]
            or d["idx_invalid"] > d["tex_invalid"] or d["pal_wide"] > d["pal_invalid"]
            or d["pal_evict"] > d["pal_miss"] or d["tex16_evict"] > d["tex16_miss"]
            or max(d["idx_evict"], d["idx4_miss"], d["idx_alias"], d["idx_lock_fail"],
                   d["idx_after_write"] + d["idx_after_broad"] + d["idx_after_evict"]) > d["index_miss"]
            or (d["index_miss"] > 0 and not d["idx_peak"])):
        raise ValueError(f"inconsistent cache measurements at line {line}")


def load(path):
    # One full schema 5 classification field can hold 4096 * 47 bytes.
    if csv.field_size_limit() < 262144:
        csv.field_size_limit(262144)
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        keys = set(reader.fieldnames or [])
        schema = {frozenset(FIELDS): 1, frozenset(FIELDS | PROBE_FIELDS): 2,
                  frozenset(FIELDS | PROBE_FIELDS | set(WAIT_COUNTS)): 3,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS): 4,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS): 5,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS |
                            combined_report.GENERAL_FIELDS): 6,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS |
                            combined_report.GENERAL_FIELDS | set(combined_report.AUDIT_COUNTS)): 7,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS |
                            combined_report.GENERAL_FIELDS | set(combined_report.AUDIT_COUNTS) |
                            set(device_report.FIELDS + device_report.SCREEN)): 8,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS |
                            combined_report.GENERAL_FIELDS | set(combined_report.AUDIT_COUNTS) |
                            set(device_report.FIELDS + device_report.SCREEN + device_report.BOOT)): 9,
                  frozenset(FIELDS | PROBE_FIELDS | jit_report.FIELDS | combined_report.FIELDS |
                            combined_report.GENERAL_FIELDS | set(combined_report.AUDIT_COUNTS) |
                            set(device_report.FIELDS + device_report.SCREEN + device_report.BOOT + device_report.MEMORY)): 10}
        # Schema 11 is schema 10 plus the event counter columns.
        schema[frozenset(next(k for k, v in schema.items() if v == 10) | set(pmc_report.FIELDS))] = 11
        schema = schema.get(frozenset(keys))
        if not schema or len(reader.fieldnames) != len(keys):
            raise ValueError("unexpected CSV header")
        rows = []
        used = tag_used = 0
        for i, raw in enumerate(reader, 2):
            if None in raw or None in raw.values() or len(rows) >= 600:
                raise ValueError(f"malformed row or excessive capture length at line {i}")
            d = {k: v if k in ("disc", "build", "jit_trace", *combined_report.PACKED) else int(v) for k, v in raw.items()}
            if d["schema"] != schema or any(not 0 <= n <= 0xffffffff for n in d.values() if isinstance(n, int)):
                raise ValueError(f"unsupported schema or value at line {i}")
            if not all(re.fullmatch(r"[A-Za-z0-9_]{1,12}", d[k]) for k in ("build", "disc")):
                raise ValueError("invalid build or disc identifier")
            if rows and (any(d[k] != rows[0][k] for k in META) or d["vsync"] != rows[-1]["vsync"]+1):
                raise ValueError(f"changed metadata or lost vblank at line {i}")
            if not d["wall_us"] or sum(d[k+"_us"] for k in SCOPE) != d["wall_us"]:
                raise ValueError(f"exclusive times do not balance at line {i}")
            if schema >= 2:
                check_probe(d, i)
            if schema == 3:
                batches, loops = d["wait_batches"], d["wait_loops"]
                if (not batches <= loops <= batches * 256 or
                        (loops and (d["disc"] != "SLUS01161" or d["pal"] or
                                    d["interpreter"] or d["hle"] or d["clock_mode"]))):
                    raise ValueError(f"inconsistent wait measurements at line {i}")
            if schema >= 4:
                used = jit_report.validate(d, used)
            if schema >= 5:
                if rows and d["pool_mode"] != rows[0]["pool_mode"]:
                    raise ValueError("compiler pool changed inside a capture")
                if schema >= 6:
                    combined_report.check_general(d, rows[0] if rows else d)
                tag_used = combined_report.validate(d, tag_used)
            if schema >= 8:
                device_report.validate(d, not rows)
                if schema >= 11:
                    pmc_report.validate(d)
                if rows and any(d[k] != rows[0][k] for k in device_report.output_fields(schema)):
                    raise ValueError(f"changed output size at line {i}")
            rows.append(d)
    if not rows or len(rows) != rows[0]["window"]:
        raise ValueError("incomplete window")
    return rows


def pct(values, fraction):
    return sorted(values)[math.ceil(len(values)*fraction)-1]


def eviction_ceiling(rows, fill, invalid, allowance=0):
    # At the final replacement the pool is full. Thus replacements up to
    # that point cannot exceed fills minus invalidations. Count each row's
    # fills first to cover unknown event order within a vblank.
    balance = peak = 0
    for row in rows:
        balance += row[fill]
        peak = max(peak, balance)
        balance -= row[invalid]
    return min(sum(r[fill] for r in rows), peak + allowance)


def cache_summary(rows, t):
    if rows[0]["schema"] == 1:
        # Specific to Old Core V3 with the upper-bank direct pool and P8 active.
        # Direct invalidations share a counter, but no more than 208 initial
        # direct entries can be lost when no new direct entries were decoded.
        if (rows[0]["build"] == "oldv3_" and rows[0]["ram_mb"] == 128
                and not t["tex16_miss"] and t["index_miss"]):
            return dict(index_ceiling=eviction_ceiling(rows, "index_miss", "tex_invalid", 208),
                        palette_ceiling=eviction_ceiling(rows, "pal_miss", "pal_invalid"))
        return None
    timings = {k: sum(r[k] for r in rows) for k in REFILL_TIMES}
    timings["remaining_us"] = sum(r["texture_us"] for r in rows) - sum(timings.values())
    return dict(times_us=timings, probe_us=sum(r["cache_probe_us"] for r in rows),
                capacity=max(r["idx_capacity"] for r in rows), peak=max(r["idx_peak"] for r in rows),
                free_fills=t["index_miss"] - t["idx_evict"],
                untracked=t["index_miss"]-t["idx_after_broad"]-t["idx_after_write"]-t["idx_after_evict"])


def summary(path, rows):
    meta = {k: rows[0][k] for k in META}
    target = 20000 if meta["pal"] else 1000000/60
    wall = [r["wall_us"] for r in rows]
    duration = sum(wall)/1000000
    counts = COUNTS + (PROBE_COUNTS if meta["schema"] >= 2 else [])
    if meta["schema"] == 3:
        counts += WAIT_COUNTS
    if meta["schema"] >= 4:
        counts += jit_report.COUNTS
    if meta["schema"] >= 6:
        counts += combined_report.GENERAL_COUNTS
        if meta["schema"] >= 7:
            counts += combined_report.AUDIT_COUNTS
        meta["run_mode"] = rows[0]["run_mode"]
    if meta["schema"] >= 5:
        counts += combined_report.COUNTS
        meta["pool_mode"] = rows[0]["pool_mode"]
    if meta["schema"] >= 8:
        meta.update({k: rows[0][k] for k in device_report.output_fields(meta["schema"])})
        counts += [k for k in device_report.FIELDS if k != "draw_peak_us"]
    total = {k: sum(r[k] for r in rows) for k in counts}
    # Use an operational threshold above timer quantization, separate from raw percentiles.
    late = [r for r in rows if r["wall_us"] > target + 1000]
    normal = [r for r in rows if r["wall_us"] <= target + 1000]
    scopes = {}
    for key in SCOPE:
        field = key+"_us"
        vals = [r[field] for r in rows]
        extra = None
        if late and normal:
            extra = (statistics.mean(r[field] for r in late) - statistics.mean(r[field] for r in normal))/1000
        scopes[key] = dict(mean=statistics.mean(vals)/1000, p95=pct(vals,.95)/1000,
                           peak=max(vals)/1000, late_extra=extra, share=100*sum(vals)/sum(wall))
    compiles = Counter(f"{r['max_compile_pc']:08X}" for r in rows if r["max_compile_us"])
    errors = [dict(vsync=r["vsync"], pc=f"{r['reg_fail_pc']:08X}") for r in rows
              if r["reg_temp_fail"] or r["reg_in_fail"] or r["reg_out_fail"]]
    spikes = []
    for r in sorted(rows, key=lambda d: d["wall_us"], reverse=True)[:10]:
        main = max((k for k in SCOPE if k != "limiter"), key=lambda k: r[k+"_us"])
        spikes.append(dict(vsync=r["vsync"], wall=r["wall_us"]/1000, largest=main,
                           ms=r[main+"_us"]/1000, blocks=r["blocks"], code_pc=(
                               f"{r['max_compile_pc']:08X}" if r["max_compile_us"] else "-"),
                           compile_ms=r["max_compile_us"]/1000, flips=r["flips"],
                           misses=r["tex16_miss"]+r["index_miss"]+r["pal_miss"],
                           drops=r["audio_drops"], sectors=r["sectors"]+r["cdda_reads"]))
    return dict(file=path.name, metadata=meta, start=rows[0]["vsync"], end=rows[-1]["vsync"],
                count=len(rows), seconds=duration, hz=len(rows)/duration, fps=total["flips"]/duration,
                no_flip=sum(not r["flips"] for r in rows), late=len(late), target=target/1000,
                p50=pct(wall,.5)/1000, p95=pct(wall,.95)/1000, p99=pct(wall,.99)/1000,
                worst=max(wall)/1000, active=statistics.mean(r["wall_us"]-r["limiter_us"] for r in rows)/1000,
                scopes=scopes, totals=total, spikes=spikes, reg_errors=errors, cache=cache_summary(rows, total),
                jit=jit_report.summary(rows) if meta["schema"] >= 4 else None,
                combined=combined_report.summary(rows) if meta["schema"] >= 5 else None,
                intervals=device_report.intervals(rows) if meta["schema"] >= 7 else None,
                device=device_report.summary(rows) if meta["schema"] >= 8 else None,
                compile_pcs=compiles.most_common(8))


def table(head, data):
    h = "".join(f"<th>{escape(str(x))}</th>" for x in head)
    rows = "".join("<tr>"+"".join(f"<td>{escape(str(x))}</td>" for x in row)+"</tr>" for row in data)
    return f'<div class="scroll"><table><thead><tr>{h}</tr></thead><tbody>{rows}</tbody></table></div>'


def cache_html(s):
    c, t = s["cache"], s["totals"]
    if not c:
        return ""
    n = t["index_miss"]
    if "index_ceiling" in c:
        maximum = c["index_ceiling"]
        return ("<h3>Texture cache / V3 estimate</h3>"
                f"<p>At least {n-maximum:,} of {n:,} index misses filled an empty or invalid slot. "
                f"At most {maximum:,} index fills and {c['palette_ceiling']:,} palette fills replaced live entries. "
                "These are conservative bounds from the running fill and invalidation counts. "
                "The index bound allows up to 208 older direct entries in the shared invalidation count. "
                "V3 cannot identify individual discarded keys.</p>")
    overview = [("Index refills", n), ("Using a vacant slot", c["free_fills"]),
                ("Replacing a live slot", t["idx_evict"]), ("4-bit / 8-bit", f"{t['idx4_miss']} / {n-t['idx4_miss']}"),
                ("16-bit refills / replacements", f"{t['tex16_miss']} / {t['tex16_evict']}"),
                ("Palette refills / replacements", f"{t['pal_miss']} / {t['pal_evict']}")]
    history = [("After source overlap", t["idx_after_write"]),
               ("After broad invalidation only", t["idx_after_broad"]),
               ("After eviction", t["idx_after_evict"]), ("No retained history", c["untracked"])]
    writes = [("Cache update calls", t["vram_writes"]), ("Index invalidations", t["idx_invalid"]),
              ("Outside source page", t["idx_wide"]), ("Excluded by texture window", t["idx_masked"]),
              ("Missed wrapped overlaps", t["idx_wrap_missed"]), ("Palette invalidations outside filled span", t["pal_wide"]),
              ("Refills with equivalent live key", t["idx_alias"])]
    times = c["times_us"]
    labels = ["Index unpack", "Batch flush", "LockRect", "Swizzle", "UnlockRect", "Palette fill", "Direct textures and residual"]
    details = table(["Refill stage", "Total ms", "Share of refills"],
                    [[name, f"{v/1000:.3f}", f"{100*v/max(1,sum(times.values())):.1f}%"]
                     for name,v in zip(labels,times.values())])
    warnings = ""
    for key in ("idx_history_lost", "idx_wrap_missed", "idx_lock_fail", "idx_blocked"):
        if t[key]:
            warnings += f'<p class="warn">{key} = {t[key]}</p>'
    occupancy = (f"Peak occupancy at an index refill was {c['peak']} of {c['capacity']} slots."
                 if n else "No index refill sampled occupancy.")
    return ("<h3>Texture cache / V4 measurements</h3>"
            f"<p>{occupancy} MIS counts index and direct refills. PMS counts palette refills.</p>"
            + warnings + table(["Slot selection", "Count"], overview)
            + table(["Earlier loss of the same index key", "Count"], history)
            + "<p>Slot selection and earlier key loss describe the same misses from two angles. "
            "A broad-only loss had no observed write to decoded source words through refill. "
            "History starts empty and holds 128 pending keys. An overlap does not prove bytes changed.</p>"
            + table(["Write and key observations", "Count"], writes) + details
            + f"<p>Probe bookkeeping measured {c['probe_us']/1000:.3f} ms inside unscoped time. "
            "The refill breakdown is already included in cache refills. Alias counts can overlap all loss categories.</p>")


def timeline(report, rows):
    height = 145
    scale = (height-5)/max(report["worst"],report["target"]*1.3)
    w = 1080/len(rows)
    svg = ['<svg viewBox="0 0 1080 150" role="img" aria-label="Vblank time by frame">']
    for i,r in enumerate(rows):
        ms = r["wall_us"]/1000
        work = ms-r["limiter_us"]/1000
        text = f'{r["vsync"]} · {ms:.2f} ms · {work:.2f} ms outside limiter · {r["flips"]} flips'
        svg.append(f'<g><title>{text}</title>')
        for y,h,c in [(ms,ms-work,"#b9c8d1"),(work,work,"#bb4e26" if ms>report["target"]+1 else "#00756c")]:
            svg.append(f'<rect x="{i*w:.2f}" y="{height-y*scale:.2f}" width="{w:.2f}" height="{h*scale:.2f}" fill="{c}"/>')
        svg.append("</g>")
    line = height-report["target"]*scale
    svg.append(f'<path d="M0 {line:.1f}H1080" stroke="#263750" stroke-dasharray="5 3"/></svg>')
    return "".join(svg)


def render(captures):
    html = ["""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PCSX Xbox performance captures</title>
<style>
body{font:15px/1.48 system-ui,sans-serif;background:#edf2f4;color:#192f42;max-width:1200px;margin:24px auto;padding:0 14px}
section,header{background:white;padding:20px;margin:18px 0;border:1px solid #cddadd;border-radius:10px}
h1,h2{letter-spacing:-.03em;margin:.1em 0}h3{margin-bottom:8px}p{max-width:99ch}
table{border-collapse:collapse;width:100%;font-size:14px;font-variant-numeric:tabular-nums}
th,td{padding:7px;text-align:right;border-bottom:1px solid #dfe7eb;white-space:nowrap}
th{background:#e2eeed}td:first-child,th:first-child{text-align:left}tr:hover{background:#eff9f8}
small{color:#476075}.scroll{overflow:auto}svg{width:100%;background:#f4f8fa}
summary{font-weight:650;cursor:pointer;margin:16px 0 6px}.warn{color:#9f3814;font-weight:600}
</style><header><h1>PCSX Xbox performance captures</h1>
<p>Each row covers a separate recording. Compare the same scene, settings and console.
Emulated vblanks and host Present calls can run at different rates.
Durations are milliseconds unless otherwise labeled. Work excludes the frame limiter and includes Present waits.</p>"""]
    reports = [s for s,_ in captures]
    if any(s["metadata"]["build"] == "fixture" for s in reports):
        html.append('<p class="warn">Synthetic test data included. These values are not hardware measurements.</p>')
    html.append(combined_report.comparison(captures, table))
    html.append(jit_report.index_html(reports, table))
    settings = {tuple(r["metadata"][k] for k in META if k not in ("schema","build","window")) for r in reports}
    if len(settings) > 1:
        html.append('<p class="warn">Disc or settings differ across recordings. These runs cannot isolate a branch effect.</p>')
    html.append(table("Capture Build Hz Flips/s Work p50 p95 p99 Worst Late Frames".split(),
                      [[s["file"],s["metadata"]["build"]]+[f"{s[k]:.2f}" for k in
                        ("hz","fps","active","p50","p95","p99","worst")]+[s["late"],s["count"]] for s in reports]))
    devices = [s for s in reports if s.get("device")]
    if devices:
        html.append(device_report.compare(devices, table))
    if len(reports)>1:
        html.append("<h3>Mean time per emulated vblank</h3>")
        html.append(table(["Scope"]+[s["file"] for s in reports],
                          [[v[0]]+[f"{s['scopes'][k]['mean']:.3f}" for s in reports] for k,v in SCOPE.items()]))
    html.append("</header>")
    for index, (s,rows) in enumerate(captures):
        m=s["metadata"]
        html.append(f'<section id="recording-{index}"><h2>{escape(s["file"])} · {m["disc"]} · {m["build"]}</h2>')
        html.append(f'<p>Vblanks {s["start"]}–{s["end"]} over {s["seconds"]:.2f} seconds. '
                    f'{s["no_flip"]} intervals without a flip. Late means over {s["target"]+1:.2f} ms, '
                    'allowing 1 ms for limiter quantization.</p>')
        html.append('<small>'+escape(" · ".join(f"{k} {m[k]}" for k in META[3:-1]))+'</small>')
        if m["schema"] == 3:
            t = s["totals"]
            html.append(f'<p>Driver 2 wait experiment &middot; {t["wait_batches"]:,} batches &middot; '
                        f'{t["wait_loops"]:,} loops advanced &middot; {41*t["wait_loops"]:,} guest cycles. '
                        'Zero loops means no shortcut ran during this capture.</p>')
        alerts=[f"{k} {s['totals'][k]}" for k in ALERTS if s["totals"][k]]
        if alerts:
            html.append('<p class="warn">'+" · ".join(alerts)+'</p>')
        if s["reg_errors"]:
            html.append("<h3>Register exhaustion</h3>"+table(["Vblank","Last failing block PC"],
                        [[e["vsync"],e["pc"]] for e in s["reg_errors"]]))
        if not m["interpreter"] and not s["totals"]["lr_calls"]:
            html.append('<p class="warn">No Lightrec execution calls observed. Check CPU selection and instrumentation.</p>')
        html.append("<h3>Frame time</h3>"+timeline(s,rows))
        html.append("<small>Green shows work. Orange indicates a late interval. Gray shows pacing. "
                    "The dashed line marks the nominal refresh budget. Hover for detail.</small>")
        html.append(device_report.render_intervals(s, table))
        if s.get("device"):
            html.append(device_report.render(s, rows, table))
        if s.get("combined"):
            html.append(combined_report.render(s, table))
        if s.get("jit"):
            html.append(jit_report.render(s, table))
        html.append(cache_html(s))
        html.append("<h3>Exclusive time by scope</h3><p>Late shift compares mean cost on late vblanks with the remaining vblanks. "
                    "Positive values suggest where to investigate. A call can wait on other hardware.</p>")
        order=sorted(SCOPE,key=lambda k:-s["scopes"][k]["mean"])
        html.append(table(["Scope","Mean","p95","Peak","Share","Late shift","Probe"],
                          [[SCOPE[k][0],f'{t["mean"]:.3f}',f'{t["p95"]:.3f}',f'{t["peak"]:.3f}',
                            f'{t["share"]:.1f}%',"-" if t["late_extra"] is None else f'{t["late_extra"]:+.3f}',
                            SCOPE[k][1]] for k in order for t in [s["scopes"][k]]]))
        html.append("<h3>Slowest vblanks</h3>")
        html.append(table(["Vblank","Wall","Largest outside limiter","Time","Blocks","Peak PC","Peak JIT","Refills","Reads","Drops","Flips"],
                          [[v["vsync"],f'{v["wall"]:.3f}',SCOPE[v["largest"]][0],f'{v["ms"]:.3f}',
                            v["blocks"],v["code_pc"],f'{v["compile_ms"]:.3f}',v["misses"],
                            v["sectors"],v["drops"],v["flips"]] for v in s["spikes"]]))
        if s["compile_pcs"]:
            html.append("<p>Blocks most often responsible for the longest compile of a vblank &nbsp; "+
                        " · ".join(f"{pc} × {n}" for pc,n in s["compile_pcs"])+"</p>")
        html.append("<details><summary>All event counters</summary>"+table(["Event","Total","Per vblank"],
                    [[k,v,f'{v/s["count"]:.3f}'] for k,v in s["totals"].items()])+"</details></section>")
    return "".join(html)+"</html>"


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files",nargs="+",type=Path,help="Capture CSV files or folders")
    parser.add_argument("--out",type=Path,default=Path("profile-report.html"))
    parser.add_argument("--json",type=Path)
    parser.add_argument("--jit-csv", type=Path, help="Export one record per captured JIT attempt")
    for kind in ("pool", "tags", "reads", "waits", "device"):
        parser.add_argument("--"+kind+"-csv", type=Path, help="Export "+kind+" records")
    args=parser.parse_args()
    exports = {kind: getattr(args, kind+"_csv") for kind in ("pool", "tags", "reads", "waits", "device")}
    outputs = [p.resolve() for p in [args.jit_csv, *exports.values()] if p]
    if len(set(outputs)) != len(outputs) or any(p.suffix.lower() != ".csv" for p in outputs):
        parser.error("choose distinct .csv outputs")
    if args.jit_csv and args.jit_csv.suffix.lower() != ".csv":
        parser.error("use a .csv path for --jit-csv")
    if args.out.suffix.lower()!=".html" or (args.json and args.json.suffix.lower()!=".json"):
        parser.error("use .html and .json output names")
    captures=[]
    for entry in args.files:
        for p in sorted(entry.glob("*.csv")) if entry.is_dir() else [entry]:
            if p.resolve() in outputs:
                parser.error("choose a CSV output path outside the input files")
            try:
                rows=load(p)
            except (OSError,ValueError,csv.Error) as e:
                parser.error(f"{p}: {e}")
            s=summary(p,rows)
            captures.append((s,rows))
            print(f'{p.name}  {s["count"]} vblanks  {s["hz"]:.2f} Hz  {s["fps"]:.2f} flips/s  '
                  f'p95 {s["p95"]:.3f} ms  p99 {s["p99"]:.3f} ms  late {s["late"]}')
    if not captures:
        parser.error("no captures found")
    if args.jit_csv:
        jit_report.write_events(args.jit_csv, captures)
    for kind, path in exports.items():
        if path:
            combined_report.export(path, captures, kind)
    args.out.write_text(render(captures),encoding="utf-8")
    if args.json:
        args.json.write_text(json.dumps([s for s,_ in captures],indent=2)+"\n",encoding="utf-8")


if __name__=="__main__":
    main()
