"""Stock Xbox diagnostics in schemas 8 to 10. Extra spans overlap the primary timers."""
FIELDS = """draw_calls draw_us draw_peak_us vertex_bytes upload_bytes band_pixels
readback_us open_checks open_pending end_checks end_pending gte_calls gte_samples
gte_sample_us hw_samples hw_sample_us before_vbl before_us before_flips""".split()
SCREEN = ["fb_width", "fb_height"]
CONTEXT = """wall_us flips prims lightrec_us gp0_us texture_us idx_lock_us
compile_us limiter_us display_us replay_us blit_us present_us fast_reads feedback""".split()


BOOT = "boot_video mode_attempt mode_result video_flags bb_width bb_height vertex_heap".split()
MEMORY = "pgxp_requested pgxp_bytes free_min_kib free_samples band_failures".split()
PGXP = ('Off','Geometry','Memory','Full')
MODES = {0:"480 SD", 1:"720p", 2:"1080i"}


def output_fields(schema):
    return SCREEN + (BOOT if schema >= 9 else []) + (MEMORY if schema >= 10 else [])


def validate(r, first):
    if r['schema'] >= 10:
        if (r['pgxp_requested'] > 3 or r['pgxp'] > 3 or
                (not r['free_samples'] and r['free_min_kib']) or
                r['free_min_kib'] > r['ram_mb']*1024 or r['pgxp_bytes'] > r['ram_mb']*1048576):
            raise ValueError(f"invalid memory diagnostic at vblank {r['vsync']}")
    if r['schema'] >= 9 and (r['mode_attempt'] not in MODES or r['video_flags'] > 15
                             or r['vertex_heap'] > 3 or bool(r['bb_width']) != bool(r['bb_height'])):
        raise ValueError(f"invalid display diagnostic at vblank {r['vsync']}")
    if (bool(r['fb_width']) != bool(r['fb_height']) or r['open_pending'] > r['open_checks'] or r['end_pending'] > r['end_checks']
            or r['end_checks'] > r['flips'] or r['open_checks'] > r['draw_calls']
            or r['draw_peak_us'] > r['draw_us']
            or (not r['draw_calls'] and (r['draw_us'] or r['vertex_bytes']))
            or r['gte_samples'] > r['gte_calls'] or r['hw_samples'] > r['fast_reads']
            or (not r['gte_samples'] and r['gte_sample_us'])
            or (not r['hw_samples'] and r['hw_sample_us'])
            or any(r[k] > r['wall_us'] for k in ('draw_us','readback_us','gte_sample_us','hw_sample_us'))
            or r['before_vbl'] >= 120 or (not first and r['before_vbl'])
            or bool(r['before_vbl']) != bool(r['before_us'])
            or (not r['before_vbl'] and r['before_flips'])):
        raise ValueError(f"inconsistent device probes at vblank {r['vsync']}")


def export_rows(rows):
    for r in rows:
        if r['schema'] >= 8:
            yield {k: r[k] for k in ['vsync', *output_fields(r['schema']), *CONTEXT, *FIELDS]}


def summary(rows):
    t = {k: sum(r[k] for r in rows) for k in FIELDS + CONTEXT}
    # Counts by presentation can differ from counts by vblank. A batch can
    # already be queued at start or be awaiting the next flip at stop.
    def div(a, b):
        return a / b if b else None
    d = dict(before_fps=div(t['before_flips']*1e6, t['before_us']),
             before_hz=div(t['before_vbl']*1e6, t['before_us']),
             draw_ms_per_vbl=t['draw_us']/1000/len(rows),
             draw_us_per_batch=div(t['draw_us'], t['draw_calls']),
             peak_draw_us=max(r['draw_peak_us'] for r in rows),
             readback_ms_per_vbl=t['readback_us']/1000/len(rows),
             open_fraction=div(t['open_pending'], t['open_checks']),
             end_fraction=div(t['end_pending'], t['end_checks']),
             draw_ms_per_flip=div(t['draw_us']/1000, t['flips']),
             batch_count_per_flip=div(t['draw_calls'], t['flips']),
             draw_us_per_kib=div(t['draw_us']*1024, t['vertex_bytes']),
             vertex_bytes_per_flip=div(t['vertex_bytes'], t['flips']),
             upload_bytes_per_flip=div(t['upload_bytes'], t['flips']),
             # One 32-bit source sample and one 32-bit destination pixel.
             band_bytes_per_flip=div(t['band_pixels']*8, t['flips']))
    for name, full in [('gte', 'gte_calls'), ('hw', 'fast_reads')]:
        n = t[name+'_samples']
        d[name+'_est_ms_per_vbl'] = (t[name+'_sample_us']*t[full]/n/len(rows)/1000
                                    if n >= 64 else None)
    return d


