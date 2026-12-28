/* Real recorder with a simulated dispatcher, trace memory and trace file. */
#include <assert.h>
#define PSX_PROFILE
#define XP_JIT_TRACE
#define XP_COMBINED
#define XP_GENERAL
#define XP_PROBE
#define XP_PMC
#define XP_TRACE
#define XP_HOST_TEST
#define XP_BUILD pcsx_
#include "../../xbox/xbox_profile.c"

/* Three compiled blocks. The second spans a page. */
static unsigned char code[3][8192];
static const struct { unsigned pc, at, bytes, ops; } blocks[] = {
    { 0x80010000, 0, 96, 4 }, { 0x80010040, 4000, 300, 12 }, { 0x80020000, 16, 40, 2 },
};
void xp_trace_blocks(xp_block_fn emit)
{
    unsigned i;
    for (i = 0; i < 3; ++i) emit(blocks[i].pc, code[i] + blocks[i].at, blocks[i].bytes, blocks[i].ops);
    emit(0x80030000, code[0], 0, 1);   /* no code, must be left out */
}

/* What the dispatcher hook does on each block entry. */
static unsigned entered;
static void enter(unsigned pc)
{
    ++entered;
    if (!xp_trace_ptr) return;
    *xp_trace_ptr++ = pc;
    if (xp_trace_ptr >= xp_trace_end) xp_trace_ptr = NULL;
}
static void slice(unsigned n)
{
    unsigned i;
    XP_BEGIN(lightrec);
    for (i = 0; i < n; ++i) enter(blocks[i % 3].pc);
    sim_us += 2000;
    XP_END(lightrec);
}
static void vblank(unsigned n, int press)
{
    slice(n);
    sim_us += 14000;
    xp_button(press);
    xp_boundary();
    xp_button(0);
}

static unsigned file[400000], words;
static void read_back(const char *path)
{
    FILE *f;
    assert(!fopen_s(&f, path, "rb"));
    words = (unsigned)fread(file, 4, sizeof(file) / 4, f);
    assert(feof(f));
    fclose(f);
}
static int exists(const char *path)
{
    FILE *f;
    if (fopen_s(&f, path, "rb")) return 0;
    fclose(f);
    return 1;
}
static unsigned tag(const char *s) { unsigned v; memcpy(&v, s, 4); return v; }

