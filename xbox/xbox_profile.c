/* Bounded, single-threaded Xbox profiling. No allocation or file I/O in a
 * measured interval. One interval ends immediately after each EmuUpdate limiter.
 * Clocks are elapsed host time, including any stalls inside the labelled calls. */
#include "xbox_profile.h"
#ifdef PSX_PROFILE
#include <string.h>
#include <stdio.h>
#ifndef XP_HOST_TEST
#include <xtl.h>
#endif

#ifndef XP_BUILD
#define XP_BUILD local
#endif
#define XP_STR1(x) #x
#define XP_STR(x) XP_STR1(x)
#define XP_DEPTH 16
typedef unsigned __int64 xp_ticks;

struct frame {
    unsigned wall_us, time[XP_ZONE_COUNT];
    struct xp_counts events;
    unsigned max_compile_pc, max_compile_us;
#ifdef XP_JIT_TRACE
    xp_ticks sample_ticks;
#endif
};
static struct frame frames[XP_CAPACITY];
#ifdef XP_JIT_TRACE
/* Single-threaded compiler. Keep records in completion order. Even if the
 * detail buffer fills, every vblank still has totals, phases and a peak. */
#ifdef XP_PROBE
#define JIT_CAPACITY 2688
#else
#define JIT_CAPACITY 2048
#endif
struct jit_attempt {
    xp_ticks ticks;
    unsigned pc, hash, bytes;
    unsigned short ops, flags;
#ifdef XP_COMBINED
    xp_ticks build;
    unsigned nodes, pools;
#endif
};
static struct jit_attempt attempts[JIT_CAPACITY];
static unsigned attempt_count, phase, input_hash, input_flags, input_ops;
#ifndef XP_COMBINED
typedef char capture_memory_limit[sizeof(frames) + sizeof(attempts) <= 272 * 1024 ? 1 : -1];
#endif
#elif defined(XP_DRIVER2_WAIT)
#include "xbox_driver2_wait.h"
struct d2_wait_state xp_d2_wait;
typedef char capture_memory_limit[sizeof(frames) <= 196 * 1024 ? 1 : -1];
#else
typedef char capture_memory_limit[sizeof(frames) <= 192 * 1024 ? 1 : -1];
#endif
struct xp_counts xp_events;
int xp_recording;
unsigned xp_capture_id;
char xp_drive;
const char *xp_io_stage;
unsigned xp_io_error;
unsigned xp_done, xp_file, xp_error, xp_lr_avg, xp_jit_avg;
static char attempt_drive;
static unsigned stack[XP_DEPTH], depth, peak_pc, serial;
static unsigned session_vblank, start_vblank;
unsigned xp_cpu_percent = 100;
unsigned xp_vblank_count(void) { return session_vblank; }
static int requested, held, started;
static xp_ticks cost[XP_ZONE_COUNT], last, clock_start, freq, stamp_start;
static xp_ticks compile_start, peak_ticks;
static char metadata[160];
typedef char profile_tag_limit[sizeof(XP_STR(XP_BUILD)) <= 13 ? 1 : -1];

/* Keep the first error on ties. A write failure is more useful than the
 * directory errors from trying absent fallback drives afterwards. */
static int io_failed(unsigned code, const char *stage, unsigned detail)
{
    if (code > xp_error) {
        xp_error = code;
        xp_drive = attempt_drive;
        xp_io_stage = stage;
        xp_io_error = detail;
    }
    return 0;
}
#ifdef XP_HOST_TEST
#include "profile_host.h"
#else
/* Original Xbox has a single CPU. Use the TSC for relative shares and a
 * separate QPC observation per vblank for the wall time. No assumed MHz. */
