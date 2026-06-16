/*
 * Host (desktop Win32) reproduction of JIT spike 1b. Same GNU Lightning
 * sources and compat shim as the Xbox build, but a console EXE with real
 * stdio + a debugger available, so we can see exactly where jit_emit hangs.
 *
 * The desktop enforces DEP, so unlike the Xbox we must allocate the code
 * buffer as executable.
 */
#include <windows.h>
#include <stdio.h>

#if defined(_M_IX86) && !defined(__i386__)
#  define __i386__ 1
#endif
#include <lightning.h>

static jit_state_t *_jit;

int main(void)
{
    unsigned char *codebuf;
    int (*fn)(void);
    int r;

    printf("init_jit...\n");        fflush(stdout);
    init_jit("hosttest");

    printf("jit_new_state...\n");   fflush(stdout);
    _jit = jit_new_state();

    printf("build IR...\n");        fflush(stdout);
    jit_prolog();
    jit_movi(JIT_R0, 42);
    jit_retr(JIT_R0);

    codebuf = (unsigned char *)VirtualAlloc(NULL, 65536,
                  MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    printf("codebuf=%p\n", (void *)codebuf); fflush(stdout);

    /* Must realize BEFORE set_code/set_data (they assert realize, and emit's
       internal realize would otherwise clobber our buffer length). */
    jit_realize();
    jit_set_code(codebuf, 65536);
    jit_set_data(NULL, 0, JIT_DISABLE_DATA | JIT_DISABLE_NOTE);

    printf("jit_emit...\n");        fflush(stdout);
    fn = (int (*)(void))jit_emit();
    printf("emit done, fn=%p\n", (void *)fn); fflush(stdout);

    jit_clear_state();

    printf("calling fn...\n");      fflush(stdout);
    r = fn();
    printf("result = %d (expected 42)\n", r);

    jit_destroy_state();
    finish_jit();
    return r == 42 ? 0 : 1;
}
