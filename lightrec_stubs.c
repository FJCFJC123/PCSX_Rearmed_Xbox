/*
 * Stubs for Lightrec's threaded-compiler and disassembler entry points.
 *
 * Our config builds Lightrec single-threaded (ENABLE_THREADED_COMPILER=0) and
 * without the debug disassembler (ENABLE_DISASSEMBLER=0), so recompiler.c,
 * reaper.c and disassembler.c are excluded (matching upstream CMake). The
 * remaining references to their symbols are all under if(ENABLE_THREADED_COMPILER)
 * / if(ENABLE_DISASSEMBLER) (== 0) and never execute; the code-alloc lock/unlock
 * are genuine no-ops with no compiler thread. These stubs satisfy the linker.
 */
#include "lightrec.h"
#include "recompiler.h"
#include "reaper.h"
#include "disassembler.h"

struct recompiler *lightrec_recompiler_init(struct lightrec_state *s) { (void)s; return 0; }
void lightrec_free_recompiler(struct recompiler *r)                   { (void)r; }
int  lightrec_recompiler_add(struct recompiler *r, struct block *b)   { (void)r; (void)b; return 0; }
void lightrec_recompiler_remove(struct recompiler *r, struct block *b){ (void)r; (void)b; }
void *lightrec_recompiler_run_first_pass(struct lightrec_state *s, struct block *b, u32 *pc)
                                                                      { (void)s; (void)b; (void)pc; return 0; }
void lightrec_recompiler_pause(struct recompiler *r)                  { (void)r; }
void lightrec_recompiler_unpause(struct recompiler *r)                { (void)r; }
void lightrec_code_alloc_lock(struct lightrec_state *s)               { (void)s; }
void lightrec_code_alloc_unlock(struct lightrec_state *s)             { (void)s; }

struct reaper *lightrec_reaper_init(struct lightrec_state *s)         { (void)s; return 0; }
void lightrec_reaper_destroy(struct reaper *r)                        { (void)r; }
int  lightrec_reaper_add(struct reaper *r, reap_func_t f, void *d)    { (void)r; (void)f; (void)d; return 0; }
void lightrec_reaper_reap(struct reaper *r)                           { (void)r; }
void lightrec_reaper_pause(struct reaper *r)                          { (void)r; }
void lightrec_reaper_continue(struct reaper *r)                       { (void)r; }

void lightrec_print_disassembly(const struct block *b, const u32 *code) { (void)b; (void)code; }

/*
 * lightrec's .code_inv callback: flush the HOST instruction cache after lightrec
 * patches its own generated code (block linking / self-modifying JIT output).
 * On x86 / Pentium III the i-cache is coherent with data writes, so this is a
 * no-op. Required because LIGHTREC_CODE_INV=1 (with it 0 the op pointer is NULL,
 * and lightrec calling NULL faulted Spyro -> EXEC at address 0).
 */
void lightrec_code_inv(void *ptr, u32 len) { (void)ptr; (void)len; }