static __forceinline xp_ticks stamp(void)
{
    unsigned lo, hi;
    __asm {
        rdtsc
        mov lo, eax
        mov hi, edx
    }
    return ((xp_ticks)hi << 32) | lo;
}
static xp_ticks wall(void) { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
static xp_ticks frequency(void) { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v.QuadPart; }

#ifdef XP_PMC
/* Pentium III event counters. Titles run in ring 0, so WRMSR and RDPMC need
 * no kernel help. PerfEvtSel0/1 are MSRs 0x186/0x187 and the counters are
 * 0xC1/0xC2. The single enable bit (22) lives in PerfEvtSel0 and gates both.
 * Keep each privileged instruction outside the SEH frame of the probe. */
static __declspec(noinline) void pmc_wrmsr(unsigned msr, unsigned value)
{
    __asm {
        mov ecx, msr
        mov eax, value
        xor edx, edx
        wrmsr
    }
}
static __forceinline unsigned pmc_read(unsigned n)
{
    unsigned lo;
    __asm {
        mov ecx, n
        rdpmc
        mov lo, eax
    }
    return lo;
}
static void pmc_stop(void) { pmc_wrmsr(0x186, 0); }
static void pmc_select(unsigned sel0, unsigned sel1)
{
    pmc_stop();
    pmc_wrmsr(0x187, sel1 | 0x30000);   /* count ring 0 and ring 3 */
    pmc_wrmsr(0xC1, 0);
    pmc_wrmsr(0xC2, 0);
    pmc_wrmsr(0x186, sel0 | 0x430000);  /* same, plus enable */
}
static __declspec(noinline) int pmc_cpu_ok(void)
{
    unsigned b, c, d, sig;
    __asm {
        xor eax, eax
        cpuid
        mov b, ebx
        mov c, ecx
        mov d, edx
        mov eax, 1
        cpuid
        mov sig, eax
    }
    /* GenuineIntel, family 6. Other processors use different registers. */
    return b == 0x756E6547 && d == 0x49656E69 && c == 0x6C65746E && ((sig >> 8) & 15) == 6;
}
static __declspec(noinline) unsigned pmc_sample(void) { return pmc_read(0); }
/* An emulator may reject RDPMC or leave the counter stopped. Either way the
 * capture continues with the counter columns at zero. The Xbox libraries
 * have no compiler exception support, so register a frame by hand. The
 * handler only steps over a faulting WRMSR (0F 30) or RDPMC (0F 33). */
static volatile unsigned pmc_faults;
static EXCEPTION_DISPOSITION __cdecl pmc_fault(EXCEPTION_RECORD *record, void *frame,
                                               CONTEXT *context, void *dispatch)
{
    const unsigned char *code = (const unsigned char *)context->Eip;
    (void)frame; (void)dispatch;
    if ((record->ExceptionFlags & 6) || code[0] != 0x0F || (code[1] != 0x30 && code[1] != 0x33))
        return ExceptionContinueSearch;
    ++pmc_faults;
    context->Eip += 2;
    return ExceptionContinueExecution;
}
#pragma warning(push)
#pragma warning(disable: 4733)  /* a hand-written frame is the point */
static __declspec(noinline) int pmc_probe(void)
{
    struct { void *next; void *handler; } frame;
    volatile unsigned spin;
    unsigned a, b;
    if (!pmc_cpu_ok()) return 0;
    frame.handler = (void *)pmc_fault;
    pmc_faults = 0;
    __asm {
        mov eax, fs:[0]
        mov frame.next, eax
        lea eax, frame
        mov fs:[0], eax
    }
    pmc_select(0xC0, 0xC2);
    a = pmc_sample();
    for (spin = 0; spin < 64; ++spin) {}
    b = pmc_sample();
    pmc_stop();
    __asm {
        mov eax, frame.next
        mov fs:[0], eax
    }
    return !pmc_faults && a != b;
}
#pragma warning(pop)
#endif

static HANDLE output;
static char output_path[] = "D:\\PS1Prof\\" XP_STR(XP_BUILD) "0000.csv";

static int open_capture(void)
{
    char dir[] = "D:\\PS1Prof";
    unsigned next;
    dir[0] = output_path[0] = attempt_drive;
    if (!CreateDirectory(dir, NULL)) {
        DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
            return io_failed(1, "DIR", error);
    }
    /* The previous drive's final slot does not exhaust other drives. */
    for (next = serial < 9999 ? serial + 1 : 1; next <= 9999; ++next) {
        unsigned i, id = next;
        DWORD error;
        for (i = 0; i < 4; ++i) {
            output_path[sizeof(output_path) - 6 - i] = (char)('0' + id % 10);
            id /= 10;
        }
        output = CreateFileA(output_path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (output != INVALID_HANDLE_VALUE) {
            serial = next;
            return 1;
        }
        error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
            return io_failed(1, "OPEN", error);
    }
    return io_failed(1, "LIMIT", 9999);
}
static int write_bytes(const char *data, unsigned n)
{
    DWORD sent = 0;
    if (!WriteFile(output, data, n, &sent, NULL))
        return io_failed(2, "WRITE", GetLastError());
    if (sent != n) return io_failed(2, "SHORT", n - sent);
    return 1;
}
static int close_capture(int complete)
{
    if (!CloseHandle(output)) return io_failed(2, "CLOSE", GetLastError());
    /* Only the incomplete file just created by our own CREATE_NEW. */
    if (!complete) DeleteFileA(output_path);
    return complete;
}
#ifdef XP_TRACE
PVOID WINAPI MmGetPhysicalAddress(PVOID Base);
static HANDLE trace_file;
static void *trace_alloc(unsigned bytes)
{
    return VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
static void trace_release(void *p) { VirtualFree(p, 0, MEM_RELEASE); }
extern unsigned xbox_codepage_phys(const void *p);   /* 0 unless p is in the 4 MB code pages */
static unsigned trace_phys(const void *p)
{
    unsigned at = xbox_codepage_phys(p);
    return at ? at : (unsigned)MmGetPhysicalAddress((PVOID)p);
}
/* Same drive and number as the capture just saved, with another extension. */
static void trace_name(const char *extension)
{
    memcpy(output_path + sizeof(output_path) - 4, extension, 3);
}
static int trace_open(void)
{
    trace_name("trc");
    trace_file = CreateFileA(output_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (trace_file != INVALID_HANDLE_VALUE) return 1;
    trace_name("csv");
    return 0;
}
static int trace_write(const void *data, unsigned n)
{
    DWORD sent = 0;
    return WriteFile(trace_file, data, n, &sent, NULL) && sent == n;
}
static void trace_close(int complete)
{
    if (!CloseHandle(trace_file)) complete = 0;
    if (!complete) DeleteFileA(output_path);
    trace_name("csv");
}
#endif
#endif

#ifdef XP_PMC
/* Two counters, so rotate one event pair per vblank. A 600-vblank capture
 * gives every pair 50 evenly spaced vblanks of the same scene. Each entry is
 * event | unit mask << 8. Codes are from the P6 family event table. */
#define PMC_SETS 12
static const unsigned short pmc_events[PMC_SETS][2] = {
    { 0x00C0, 0x00C2 },  /*  1 INST_RETIRED          UOPS_RETIRED */
    { 0x00C4, 0x00C5 },  /*  2 BR_INST_RETIRED       BR_MISS_PRED_RETIRED */
    { 0x00C9, 0x00CA },  /*  3 BR_TAKEN_RETIRED      BR_MISS_PRED_TAKEN_RET */
    { 0x0080, 0x0081 },  /*  4 IFU_IFETCH            IFU_IFETCH_MISS */
    { 0x0085, 0x0086 },  /*  5 ITLB_MISS             IFU_MEM_STALL */
    { 0x0043, 0x0045 },  /*  6 DATA_MEM_REFS         DCU_LINES_IN */
    { 0x0F28, 0x0F29 },  /*  7 L2_IFETCH             L2_LD */
    { 0x0024, 0x0F2A },  /*  8 L2_LINES_IN           L2_ST */
    { 0x00A2, 0x00D2 },  /*  9 RESOURCE_STALLS       PARTIAL_RAT_STALLS */
    { 0x0003, 0x00E2 },  /* 10 LD_BLOCKS             BTB_MISSES */
    { 0x0048, 0x00E6 },  /* 11 DCU_MISS_OUTSTANDING  BACLEARS */
    { 0x0079, 0x00D0 },  /* 12 CPU_CLK_UNHALTED      INST_DECODED */
};
enum { PMC_LR, PMC_GPU, PMC_REST, PMC_GROUPS };
static unsigned pmc_acc[PMC_GROUPS][2], pmc_last[2], pmc_set;
static int pmc_state;  /* 0 untested, 1 counting, -1 unavailable */

/* Same exclusive attribution as the clock. The renderer group matches the
 * scopes whose times the reader adds up: gp0, texture, vram, display, replay,
 * blit and present, with the cache refill parts already folded into texture. */
static unsigned pmc_group(unsigned zone)
{
    if (zone == XP_lightrec) return PMC_LR;
#ifdef XP_GTE_PROBE
    /* Diagnostic build: the renderer columns hold the GTE calls alone
     * (see xp_gte_enter), so the renderer joins everything else. */
    return PMC_REST;
#endif
    if (zone == XP_gp0 || zone == XP_texture || zone == XP_vram ||
        (zone >= XP_display && zone <= XP_present) ||
        (zone >= XP_idx_decode && zone <= XP_pal_fill)) return PMC_GPU;
    return PMC_REST;
}
static void pmc_arm(unsigned set)
{
    pmc_set = set % PMC_SETS;
    memset(pmc_acc, 0, sizeof(pmc_acc));
    pmc_select(pmc_events[pmc_set][0], pmc_events[pmc_set][1]);
    pmc_last[0] = pmc_read(0);
    pmc_last[1] = pmc_read(1);
}
/* Counts are below 2^32 per vblank, so the low word and modular
 * subtraction are enough. */
static void pmc_charge(unsigned zone)
{
    unsigned a = pmc_read(0), b = pmc_read(1), g = pmc_group(zone);
    pmc_acc[g][0] += a - pmc_last[0];
    pmc_acc[g][1] += b - pmc_last[1];
    pmc_last[0] = a;
    pmc_last[1] = b;
}
#ifdef XP_GTE_PROBE
/* Counter events inside GTE calls, reported in the renderer columns.
 * Lightrec's columns then exclude them. The clocks are not touched. */
void xp_gte_enter(void)
{
    if (xp_recording && pmc_state > 0) pmc_charge(XP_lightrec);
}
void xp_gte_leave(void)
{
    if (xp_recording && pmc_state > 0) {
        unsigned a = pmc_read(0), b = pmc_read(1);
        pmc_acc[PMC_GPU][0] += a - pmc_last[0];
        pmc_acc[PMC_GPU][1] += b - pmc_last[1];
        pmc_last[0] = a;
        pmc_last[1] = b;
    }
}
#endif
#endif

/* Flush once the sample window is closed. Never truncate an earlier capture.
 * A truncated file lacks the final row count and is rejected by the reader. */
static char buffer[8192];
static unsigned used;
static int flush_buffer(void)
{
    int ok = !used || write_bytes(buffer, used);
    used = 0;
    return ok;
}
static void text(const char *s)
{
    while (*s) buffer[used++] = *s++;
}
static void number(unsigned value)
{
    char reversed[10];
    int n = 0;
    buffer[used++] = ',';
    do { reversed[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (n) buffer[used++] = reversed[--n];
}
#ifdef XP_JIT_TRACE
/* After recording only. Each block uses 43 ASCII characters and one
 * separator at most. Even a full trace in one row fits a CSV field. */
static void hex_field(unsigned value, int digits)
{
    while (digits) buffer[used++] = "0123456789ABCDEF"[(value >> (4 * --digits)) & 15];
}
static int dump_attempts(const struct frame *f, unsigned *cursor)
{
    unsigned i, count = f->events.blocks + f->events.compile_fail - f->events.jit_omitted;
    if (*cursor + count > attempt_count) return io_failed(2, "TRACE", 0);
    buffer[used++] = ',';
    for (i = 0; i < count; ++i) {
        const struct jit_attempt *a = &attempts[(*cursor)++];
        unsigned us = (unsigned)((a->ticks * f->wall_us + f->sample_ticks / 2) / f->sample_ticks);
        if (used > sizeof(buffer) - 64 && !flush_buffer()) return 0;
        if (i) buffer[used++] = '|';
        hex_field(a->pc, 8); buffer[used++] = ':';
        hex_field(a->hash, 8); buffer[used++] = ':';
        hex_field(us, 8); buffer[used++] = ':';
        hex_field(a->ops, 4); buffer[used++] = ':';
        hex_field(a->bytes, 8); buffer[used++] = ':';
        hex_field(a->flags, 2);
    }
    return 1;
}
#endif
#ifdef XP_COMBINED
#include "xbox_combined.h"
#endif
#ifdef XP_PROBE
/* Compare a manual recording to the last 60-119 unrecorded vblanks.
 * Keep two buckets, no ring buffer. Never include the synchronous file save. */
static xp_ticks quiet_start, previous_start, sampled[XP_SPANS], draw_peak;
static unsigned quiet_n, previous_n, previous_flips, before_n, before_us, before_flips;
static unsigned sample_rng;
unsigned xp_next_gte, xp_next_hw, xp_quiet_flips, xp_fb_width, xp_fb_height;
unsigned xp_boot_video, xp_mode_attempt, xp_mode_result, xp_video_flags, xp_bb_width, xp_bb_height, xp_vertex_heap;
unsigned xp_pgxp_requested, xp_pgxp_bytes, xp_band_failures;
static unsigned free_min_kib, free_samples;

/* Reuse the free RAM sample taken for the overlay. Aggregate per capture
 * so this does not enlarge the per-vblank recorder or poll the kernel. */
void xp_note_memory(unsigned free_kib)
{
    if (!xp_recording) return;
    if (!free_samples || free_kib < free_min_kib) free_min_kib = free_kib;
    ++free_samples;
}

static void quiet_reset(void)
{
    quiet_start = previous_start = 0;
    quiet_n = previous_n = previous_flips = xp_quiet_flips = 0;
}
static void quiet_tick(void)
{
    xp_ticks q = wall();
    if (!quiet_start || q <= quiet_start || q - quiet_start > 30 * freq) {
        quiet_reset();
        quiet_start = q;
    } else {
        ++quiet_n;
        if (quiet_n == 60) {
            previous_start = quiet_start;
            previous_n = quiet_n;
            previous_flips = xp_quiet_flips;
            quiet_n = xp_quiet_flips = 0;
            quiet_start = q;
        }
    }
    if (requested) {
        xp_ticks start = previous_n ? previous_start : quiet_start;
        before_n = previous_n + quiet_n;
        before_flips = previous_flips + xp_quiet_flips;
        before_us = freq && before_n ? (unsigned)(((q-start)*1000000 + freq/2)/freq) : 0;
        if (!before_us) before_n = before_flips = 0;
        quiet_reset();
    }
}

/* Jitter the selection to avoid repeatedly timing the same opcode in a loop.
 * Keep the hardware-pattern sampler's random sequence completely independent. */
static unsigned next_gap(void)
{
    sample_rng = 1664525u * sample_rng + 1013904223u;
    return 1 + (sample_rng >> 26);
}
xp_ticks xp_probe_start(void) { return stamp(); }
void xp_probe_end(unsigned id, xp_ticks start)
{
    xp_ticks now = stamp(), dt;
    if (!xp_recording || start < stamp_start || now < start || id >= XP_SPANS) return;
    dt = now - start;
    sampled[id] += dt;
    if (id == XP_DRAW) {
        ++xp_events.draw_calls;
        if (dt > draw_peak) draw_peak = dt;
    } else if (id == XP_GTE) {
        ++xp_events.gte_samples;
        xp_next_gte = xp_events.gte_calls + next_gap();
    } else if (id == XP_HW) {
        ++xp_events.hw_samples;
        xp_next_hw = xp_events.fast_reads + next_gap();
    }
}
static unsigned span_us(xp_ticks value, xp_ticks elapsed, xp_ticks ticks)
{
    if (value > ticks) value = ticks;
    return (unsigned)((value * elapsed + ticks / 2) / ticks);
}
#endif
static int dump_rows(void)
{
    unsigned i, j;
#ifdef XP_JIT_TRACE
    unsigned cursor = 0;
#ifdef XP_COMBINED
    unsigned tag_cursor = 0, first;
#endif
#endif
    used = 0;
#define XP_TIME_HEADER(x) "," #x "_us"
#define XP_COUNT_HEADER(x) "," #x
    text("schema,build,disc,pal,interpreter,hle,clock_mode,pgxp,video,aspect,hw_spu,ram_mb,"
         "window,vsync,wall_us" XP_SCOPES(XP_TIME_HEADER) XP_COUNTS(XP_COUNT_HEADER)
#ifdef XP_COMBINED
         XP_COMBINED_COUNTS(XP_COUNT_HEADER)
#endif
#ifdef XP_PROBE
         ",before_vbl,before_us,before_flips,fb_width,fb_height"
         ",boot_video,mode_attempt,mode_result,video_flags,bb_width,bb_height,vertex_heap"
         ",pgxp_requested,pgxp_bytes,free_min_kib,free_samples,band_failures"
#endif
         ",max_compile_pc,max_compile_us"
#ifdef XP_JIT_TRACE
         ",jit_trace"
#ifdef XP_COMBINED
         ",pool_trace,tag_trace,hw_trace"
#endif
#endif
         "\r\n");
#undef XP_TIME_HEADER
#undef XP_COUNT_HEADER
    for (i = 0; i < xp_done; ++i) {
        const struct frame *f = &frames[i];
        /* Metadata <= 160 bytes plus <= 170 integers at <= 11 bytes each.
         * The optional trace streams separately through the same buffer. */
        if (used > sizeof(buffer) - 2304 && !flush_buffer()) return 0;
        text(metadata);
        number(xp_done);
        number(start_vblank + i);
        number(f->wall_us);
        for (j = 0; j < XP_ZONE_COUNT; ++j) number(f->time[j]);
#define XP_VALUE(x) number(f->events.x);
        XP_COUNTS(XP_VALUE)
#ifdef XP_COMBINED
        XP_COMBINED_COUNTS(XP_VALUE)
        first = cursor;
#endif
#undef XP_VALUE
#ifdef XP_PROBE
        number(i ? 0 : before_n);
        number(i ? 0 : before_us);
        number(i ? 0 : before_flips);
        number(xp_fb_width); number(xp_fb_height);
        number(xp_boot_video); number(xp_mode_attempt); number(xp_mode_result); number(xp_video_flags);
        number(xp_bb_width); number(xp_bb_height); number(xp_vertex_heap);
        number(xp_pgxp_requested); number(xp_pgxp_bytes); number(free_min_kib);
        number(free_samples); number(xp_band_failures);
#endif
        number(f->max_compile_pc);
        number(f->max_compile_us);
#ifdef XP_JIT_TRACE
        if (!dump_attempts(f, &cursor)) return 0;
#ifdef XP_COMBINED
        if (!dump_combined(f, i, first, cursor, &tag_cursor)) return 0;
#endif
#endif
        text("\r\n");
    }
    return flush_buffer();
}
#ifdef XP_TRACE
/* Block entry trace. It runs for a few vblanks straight after a capture is
 * saved, so no timed row shares a vblank with it or with its file writes.
 * The file is a list of records, each four words (tag, a, b, c) then data:
 *   XPTR version, capture number, vblanks planned
 *   SEG  vblank, entries, flags (1 last piece of the vblank, 2 buffer filled)
 *        then one guest PC per block entry
 *   BLK  rows, 0, 0, then rows of pc, code, first and last physical address,
 *        code bytes, guest instructions
 *   END  entries, blocks compiled while tracing, pieces that filled */
#define TRACE_VBLANKS 8
#define TRACE_BYTES (512 * 1024)
#define TRACE_ROW (6 * sizeof(unsigned))
unsigned *xp_trace_ptr, *xp_trace_end;
static unsigned *trace_base;
static unsigned trace_left, trace_total, trace_full, trace_compiles;
static int trace_ok;

static int trace_record(const char *tag, unsigned a, unsigned b, unsigned c,
                        const void *data, unsigned bytes)
{
    unsigned head[4];
    memcpy(head, tag, 4);
    head[1] = a; head[2] = b; head[3] = c;
    if (!trace_write(head, sizeof(head)) || (bytes && !trace_write(data, bytes)))
        trace_ok = 0;
    return trace_ok;
}
/* An incomplete trace is deleted. The capture it follows is already saved. */
static void trace_stop(void)
{
    xp_trace_ptr = xp_trace_end = NULL;
    trace_close(trace_ok);
    trace_release(trace_base);
    trace_base = NULL;
    trace_left = 0;
    quiet_reset();
}
static int trace_flush(unsigned vsync, int vblank_end)
{
    unsigned *p = xp_trace_ptr;
    unsigned n = (unsigned)((p ? p : xp_trace_end) - trace_base);
    xp_trace_ptr = NULL;
    trace_total += n;
    trace_full += !p;
    if (!trace_record("SEG ", vsync, n, (vblank_end ? 1 : 0) | (p ? 0 : 2),
                      trace_base, n * sizeof(unsigned))) {
        trace_stop();
        return 0;
    }
    xp_trace_ptr = trace_base;
    return 1;
}
static void trace_table(void)
{
    if (used) trace_record("BLK ", used / TRACE_ROW, 0, 0, buffer, used);
    used = 0;
}
static void trace_block(unsigned pc, const void *code, unsigned bytes, unsigned ops)
{
    unsigned row[6];
    if (!trace_ok || !bytes) return;
    if (used + TRACE_ROW > sizeof(buffer)) trace_table();
    row[0] = pc;
    row[1] = (unsigned)(size_t)code;
    row[2] = trace_phys(code);
    row[3] = trace_phys((const char *)code + bytes - 1);
    row[4] = bytes;
    row[5] = ops;
    memcpy(buffer + used, row, TRACE_ROW);
    used += TRACE_ROW;
}
static void trace_begin(void)
{
    unsigned bytes = TRACE_BYTES;
    if (trace_left) return;
    /* Free memory is short in a game. Take less instead of failing. */
    while (bytes >= 65536 && !(trace_base = (unsigned *)trace_alloc(bytes))) bytes >>= 1;
    if (!trace_base) return;
    if (!trace_open()) {
        trace_release(trace_base);
        trace_base = NULL;
        return;
    }
    trace_ok = 1;
    trace_total = trace_full = trace_compiles = 0;
    trace_left = TRACE_VBLANKS;
    xp_trace_end = trace_base + bytes / sizeof(unsigned);
    if (!trace_record("XPTR", 1, xp_file, TRACE_VBLANKS, NULL, 0)) {
        trace_stop();
        return;
    }
    xp_trace_ptr = trace_base;
}
/* The vblank numbered session_vblank has just ended. */
static void trace_boundary(void)
{
    if (!trace_flush(session_vblank, 1)) return;
    if (--trace_left) return;
    trace_left = 1;   /* still tracing until the file is closed */
    xp_trace_ptr = NULL;
    used = 0;
    xp_trace_blocks(trace_block);
    trace_table();
    trace_record("END ", trace_total, trace_compiles, trace_full, NULL, 0);
    trace_stop();
}
/* Lightrec has returned. Write early so one vblank cannot fill the buffer. */
static void trace_slice(void)
{
    unsigned *p = xp_trace_ptr;
    if (!p || (unsigned)(p - trace_base) >= (unsigned)(xp_trace_end - trace_base) / 4)
        trace_flush(session_vblank + 1, 0);
}
static void trace_abandon(void)
{
    if (!trace_left) return;
    trace_ok = 0;
    trace_stop();
}
#endif

static void clear_io_status(void)
{
    xp_drive = 0;
    xp_io_stage = NULL;
    xp_io_error = 0;
}

static void save_capture(void)
{
    const char *drive;
    xp_recording = 0;
    requested = 0;
#ifdef XP_PMC
    if (pmc_state > 0) pmc_stop();
#endif
    /* At this point the timing window is closed. Reuse its rows unchanged
     * for each drive. D: is the folder default.xbe runs from; when that is
     * a read-only disc the open fails and the data partitions are tried.
     * Never E: (dashboard and save data) or a temporary cache drive. */
    for (drive = "DFG"; *drive; ++drive) {
        unsigned previous = serial;
        attempt_drive = *drive;
        if (!open_capture()) continue;
        if (!close_capture(dump_rows())) {
            serial = previous;
            continue;
        }
        xp_error = 0;
        clear_io_status();
        xp_drive = attempt_drive;
        xp_file = serial;
        return;
    }
}

void xp_finish(void)
{
#ifdef XP_TRACE
    trace_abandon();
#endif
    /* During a soft reset only already-complete vblanks are valid. */
    if (xp_recording && xp_done) save_capture();
    started = xp_recording = requested = 0;
}

void xp_init(const char *disc, unsigned pal, unsigned interpreter, unsigned hle,
             unsigned clock_mode, unsigned pgxp, unsigned video,
             unsigned aspect, unsigned hw_spu, unsigned ram_mb)
{
    char game[11];
    unsigned i;
#ifdef XP_TRACE
    trace_abandon();
#endif
    for (i = 0; i < 10 && disc && disc[i]; i++) {
        char c = disc[i];
        game[i] = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9')) ? c : '_';
    }
    game[i] = 0;
    /* Reuse the bounded integer formatter, outside the capture. */
    used = 0;
#ifdef XP_DRIVER2_WAIT
    d2_wait_init(&xp_d2_wait, disc, pal || interpreter || hle || clock_mode);
#endif
    text(XP_CSV_VERSION "," XP_STR(XP_BUILD));
    /* Preserve the CSV schema and file prefix. The build column records
     * nonstandard CPU rates even if files are subsequently renamed. */
    if (xp_cpu_percent != 100 && strlen(XP_STR(XP_BUILD)) <= 9) {
        if (xp_cpu_percent == 57) text("57");
        if (xp_cpu_percent == 125) text("125");
        if (xp_cpu_percent == 150) text("150");
        if (xp_cpu_percent == 167) text("167");
    }
    text(",");
    text(i ? game : "unknown");
    number(pal); number(interpreter); number(hle); number(clock_mode);
    number(pgxp); number(video); number(aspect); number(hw_spu); number(ram_mb);
    memcpy(metadata, buffer, used);
    metadata[used] = 0;
    used = 0;
    depth = session_vblank = xp_done = xp_file = xp_error = xp_lr_avg = xp_jit_avg = 0;
    clear_io_status();
    held = xp_recording = requested = 0;
    freq = frequency();
#ifdef XP_PROBE
    quiet_reset();
    sample_rng = 0xd7213au;
#endif
    started = 1;
#ifdef XP_BOOT
    requested = 1;
#endif
}

void xp_button(int down)
{
    if (started && down && !held) requested = 1;
    held = down;
}

static void abort_capture(unsigned code)
{
    xp_recording = requested = 0;
    xp_error = code;
#ifdef XP_PMC
    if (pmc_state > 0) pmc_stop();
#endif
}
static void charge(xp_ticks now)
{
    if (now < last) { abort_capture(4); return; }
#ifdef XP_JIT_TRACE
    if (stack[depth] == XP_compile) cost[phase] += now - last;
    else
#endif
    cost[stack[depth]] += now - last;
#ifdef XP_PMC
    if (pmc_state > 0) pmc_charge(stack[depth]);
#endif
    last = now;
}

#ifdef XP_JIT_TRACE
void xp_jit_input(unsigned ops, unsigned hash, int requested, int tagged)
{
    input_ops = ops;
    input_hash = hash;
    input_flags = (requested ? 2 : 0) | (tagged ? 8 : 0);
}
void xp_jit_phase(unsigned zone)
{
    /* Shared Lightning setup also runs outside a measured block. */
    if (!xp_recording || stack[depth] != XP_compile) return;
    charge(stamp());
#ifdef XP_COMBINED
    if (phase == XP_compile) build_ticks = cost[XP_compile] - build_start;
#endif
    phase = zone;
}
#endif

/* Keep the nesting state even when idle so a capture can start or end inside
 * a callback. Never count a nested GPU or SPU interval again in Lightrec. */
void xp_enter(unsigned zone)
{
    if (!started) return;
    if (depth + 1 >= XP_DEPTH || zone >= XP_ZONE_COUNT) {
        abort_capture(3); started = 0; return;
    }
    if (xp_recording) {
        charge(stamp());
        if (zone == XP_compile) {
            compile_start = last;
#ifdef XP_JIT_TRACE
            phase = XP_compile;  /* setup and intermediate code generation */
#ifdef XP_COMBINED
            nodes = pools = 0;
            build_start = cost[XP_compile];
#endif
#endif
        }
    }
    stack[++depth] = zone;
}
void xp_leave(unsigned zone)
{
    if (!started) return;
    if (!depth || stack[depth] != zone) {
        abort_capture(3); started = 0; return;
    }
    if (xp_recording) charge(stamp());
    --depth;
#ifdef XP_TRACE
    if (trace_left && zone == XP_lightrec) trace_slice();
#endif
}

void xp_compile_done(unsigned pc, unsigned bytes, int replaced, int failed)
{
    xp_leave(XP_compile);
#ifdef XP_TRACE
    if (trace_left) ++trace_compiles;
#endif
    if (xp_recording) {
        xp_ticks dt = last - compile_start;
#ifdef XP_JIT_TRACE
        if (attempt_count < JIT_CAPACITY) {
            struct jit_attempt *a = &attempts[attempt_count++];
            a->ticks = dt;
#ifdef XP_COMBINED
            a->build = phase == XP_compile ? cost[XP_compile] - build_start : build_ticks;
            a->nodes = nodes;
            a->pools = pools;
#endif
            a->pc = pc;
            a->hash = input_hash;
            a->bytes = bytes;
            a->ops = (unsigned short)input_ops;
            a->flags = (unsigned short)(input_flags | !!replaced | (failed ? 4 : 0));
        } else {
            ++xp_events.jit_omitted;
        }
#endif
        if (failed) ++xp_events.compile_fail;
        else {
            ++xp_events.blocks;
            xp_events.recompiled += !!replaced;
            xp_events.code_bytes += bytes;
        }
        if (dt > peak_ticks) { peak_ticks = dt; peak_pc = pc; }
    }
}

static void clear_interval(void)
{
    memset(cost, 0, sizeof(cost));
    memset(&xp_events, 0, sizeof(xp_events));
#ifdef XP_PROBE
    memset(sampled, 0, sizeof(sampled));
    draw_peak = 0;
    xp_next_gte = next_gap();
    xp_next_hw = next_gap();
#endif
#ifdef XP_COMBINED
    reset_reads();
#endif
    peak_ticks = peak_pc = 0;
}

void xp_boundary(void)
{
    xp_ticks now, q, ticks, elapsed, prefix;
    unsigned i, accounted;
    struct frame *f;
    if (!started) return;
    ++session_vblank;
#ifdef XP_TRACE
    /* A capture requested meanwhile starts once the trace is on disk. */
    if (trace_left) {
        trace_boundary();
        if (trace_left) return;
    }
#endif
    if (!xp_recording) {
#ifdef XP_PROBE
        quiet_tick();
#endif
        if (!requested) return;
        if (!freq) { abort_capture(4); return; }
        requested = xp_error = xp_done = xp_file = xp_lr_avg = xp_jit_avg = 0;
        clear_io_status();
        start_vblank = session_vblank + 1;
#ifdef XP_PROBE
        free_min_kib = free_samples = xp_band_failures = 0;
#endif
#ifdef XP_JIT_TRACE
        attempt_count = 0;
#ifdef XP_COMBINED
        tags_used = 0;
        rng = 0x104e37u;
#endif
        phase = XP_compile;
#endif
        clear_interval();
        clock_start = wall();
        last = stamp_start = compile_start = stamp();
#ifdef XP_PMC
        if (!pmc_state) pmc_state = pmc_probe() ? 1 : -1;
        if (pmc_state > 0) pmc_arm(0);
#endif
        ++xp_capture_id;
        xp_recording = 1;
        return;
    }
    now = stamp();
    q = wall();
    charge(now);
    if (!xp_recording) return;
    ticks = now - stamp_start;
    /* Bound conversion products even for a halted debugger or invalid clock. */
    if (q <= clock_start || q - clock_start > 30 * freq || !ticks ||
        ticks > 100000000000ULL) { abort_capture(4); return; }
    elapsed = ((q - clock_start) * 1000000 + freq / 2) / freq;
    if (!elapsed) { abort_capture(4); return; }
    f = &frames[xp_done++];
    f->wall_us = (unsigned)elapsed;
    prefix = accounted = 0;
    for (i = 0; i < XP_ZONE_COUNT; ++i) {
        unsigned scaled;
        prefix += cost[i];
        scaled = (unsigned)((prefix * elapsed + ticks / 2) / ticks);
        f->time[i] = scaled - accounted;
        accounted = scaled;
    }
    /* Schema 2 keeps schema 1's inclusive texture and other columns.
     * The seven new sub-times are a breakdown, never add them twice. */
    for (i = XP_idx_decode; i <= XP_pal_fill; ++i)
        f->time[XP_texture] += f->time[i];
    f->time[XP_other] += f->time[XP_cache_probe];
#ifdef XP_JIT_TRACE
    /* Preserve the original compile total. The four parts are included
     * in that total and setup/build is the remaining time. */
    f->sample_ticks = ticks;
    for (i = XP_jit_realize; i <= XP_jit_finish; ++i)
        f->time[XP_compile] += f->time[i];
#endif
    if (prefix != ticks) { abort_capture(3); return; }
#ifdef XP_PROBE
    xp_events.draw_us = span_us(sampled[XP_DRAW], elapsed, ticks);
    xp_events.draw_peak_us = span_us(draw_peak, elapsed, ticks);
    xp_events.readback_us = span_us(sampled[XP_READBACK], elapsed, ticks);
    xp_events.gte_sample_us = span_us(sampled[XP_GTE], elapsed, ticks);
    xp_events.hw_sample_us = span_us(sampled[XP_HW], elapsed, ticks);
#endif
#ifdef XP_PMC
    /* pmc_set is the 1-based event pair, or 0 when the counters are unavailable. */
    if (pmc_state > 0) {
        xp_events.pmc_set = pmc_set + 1;
        xp_events.pmc0_lr = pmc_acc[PMC_LR][0];
        xp_events.pmc1_lr = pmc_acc[PMC_LR][1];
        xp_events.pmc0_gpu = pmc_acc[PMC_GPU][0];
        xp_events.pmc1_gpu = pmc_acc[PMC_GPU][1];
        xp_events.pmc0_rest = pmc_acc[PMC_REST][0];
        xp_events.pmc1_rest = pmc_acc[PMC_REST][1];
    }
#endif
    f->events = xp_events;
    f->max_compile_pc = peak_pc;
    f->max_compile_us = (unsigned)((peak_ticks * elapsed + ticks / 2) / ticks);
    if (xp_done % 30 == 0 || requested) {
        unsigned n = xp_done < 30 ? xp_done : 30;
        xp_lr_avg = xp_jit_avg = 0;
        for (i = xp_done - n; i < xp_done; ++i) {
            xp_lr_avg += frames[i].time[XP_lightrec];
            xp_jit_avg += frames[i].time[XP_compile];
        }
        xp_lr_avg /= n;
        xp_jit_avg /= n;
    }
    if (requested || xp_done == XP_CAPACITY) {
        save_capture();
#ifdef XP_TRACE
        if (xp_file && !xp_error) trace_begin();
#endif
        return;
    }
    stamp_start = compile_start = now;
    clock_start = q;
    clear_interval();
#ifdef XP_PMC
    if (pmc_state > 0) pmc_arm(pmc_set + 1);
#endif
}
#endif
