/* Exercise the real single-threaded Lightning scratch allocator. */
#include <stdio.h>
#include <string.h>
#include "../../third_party/lightning/lib/jit_memory.c"
#define CHECK(x) do { if (!(x)) { printf("Workspace check failed at %d\n",__LINE__); return 1; } } while(0)
int main(void)
{
    jit_state_t parent, nested;
    jit_pointer_t p, q, r, first;
    int pass,i;
    for (pass=0;pass<1000;pass++) {
        jit_work_begin(&parent);
        jit_work_alloc(&parent,&p,245);
        CHECK(in_work(p) && !((size_t)p & 15));
        if (!pass) first=p;
        CHECK(p==first);
        for (i=0;i<245;i++) CHECK(((unsigned char*)p)[i]==0);
        memset(p,0x41,245);
        jit_work_begin(&nested);
        jit_work_alloc(&nested,&q,128);
        CHECK(!in_work(q));
        jit_free(&q);
        jit_work_end(&nested);
        jit_work_alloc(&parent,&q,sizeof(jit_work)-256);
        CHECK(in_work(q) && (char*)q-(char*)p==256);
        jit_work_alloc(&parent,&r,1);
        CHECK(!in_work(r));
        jit_free(&r);
        jit_realloc(&p,245,512);
        CHECK(!in_work(p));
        for (i=0;i<512;i++) CHECK(((unsigned char*)p)[i]==(i<245?0x41:0));
        jit_realloc(&p,512,1024);
        CHECK(((unsigned char*)p)[244]==0x41 && !((unsigned char*)p)[1023]);
        jit_free(&p);
        jit_free(&q);
        CHECK(!p && !q && !r);
        jit_work_end(&parent);
    }
    puts("Lightning workspace alignment, reset, nesting, growth and overflow passed");
    return 0;
}