def render(s, rows, table):
    t, d = s['totals'], s['device']
    def fmt(v, scale=1):
        return f'{v/scale:,.3f}' if v is not None else 'n/a'
    def pending(prefix):
        n = t[prefix+'_checks']
        if not n:
            return 'No checks'
        p = t[prefix+'_pending']
        return f'{p:,} of {n:,} ({100*p/n:.1f}%)'
    parts = ['<h3>Xbox GPU queue and CPU submission</h3>']
    if rows[0]['fb_width']:
        parts.append(f"<p>Output buffer {rows[0]['fb_width']} &times; {rows[0]['fb_height']} pixels.</p>")
    parts.append(display_info(s['metadata']))
    if t['before_vbl']:
        parts.append(table(['Window','Vblanks','Vblanks/s','Flips/s'],[
            ['Before R3', t['before_vbl'], fmt(d['before_hz']), fmt(d['before_fps'])],
            ['Recording', len(rows), fmt(s['hz']), fmt(s['fps'])]]))
        parts.append('<small>For a recorder overhead check, hold the same view before and during R3. '
                     'Movement, loading, compilation and frame pacing can change these rates.</small>')
    parts.append(table(['Prior frame still pending','Observations'],[
        ['First geometry batch after Present', pending('open')],
        ['Before next pre-Present marker', pending('end')]]))
    parts.append('<small>Each marker follows drawing and precedes Present. A pending marker shows '
                 'outstanding work at that instant. It cannot identify the cause or measure GPU utilization. '
                 'Frames without geometry skip the first check.</small>')
    parts.append(table(['CPU work','Calls','Samples','ms / vblank'],[
        ['Screen batch setup and draw', t['draw_calls'], 'All', fmt(d['draw_ms_per_vbl'])],
        ['Wait for snapshot readback', '','All', fmt(d['readback_ms_per_vbl'])],
        ['GTE including PGXP (estimate)',t['gte_calls'],t['gte_samples'],fmt(d['gte_est_ms_per_vbl'])],
        ['Fast register callbacks (estimate)',t['fast_reads'],t['hw_samples'],fmt(d['hw_est_ms_per_vbl'])]]))
    parts.append(f'<p>Mean submission {fmt(d["draw_us_per_batch"])} &micro;s per batch. '
                 f'Longest batch {d["peak_draw_us"]:,} &micro;s. '
                 'These times overlap the main scopes. Jittered samples include timing overhead. '
                 'Estimates require at least 64 samples.</p>')
    parts.append('<h3>Memory traffic per display flip</h3>')
    parts.append(table(['Tracked path','KiB / flip'], [
        ['Screen vertex payload',fmt(d['vertex_bytes_per_flip'],1024)],
        ['Texture, palette and image uploads',fmt(d['upload_bytes_per_flip'],1024)],
        ['Display band copies, nominal read + write',fmt(d['band_bytes_per_flip'],1024)]]))
    parts.append('<small>Payload sizes only. Cache effects, scanout, overdraw, other GPU accesses '
                 'and CPU traffic are outside these counts. Compare matching views at different '
                 'resolutions to investigate pixel costs.</small>')
    worst = sorted(rows, key=lambda r:r['draw_us'], reverse=True)[:5]
    parts.append(table(['Vblank','Wall ms','Batches','Submit ms','Peak batch ms','Upload KiB','JIT ms'],[
        [r['vsync'],fmt(r['wall_us'],1000),r['draw_calls'],fmt(r['draw_us'],1000),
         fmt(r['draw_peak_us'],1000),fmt(r['upload_bytes'],1024),fmt(r['compile_us'],1000)]
        for r in worst]))
    return ''.join(parts)


def intervals(rows):
    """Group whole vblanks following one flip through the next flip."""
    groups = {}
    start = None
    for i, r in enumerate(rows):
        if not r['flips']:
            continue
        if r['flips'] != 1:
            start = None
            continue
        if start is not None:
            part = rows[start:i+1]
            work = sum(q['wall_us']-q['limiter_us'] for q in part)
            budget = len(part)*1000000/(50 if r['pal'] else 60)
            compile_us = sum(q['compile_us'] for q in part)
            group = groups.setdefault((len(part), compile_us >= 1000), {})
            group['count'] = group.get('count', 0) + 1
            group['over'] = group.get('over', 0) + int(work > budget)
            for key in ('wall_us','limiter_us','lightrec_us','gp0_us','texture_us','compile_us'):
                group[key] = group.get(key, 0) + sum(q[key] for q in part)
        start = i+1
    return [dict(vblanks=k[0], heavy_jit=k[1], **g) for k,g in sorted(groups.items())]


