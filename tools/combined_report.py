"""Schemas 5 through 10, combined Lightrec and general wait probes."""
import csv
import re
from collections import Counter, defaultdict
from statistics import median

if __package__:
    from . import jit_report as jit, device_report
else:
    import jit_report as jit, device_report

COUNTS = ['hw_reads', 'jit_tags', 'tag_omitted']
PACKED = ('pool_trace', 'tag_trace', 'hw_trace')
FIELDS = set(COUNTS + ['pool_mode', *PACKED])
WIDTHS = {'pool_trace': (8, 8, 8), 'tag_trace': (8, 8, 4, 8, 8, 2, 8),
          'hw_trace': (8, 8, 8, 8, 8, 2, 8, 8, 8)}
TAG_LIMIT = 4096
RUN = 12
MODES = ('Base', 'Fast', 'Wait')
GENERAL_COUNTS = ['fast_reads','wait_batches','wait_cycles','gpu_loops','vsync_loops']
AUDIT_COUNTS = ['cd_loops','mix_catchups','hw_fallbacks','cursor_laps']
GENERAL_FIELDS = set(GENERAL_COUNTS + ['run_mode'])


def check_general(r, first):
    mode, batches = r['run_mode'], r['wait_batches']
    gpu, sync = r['gpu_loops'], r['vsync_loops']
    cd = r.get('cd_loops', 0)
    gpu_cycles = r['wait_cycles'] - 41*sync - 6*cd
    if (mode not in range(3) or mode != first['run_mode'] or
            r['pool_mode'] != 256 or r['fast_reads'] > r['hw_reads'] or
            (not mode and r['fast_reads']) or
            (batches and (mode != 2 or r['interpreter'] or r['pgxp'] > 1)) or
            batches > r['fast_reads'] or
            not batches <= gpu+sync+cd <= batches*256 or
            not 5*gpu <= gpu_cycles <= 6*gpu):
        raise ValueError(f"inconsistent generic waits at vblank {r['vsync']}")


def waits(rows):
    for r in rows:
        if r['schema'] >= 6:
            yield {k:r.get(k,'') for k in ['vsync','hw_reads',*GENERAL_COUNTS,*AUDIT_COUNTS,'spu_us','audio_out_us','lightrec_us',
                                    'compile_us','wall_us','limiter_us','flips','audio_drops','resyncs']}


def unpack(row, name):
    widths = WIDTHS[name]
    if not row[name]:
        return
    for item in row[name].split('|'):
        if len(item) != sum(widths) or not re.fullmatch('[0-9A-F]+', item):
            raise ValueError(f"malformed {name} at vblank {row['vsync']}")
        data, start = [], 0
        for w in widths:
            data.append(int(item[start:start+w], 16))
            start += w
        yield tuple(data)


def validate(r, used):
    mode = r['pool_mode']
    pools = list(unpack(r, 'pool_trace'))
    attempts = list(jit.decode(r))
    tags = list(unpack(r, 'tag_trace'))
    reads = list(unpack(r, 'hw_trace'))
    n = r['blocks'] + r['compile_fail']
    missed = r['tag_omitted']
    bad = (mode not in (256, 1024) or len(pools) != len(attempts) or
           len(tags) != min(r['jit_tags'], TAG_LIMIT-used) or
           len(tags)+missed != r['jit_tags'] or
           r['jit_retag'] > r['jit_tags'])
    for (us, nodes, calls), a in zip(pools, attempts):
        expected = 1024*calls if mode == 1024 else min(calls, 2)*256 + (calls >= 3)*512 + max(0, calls-3)*1024
        if us > a[2] or nodes != expected:
            bad = True
    if not r['jit_omitted'] and abs(sum(x[0] for x in pools)-jit.phases(r)[0]) > len(pools)+5:
        bad = True
    prev = requests = 0
    for _, _, _, _, _, flags, after in tags:
        if flags & ~0x3f or flags & 15 not in (1, 2, 6) or not prev <= after <= n:
            bad = True
        prev = after
        requests += bool(flags & 16)
    if not requests <= r['jit_retag'] <= requests+missed:
        bad = True
    total = r['hw_reads']
    if len(reads) not in (min(RUN, total), RUN*2) or (total >= 2*RUN+127 and len(reads) != 2*RUN):
        bad = True
    for i, (ordinal, _, _, _, _, width, value, _, _) in enumerate(reads):
        if (ordinal > total or width not in (8, 16, 32) or value >= (1 << width) or
                (i < RUN and ordinal != i+1) or (i == RUN and ordinal <= RUN) or
                (i > RUN and ordinal != reads[i-1][0]+1)):
            bad = True
    if bad:
        raise ValueError(f"inconsistent combined probes at vblank {r['vsync']}")
    return used + len(tags)


