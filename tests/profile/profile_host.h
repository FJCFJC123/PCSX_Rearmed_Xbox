/* Recorder and controller tests. No device dependency. */
static unsigned __int64 sim_us;
static unsigned __int64 stamp(void) { return sim_us * 733; }
static unsigned __int64 wall(void) { return sim_us; }
static unsigned __int64 frequency(void) { return 1000000; }

static int fail_open, fail_write, opened;
static const char *destination;
static FILE *capture;
static int open_capture(void)
{
    if (fail_open || fopen_s(&capture, destination, "wb")) return io_failed(1, "OPEN", 5);
    ++serial;
    ++opened;
    return 1;
}
static int write_bytes(const char *data, unsigned len)
{
    if (fail_write || fwrite(data, 1, len, capture) != len) return io_failed(2, "WRITE", 112);
    return 1;
}
static int close_capture(int complete)
{
    if (fclose(capture)) return io_failed(2, "CLOSE", 5);
    return complete;
}

#ifdef XP_PMC
/* Simulated event counters. A test advances sim_pmc between scope changes. */
static unsigned sim_pmc[2], sim_sel[2], sim_selects, sim_stops;
static int sim_pmc_ok = 1;
static unsigned pmc_read(unsigned n) { return sim_pmc[n]; }
static void pmc_stop(void) { ++sim_stops; }
static void pmc_select(unsigned sel0, unsigned sel1)
{
    sim_sel[0] = sel0; sim_sel[1] = sel1;
    /* Real counters restart near zero. Start high to exercise wraparound. */
    sim_pmc[0] = 0xfffffff0u; sim_pmc[1] = 0xffffff00u;
    ++sim_selects;
}
static int pmc_probe(void) { return sim_pmc_ok; }
#endif

#ifdef XP_TRACE
/* Simulated trace memory and file. sim_trace_max is the largest block the
 * console would grant, fail_trace_write the write call that fails. */
#include <stdlib.h>
static unsigned sim_trace_max = 1u << 30, sim_trace_bytes, sim_trace_allocs, sim_trace_frees;
static unsigned sim_trace_writes, fail_trace_write;
static int fail_trace_open;
static const char *trace_destination;
static FILE *trace_out;
static void *trace_alloc(unsigned bytes)
{
    if (bytes > sim_trace_max) return NULL;
    ++sim_trace_allocs;
    sim_trace_bytes = bytes;
    return malloc(bytes);
}
static void trace_release(void *p) { ++sim_trace_frees; free(p); }
static unsigned trace_phys(const void *p) { return (unsigned)(size_t)p + 0x01000000u; }
static int trace_open(void)
{
    return !fail_trace_open && !fopen_s(&trace_out, trace_destination, "wb");
}
static int trace_write(const void *data, unsigned n)
{
    if (fail_trace_write && ++sim_trace_writes >= fail_trace_write) return 0;
    return fwrite(data, 1, n, trace_out) == n;
}
static void trace_close(int complete)
{
    if (fclose(trace_out)) complete = 0;
    if (!complete) remove(trace_destination);
}
#endif