def render_intervals(s, table):
    groups = s.get('intervals')
    if not groups:
        return ''
    def line(g):
        n = g['count']
        ms = lambda k: g[k]/n/1000
        return [g['vblanks'], '1 ms or more' if g['heavy_jit'] else 'Under 1 ms', n, g['over'],
                f"{ms('wall_us')-ms('limiter_us'):.2f}",
                *[f'{ms(k):.2f}' for k in ('lightrec_us','gp0_us','texture_us','compile_us','limiter_us')]]
    return ('<h3>Steady work and compilation spikes</h3>'
            '<p>Each sample covers whole vblanks after a flip through the next flip. '
            'The first partial interval and ambiguous multiple flips are excluded. '
            'Over budget counts intervals where work alone exceeded the nominal time for those vblanks. '
            'Work excludes the limiter. Times are means per interval in ms.</p>' +
            table(['Vblanks','JIT time','Intervals','Over budget','Work','Lightrec','GP0','Refills','JIT','Limiter'],
                  [line(g) for g in groups]))


def display_info(m):
    out = []
    if m['fb_height'] != {0:480, 1:720, 2:1080}.get(m['video']):
        out.append(f'<p class="warn">Selected {MODES.get(m["video"],"unknown")}. '
                   f'The renderer used {m["fb_width"]} &times; {m["fb_height"]}.</p>')
    if m['schema'] >= 9:
        flags = [name for i,name in enumerate(('480p','720p','1080i','widescreen'))
                 if m['video_flags'] & (1 << i)]
        back = f'{m["bb_width"]} &times; {m["bb_height"]}' if m['bb_width'] else 'unavailable'
        origin = ['both contiguous', 'texture vertices on heap', 'flat vertices on heap',
                  'both on heap'][m['vertex_heap']]
        out.append(f'<p>Boot setting {MODES.get(m["boot_video"],"unknown")}. '
                   f'First attempt {MODES[m["mode_attempt"]]}, result 0x{m["mode_result"]:08X}. '
                   f'Advertised flags {", ".join(flags) or "none"}. '
                   f'Device backbuffer {back}. Cached vertex arrays, {origin}.</p>')
        if m['bb_width'] and (m['bb_width'],m['bb_height']) != (m['fb_width'],m['fb_height']):
            out.append('<p class="warn">The device and renderer dimensions differ.</p>')
    if m['schema'] >= 10:
        low = f"{m['free_min_kib']:,} KiB" if m['free_samples'] else "no samples"
        out.append(f"<p>PGXP requested {PGXP[m['pgxp_requested']]}, active {PGXP[m['pgxp']]}. "
                   f"PGXP allocation {m['pgxp_bytes']/1048576:.2f} MiB. "
                   f"Lowest sampled free physical RAM {low} over {m['free_samples']:,} presentations. "
                   f"Second display page allocation failures during capture {m['band_failures']:,}.</p>")
        if m['pgxp'] != m['pgxp_requested'] or m['band_failures'] or (m['pgxp'] and not m['pgxp_bytes']):
            out.append('<p class="warn">Check PGXP mode and display allocation before comparing FPS.</p>')
    return ''.join(out)


def compare(reports, table):
    data = []
    def fmt(value, scale=1):
        return 'n/a' if value is None else f'{value/scale:.2f}'
    for s in reports:
        m, d, t = s['metadata'], s['device'], s['totals']
        data.append([s['file'],m['disc'],MODES.get(m['video'],'unknown'),
                     f"{m['fb_width']} x {m['fb_height']}",fmt(s['fps']),
                     fmt(d['batch_count_per_flip']),fmt(d['vertex_bytes_per_flip'],1024),
                     fmt(d['draw_ms_per_flip']),fmt(d['draw_us_per_kib']),
                     f"{t['end_pending']} / {t['end_checks']}",PGXP[m['pgxp']] if m['pgxp']<4 else '?',
                     m['free_min_kib'] if m.get('free_samples') else 'n/a'])
    return ('<h3>Vertex submission and display mode</h3>'
            '<p>Match output dimensions, scene, batch count and vertex volume when comparing builds. '
            'CPU submission includes setup and driver waits. Cost per KiB includes fixed batch costs '
            'and cannot measure physical bandwidth.</p>' +
            table(['File','Disc','Selected','Renderer','FPS','Batches / flip','KiB / flip',
                   'Submit ms / flip','Submit us / KiB','Pending / checked','PGXP','Min free KiB'],data))