def tags(rows):
    for r in rows:
        for j, (pc, h, slot, op, addr, flags, after) in enumerate(unpack(r, 'tag_trace'), 1):
            yield dict(vsync=r['vsync'], sequence=j, after_attempt=after,
                       pc=f'{pc:08X}', block_hash=f'{h:08X}', slot=slot,
                       slot_pc=f'{(pc+4*slot)&0xffffffff:08X}', opcode=f'{op:08X}',
                       address=f'{addr:08X}', mode={1:'direct', 2:'hardware', 6:'direct_hw'}[flags & 15],
                       new_request=int(bool(flags & 16)), prior_jit=int(bool(flags & 32)))


def blocks(rows):
    # Associate observed transitions with the next compile at that PC and
    # fingerprint. Clear on each attempt. Missing or stale observations
    # cannot prove the cause of a recompile.
    history = defaultdict(list)
    attempts = iter(jit.events(rows))
    for r in rows:
        t = iter(tags([r]))
        change = next(t, None)
        for j, (build, nodes, calls) in enumerate(unpack(r, 'pool_trace')):
            while change and change['after_attempt'] <= j:
                history[change['pc'], change['block_hash']].append(change)
                change = next(t, None)
            a = next(attempts)
            prior = history.pop((a['pc'], a['block_hash']), [])
            req = [x for x in prior if x['new_request']]
            trigger = req[-1] if req and a['requested'] else {}
            yield dict(**a, build_us=build, nodes=nodes, node_pools=calls, observed_tags=len(prior),
                       observed_requests=len(req), latest_request_slot_pc=trigger.get('slot_pc',''),
                       latest_request_vsync=trigger.get('vsync',''))
        while change:
            history[change['pc'], change['block_hash']].append(change)
            change = next(t, None)


def samples(rows):
    for r in rows:
        window = []
        for i, (number, pc, ra, op, addr, width, val, cycle, deadline) in enumerate(unpack(r, 'hw_trace')):
            if i % RUN == 0:
                window.clear()
            key = pc, ra, op, addr, width
            previous = next((s for s in reversed(window) if s[0] == key), None)
            gap = number - previous[1] if previous else 0
            delta = (cycle - previous[3]) & 0xffffffff if previous else ''
            room = (deadline - cycle) & 0xffffffff
            yield dict(vsync=r['vsync'], hw_reads=r['hw_reads'], run=i//RUN+1, ordinal=number,
                       dispatch_pc=f'{pc:08X}', ra=f'{ra:08X}', opcode=f'{op:08X}',
                       address=f'{addr:08X}', width=width, value=f'{val:08X}', cycle=cycle,
                       next_event=deadline, cycles_left=room if room < 0x80000000 else 0,
                       read_gap=gap, cycle_gap=delta, same_value=int(previous[2] == val) if previous else '',
                       lightrec_us=r['lightrec_us'], compile_us=r['compile_us'])
            window.append((key, number, val, cycle))


