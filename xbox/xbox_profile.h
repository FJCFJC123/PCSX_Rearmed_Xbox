/* Single emulation thread. Enable only in the Xbox profiling configuration.
 * Leave the PC, normal Xbox and standalone Lightrec builds independent of RXDK. */
#ifndef XBOX_PROFILE_H
#define XBOX_PROFILE_H

#ifdef PSX_PROFILE
#ifdef __cplusplus
extern "C" {
#endif

/* Each clock sample belongs to the innermost active scope. */
#define XP_SCOPES(X) X(other) X(lightrec) X(compile) X(predecode) X(gp0) \
 X(texture) X(vram) X(spu) X(audio_out) X(input) X(cd) X(display) \
 X(replay) X(blit) X(present) X(limiter) \
 X(idx_decode) X(idx_flush) X(idx_lock) X(idx_swizzle) X(idx_unlock) X(pal_fill) X(cache_probe) XP_JIT_PHASES(X)

#if defined(XP_JIT_TRACE) && defined(XP_DRIVER2_WAIT)
#error Keep JIT measurements independent of the Driver 2 experiment
#endif
#ifdef XP_JIT_TRACE
#define XP_JIT_PHASES(X) X(jit_realize) X(jit_buffer) X(jit_emit) X(jit_finish)
#define XP_EXTRA_COUNTS(X) X(jit_prepares) X(jit_first_pass) X(jit_stale) \
 X(jit_retag) X(jit_covered) X(jit_alloc_retry) X(jit_omitted)
#ifdef XP_COMBINED
#ifdef XP_GENERAL
#ifdef XP_PROBE
#ifdef XP_PMC
/* Schema 11 adds the Pentium III event counters. One event pair per vblank,
 * split between Lightrec, the renderer scopes and everything else. */
#define XP_CSV_VERSION "11"
#define XP_PMC_COUNTS(X) X(pmc_set) X(pmc0_lr) X(pmc1_lr) X(pmc0_gpu) X(pmc1_gpu) \
 X(pmc0_rest) X(pmc1_rest)
#else
#define XP_CSV_VERSION "10"
#endif
#define XP_DEVICE_COUNTS(X) X(draw_calls) X(draw_us) X(draw_peak_us) X(vertex_bytes) \
 X(upload_bytes) X(band_pixels) X(readback_us) X(open_checks) X(open_pending) \
 X(end_checks) X(end_pending) X(gte_calls) X(gte_samples) X(gte_sample_us) \
 X(hw_samples) X(hw_sample_us)
#else
#define XP_CSV_VERSION "7"
#endif
#else
#define XP_CSV_VERSION "5"
#endif
#else
#define XP_CSV_VERSION "4"
#endif
#else
#define XP_JIT_PHASES(X)
#ifdef XP_DRIVER2_WAIT
#define XP_EXTRA_COUNTS(X) X(wait_batches) X(wait_loops)
#define XP_CSV_VERSION "3"
#else
#define XP_EXTRA_COUNTS(X)
#define XP_CSV_VERSION "2"
#endif
#endif
#ifdef XP_COMBINED
#ifndef XP_JIT_TRACE
#error XP_COMBINED requires XP_JIT_TRACE
#endif
#ifdef XP_GENERAL
extern unsigned xp_run_mode, xp_poll_site;
#define XP_GENERAL_COUNTS(X) X(run_mode) X(fast_reads) X(wait_batches) X(wait_cycles) X(gpu_loops) X(vsync_loops) X(cd_loops) X(mix_catchups) X(hw_fallbacks) X(cursor_laps)
#else
#define XP_GENERAL_COUNTS(X)
#endif
#define XP_COMBINED_COUNTS(X) X(pool_mode) X(hw_reads) X(jit_tags) X(tag_omitted) XP_GENERAL_COUNTS(X) XP_DEVICE_COUNTS(X) XP_PMC_COUNTS(X)
#ifndef XP_DEVICE_COUNTS
#define XP_DEVICE_COUNTS(X)
#endif
#ifndef XP_PMC_COUNTS
#ifdef XP_PMC
#error XP_PMC requires XP_PROBE
#endif
#define XP_PMC_COUNTS(X)
#endif
extern unsigned xp_small_pool, xp_sample_at;
struct lightrec_state;
unsigned xp_dispatch_pc(const struct lightrec_state *state);
void xp_sample_read(unsigned dispatch, unsigned ra, unsigned op, unsigned addr,
                    unsigned width, unsigned val, unsigned cycle, unsigned next);
void xp_tag(unsigned pc, unsigned hash, unsigned slot, unsigned opcode,
            unsigned address, unsigned mode, int request, int prior);
#endif
#define XP_COUNTS(X) X(lr_calls) X(blocks) X(recompiled) X(code_bytes) \
 X(compile_fail) X(invalidate_all) X(lists) X(words) X(prims) X(tex_hits) \
 X(tex16_miss) X(index_miss) X(pal_miss) X(tex_invalid) X(pal_invalid) \
 X(tex_skips) X(pal_fallback) X(uploads) X(flushes) X(feedback) X(flips) \
 X(pad_reads) X(sectors) X(cdda_reads) X(cd_errors) X(mixes) X(audio_bytes) \
 X(audio_drops) X(spu_desync) X(resyncs) X(reg_stores) \
 X(reg_temp_fail) X(reg_out_fail) X(reg_in_fail) X(reg_fail_pc) \
 X(idx_capacity) X(idx_peak) X(idx4_miss) X(idx_evict) X(tex16_evict) X(pal_evict) \
 X(idx_invalid) X(idx_wide) X(idx_masked) X(idx_wrap_missed) X(idx_after_write) \
 X(idx_after_broad) X(idx_after_evict) X(idx_alias) X(idx_history_lost) \
 X(pal_wide) X(pal_upgrade) X(vram_writes) X(idx_lock_fail) X(idx_blocked) XP_EXTRA_COUNTS(X)

#define XP_CAPACITY 600
#define XP_TAG(s) XP_##s,
enum xp_zone { XP_SCOPES(XP_TAG) XP_ZONE_COUNT };
#undef XP_TAG
#define XP_FIELD(s) unsigned s;
struct xp_counts {
    XP_COUNTS(XP_FIELD)
#ifdef XP_COMBINED
    XP_COMBINED_COUNTS(XP_FIELD)
#endif
};
#undef XP_FIELD
extern struct xp_counts xp_events;
#define xp_reg_failures() (xp_events.reg_temp_fail + xp_events.reg_out_fail + xp_events.reg_in_fail)
extern int xp_recording;
extern unsigned xp_capture_id;
extern char xp_drive;
extern const char *xp_io_stage;
extern unsigned xp_io_error;
#ifdef XP_JIT_TRACE
void xp_jit_input(unsigned ops, unsigned hash, int requested, int tagged);
void xp_jit_phase(unsigned zone);
#endif
#ifdef XP_PROBE
/* These spans overlap the exclusive clock. Never push a scope per register read. */
enum xp_span { XP_DRAW, XP_READBACK, XP_GTE, XP_HW, XP_SPANS };
extern unsigned xp_next_gte, xp_next_hw, xp_quiet_flips, xp_fb_width, xp_fb_height;
extern unsigned xp_boot_video, xp_mode_attempt, xp_mode_result, xp_video_flags, xp_bb_width, xp_bb_height, xp_vertex_heap;
extern unsigned xp_pgxp_requested, xp_pgxp_bytes, xp_band_failures;
void xp_note_memory(unsigned free_kib);
unsigned __int64 xp_probe_start(void);
void xp_probe_end(unsigned id, unsigned __int64 start);
#endif
void xp_finish(void);
extern unsigned xp_done, xp_file, xp_error, xp_lr_avg, xp_jit_avg;
void xp_init(const char *disc, unsigned pal, unsigned interpreter, unsigned hle,
             unsigned clock_mode, unsigned pgxp, unsigned video,
             unsigned aspect, unsigned hw_spu, unsigned ram_mb);
void xp_button(int down);
void xp_boundary(void);
unsigned xp_vblank_count(void);
extern unsigned xp_cpu_percent;
void xp_enter(unsigned zone);
void xp_leave(unsigned zone);
void xp_compile_done(unsigned pc, unsigned bytes, int replaced, int failed);
#ifdef XP_TRACE
#ifndef XP_PMC
#error XP_TRACE requires XP_PMC
#endif
/* Block entry trace, taken for a few vblanks straight after a capture is
 * saved. The dispatcher appends each guest PC it enters while the pointer
 * is set, and clears the pointer when the buffer is full. */
extern unsigned *xp_trace_ptr, *xp_trace_end;
typedef void (*xp_block_fn)(unsigned pc, const void *code, unsigned bytes, unsigned ops);
void xp_trace_blocks(xp_block_fn emit);   /* every compiled block, from the Lightrec plugin */
#endif
#ifdef __cplusplus
}
#endif
#define XP_BEGIN(s) xp_enter(XP_##s)
#define XP_END(s) xp_leave(XP_##s)
#define XP_ADD(s,n) do { if (xp_recording) xp_events.s += (unsigned)(n); } while (0)
#else
#define XP_BEGIN(s) ((void)0)
#define XP_END(s) ((void)0)
#define XP_ADD(s,n) ((void)0)
#endif
#define XP_INC(s) XP_ADD(s,1)
#if defined(PSX_PROFILE) && defined(XP_JIT_TRACE)
#define XP_JIT_COUNT(s) XP_INC(jit_##s)
#define XP_JIT_MARK(s) do { if (xp_recording) xp_jit_phase(XP_jit_##s); } while (0)
#define XP_JIT_BLOCK(b) do { if (xp_recording) xp_jit_input((b)->nb_ops, (b)->hash, \
    block_has_flag((b), BLOCK_SHOULD_RECOMPILE), block_has_flag((b), BLOCK_FULLY_TAGGED)); } while (0)
#else
#define XP_JIT_COUNT(s) ((void)0)
#define XP_JIT_MARK(s) ((void)0)
#define XP_JIT_BLOCK(b) ((void)0)
#endif
#endif