int main(void)
{
    unsigned i, at, segs = 0, total = 0, full = 0, ends = 0, rows = 0, vblanks = 0, first, saved;
    xp_init("TRACE",0,0,0,0,1,1,0,1,64);
    destination = "trace.csv";
    trace_destination = "trace.trc";
    xp_fb_width = xp_bb_width = 1280; xp_fb_height = xp_bb_height = 720;
    xp_boot_video = xp_mode_attempt = 1; xp_video_flags = 3;
    sim_us = 100000;

    /* Nothing is traced before or during the timed capture. */
    slice(10);
    assert(!xp_trace_ptr && !sim_trace_allocs);
    xp_button(1); xp_boundary(); xp_button(0);
    assert(xp_recording && !xp_trace_ptr);
    vblank(50, 0);
    vblank(50, 0);
    assert(!xp_trace_ptr && !sim_trace_allocs);

    /* The console grants only 64 KiB: 16,384 entries, written early from
     * 4,096. Saving the capture arms the trace at the same boundary. */
    sim_trace_max = 65536;
    vblank(50, 1);
    assert(!xp_recording && !xp_error && xp_done == 3 && xp_file);
    assert(sim_trace_allocs == 1 && sim_trace_bytes == 65536);
    assert(xp_trace_ptr && xp_trace_end - xp_trace_ptr == 16384);
    first = xp_vblank_count() + 1;
    saved = xp_file;

    /* Vblank 1: three short slices stay in the buffer until the boundary. */
    slice(999); slice(999);
    assert(xp_trace_end - xp_trace_ptr == 16384 - 1998);
    vblank(1002, 0);
    assert(xp_trace_end - xp_trace_ptr == 16384);
    /* Vblank 2: a long slice is written when Lightrec returns. */
    slice(5000);
    assert(xp_trace_end - xp_trace_ptr == 16384);
    vblank(10, 0);
    /* Vblank 3: one slice overruns the buffer. The rest is lost and flagged. */
    slice(20000);
    assert(xp_trace_end - xp_trace_ptr == 16384);
    /* A capture requested while tracing waits for the trace to finish. */
    vblank(10, 1);
    assert(!xp_recording && xp_trace_ptr);
    /* A block compiled while tracing is counted. */
    XP_BEGIN(compile);
    xp_compile_done(0x80040000, 64, 0, 0);
    for (i = 3; i < TRACE_VBLANKS; ++i) {
        assert(xp_trace_ptr && !xp_recording);
        vblank(7, 0);
    }
    /* The eighth boundary closed the file, freed the memory and then
     * started the waiting capture. */
    assert(!xp_trace_ptr && !xp_trace_end && sim_trace_frees == 1);
    assert(xp_recording);

    read_back("trace.trc");
    assert(file[0] == tag("XPTR") && file[1] == 1 && file[2] == saved && file[3] == TRACE_VBLANKS);
    for (at = 4; at < words; ) {
        const unsigned *r = file + at;
        at += 4;
        if (r[0] == tag("SEG ")) {
            assert(!ends && !rows && r[1] == first + vblanks);
            for (i = 0; i < r[2]; ++i) assert(file[at + i] == blocks[i % 3].pc);
            if (segs == 0) assert(r[2] == 3000 && r[3] == 1);
            if (segs == 1) assert(r[2] == 5000 && r[3] == 0);
            if (segs == 2) assert(r[2] == 10 && r[3] == 1);
            if (segs == 3) assert(r[2] == 16384 && r[3] == 2);
            if (segs == 4) assert(r[2] == 10 && r[3] == 1);
            if (segs >= 5) assert(r[2] == 7 && r[3] == 1);
            ++segs; total += r[2]; full += r[3] >> 1; vblanks += r[3] & 1;
            at += r[2];
        } else if (r[0] == tag("BLK ")) {
            assert(!ends && r[1] == 3 && vblanks == TRACE_VBLANKS);
            for (i = 0; i < r[1]; ++i) {
                const unsigned *b = file + at + i * 6;
                const unsigned char *p = code[i] + blocks[i].at;
                assert(b[0] == blocks[i].pc && b[1] == (unsigned)(size_t)p);
                assert(b[2] == b[1] + 0x01000000u && b[3] == b[2] + blocks[i].bytes - 1);
                assert(b[4] == blocks[i].bytes && b[5] == blocks[i].ops);
            }
            rows += r[1];
            at += r[1] * 6;
        } else {
            assert(r[0] == tag("END ") && r[1] == total && r[2] == 1 && r[3] == full);
            ++ends;
        }
    }
    assert(at == words && ends == 1 && rows == 3 && full == 1);
    assert(segs == 5 + (TRACE_VBLANKS - 3) && total == 3000 + 5000 + 10 + 16384 + 10 + 7 * (TRACE_VBLANKS - 3));

    /* End the waiting capture. A failed write deletes that trace and leaves
     * its capture saved. */
    destination = "trace_two.csv";
    trace_destination = "trace_two.trc";
    sim_trace_max = 1u << 30;
    sim_trace_writes = 0;
    fail_trace_write = 3;
    vblank(5, 1);
    assert(!xp_recording && !xp_error && xp_file && sim_trace_bytes == TRACE_BYTES);
    assert(xp_trace_ptr);
    vblank(5, 0);
    assert(!xp_trace_ptr && sim_trace_frees == 2);
    assert(exists("trace_two.csv") && !exists("trace_two.trc"));
    vblank(5, 0);
    assert(!xp_trace_ptr && !xp_recording);

    /* No memory at all: the capture is saved without a trace. */
    fail_trace_write = 0;
    sim_trace_max = 0;
    destination = "trace_three.csv";
    trace_destination = "trace_three.trc";
    sim_us += 3000000;
    xp_boundary();
    xp_button(1); xp_boundary(); xp_button(0);
    vblank(5, 0);
    vblank(5, 1);
    assert(!xp_recording && !xp_error && !xp_trace_ptr && sim_trace_frees == 2);
    assert(exists("trace_three.csv") && !exists("trace_three.trc"));

    /* A reset during the trace abandons it. */
    sim_trace_max = 1u << 30;
    destination = "trace_four.csv";
    trace_destination = "trace_four.trc";
    xp_button(1); xp_boundary(); xp_button(0);
    vblank(5, 0);
    vblank(5, 1);
    assert(xp_trace_ptr);
    xp_finish();
    assert(!xp_trace_ptr && sim_trace_frees == 3 && !exists("trace_four.trc"));
    printf("Block trace wrote %u entries over %u vblanks and %u blocks\n", total, vblanks, rows);
    return 0;
}