def summary(rows):
    compiles = list(blocks(rows))
    transitions = Counter((x['mode'], x['prior_jit'], x['new_request']) for x in tags(rows))
    hits, same, seen = Counter(), Counter(), Counter()
    for x in samples(rows):
        key = x['dispatch_pc'], x['ra'], x['address'], x['width'], x['opcode']
        seen[key] += 1
        if x['read_gap']:
            shape = key + (x['read_gap'], x['cycle_gap'])
            hits[shape] += 1
            same[shape] += x['same_value']
    return dict(mode=rows[0]['pool_mode'], sampled=sum(seen.values()), repeated=sum(hits.values()),
                patterns=[dict(dispatch=key[0], ra=key[1], address=key[2], width=key[3], op=key[4],
                               gap=key[5], cycles=key[6], hits=n, stable=same[key])
                          for key, n in hits.most_common(10)],
                tag_modes=[dict(mode=m, prior=p, request=q, count=n)
                           for (m,p,q),n in transitions.most_common()],
                tagged_replacements=sum(1 for x in compiles if x['replaced'] and x['latest_request_slot_pc']),
                pools=sum(x['node_pools'] for x in compiles), nodes=sum(x['nodes'] for x in compiles),
                build_us=sum(x['build_us'] for x in compiles))


def render(s, table):
    d, totals = s['combined'], s['totals']
    title = f"V11 · {MODES[s['metadata']['run_mode']]}" if 'run_mode' in s['metadata'] else 'V10'
    if s['metadata']['schema'] == 7:
        title = title.replace('V11', 'Audit V12')
    if s['metadata']['schema'] == 8:
        title = title.replace('V11', 'Probe V25')
    if s['metadata']['schema'] == 9:
        title = title.replace('V11', 'Vertex V26')
    if s['metadata']['schema'] == 10:
        title = title.replace('V11', {'pace28_':'Pace V28', 'trim29_':'Trim V29', 'view30_':'View V30', 'link31_':'Link V31', 'link32_':'Link V32', 'link33_':'Link V33', 'pcsx_':'PCSX Xbox'}.get(s['metadata']['build'], 'Lean V27'))
    parts = [f"<h3>{title} · {d['mode']} initial nodes</h3>",
             f"<p>{d['pools']:,} compiler pools · {d['nodes']:,} nodes · "
             f"{d['build_us']/1000:.3f} ms building recorded blocks. "
             f"{totals['jit_tags']:,} classifications created {totals['jit_retag']:,} new requests. "
             f"{d['tagged_replacements']:,} recorded replacements have a preceding request "
             "at the same PC and fingerprint within the capture.</p>"]
    if 'run_mode' in s['metadata']:
        parts.append(table(['Fast reads','Wait batches','GPU loops','VSync loops','Guest cycles advanced'],
                           [[f'{totals[k]:,}' for k in ['fast_reads','wait_batches','gpu_loops',
                                                       'vsync_loops','wait_cycles']]]))
        parts.append('<small>Fast reads still call the hardware handler. Cycles advanced measure guest work '
                     'skipped during this recording. They do not measure host time saved.</small>')
    if 'cd_loops' in totals:
        parts.append(table(['CD waits','Extra mixes','HW voice fallbacks','Possible audio underruns'],
                           [[f'{totals[k]:,}' for k in AUDIT_COUNTS]]))
        parts.append('<small>V12 SPU time includes catch-up mixing and hardware voice updates. '
                     'A cursor lap is a diagnostic estimate. It may coincide with a dropped feed.</small>')
    if totals['tag_omitted'] or totals['jit_omitted']:
        parts.append(f'<p class="warn">Missing {totals["tag_omitted"]} tag records and '
                     f'{totals["jit_omitted"]} block records. Detail totals are partial.</p>')
    if d['tag_modes']:
        parts.append(table(['Access mode','Old JIT','New request','Observed tags'],
                           [[t['mode'], t['prior'], t['request'], t['count']] for t in d['tag_modes']]))
    parts.append(f"<h3>Repeated hardware reads</h3><p>{totals['hw_reads']:,} callbacks · "
                 f"{d['sampled']:,} read samples · {d['repeated']:,} repeated sites inside contiguous runs.</p>")
    if d['patterns']:
        parts.append(table(['Dispatch PC','RA','Address','Bits','Opcode','Read gap','Guest cycles','Repeats','Same value'],
                           [[p[k] for k in ('dispatch','ra','address','width','op','gap','cycles','hits','stable')]
                            for p in d['patterns']]))
    parts.append('<small>Read gaps count callbacks within a sample. Dispatch PC identifies execution context. '
                 'RA is a register snapshot. A repeated value does not establish a safe wait. '
                 'Tag links are observations within this file only.</small>')
    return ''.join(parts)


def comparison(captures, table):
    # Compare like compiled work. Give each distinct signature one vote.
    groups = defaultdict(lambda: defaultdict(lambda: defaultdict(list)))
    for s, rows in captures:
        if not s.get('combined'):
            continue
        r = rows[0]
        k = tuple(r[x] for x in ('disc','build','pal','interpreter','hle','clock_mode','pgxp',
                                'video','aspect','hw_spu','ram_mb')) + (r.get('run_mode'),r['vsync']==2)
        for x in blocks(rows):
            if not x['failed']:
                sig = tuple(x[v] for v in ('pc','block_hash','guest_ops','code_bytes','replaced','requested','fully_tagged'))
                groups[k][sig][r['pool_mode']].append(x)
    data = []
    for key, sigs in groups.items():
        for small in (True, False):
            pairs = [g for sig,g in sigs.items() if len(g)==2 and (sig[2]<32)==small]
            if not pairs:
                continue
            def avg(mode, field):
                return f"{sum(median(x[field] for x in g[mode]) for g in pairs)/len(pairs):.2f}"
            data.append([key[0],key[1], 'Boot' if key[-1] else 'Later', '<32' if small else '32+', len(pairs),
                         *[avg(m, field) for field in ('build_us','compile_us','nodes') for m in (1024,256)]])
    if not data:
        return ''
    return ('<h2>V10 · Matching compiler work</h2><p>Each pair of columns shows 1024 first, then 256. '
            'Means of per-signature medians for matching settings, PC, fingerprint, ops, output length and flags. '
            'Keep different machines in separate folders. Similar blocks can occur in unrelated scenes.</p>' +
            table(['Disc','Build','Sample','Ops','Shared','Build µs 1024','256','JIT µs 1024','256','Nodes 1024','256'],data))


def export(path, captures, kind):
    generator, columns = {
        'device': (device_report.export_rows, ' '.join(device_report.SCREEN + device_report.BOOT + device_report.MEMORY + device_report.CONTEXT + device_report.FIELDS)),
        'waits': (waits, 'hw_reads fast_reads wait_batches wait_cycles gpu_loops vsync_loops cd_loops mix_catchups hw_fallbacks cursor_laps spu_us audio_out_us lightrec_us compile_us wall_us limiter_us flips audio_drops resyncs'),
        'pool': (blocks, 'attempt pc block_hash previous_hash compile_us guest_ops code_bytes replaced requested failed fully_tagged build_us nodes node_pools observed_tags observed_requests latest_request_slot_pc latest_request_vsync'),
        'tags': (tags, 'sequence after_attempt pc block_hash slot slot_pc opcode address mode new_request prior_jit'),
        'reads': (samples, 'hw_reads run ordinal dispatch_pc ra opcode address width value cycle next_event cycles_left read_gap cycle_gap same_value lightrec_us compile_us')
    }[kind]
    with path.open('w', newline='', encoding='utf-8') as f:
        out = csv.DictWriter(f, fieldnames=('file build disc pool_mode run_mode vsync '+columns).split())
        out.writeheader()
        for s, rows in captures:
            if s.get('combined'):
                for x in generator(rows):
                    out.writerow(dict(file=s['file'], build=rows[0]['build'], disc=rows[0]['disc'],
                                      pool_mode=rows[0]['pool_mode'], run_mode=rows[0].get('run_mode',''), **x))
