/* Exercise the real gpulib walker with a recording renderer. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../third_party/pcsx_rearmed/plugins/gpulib/gpu.h"

#define CHECK(x) do { if (!(x)) { printf("DMA failure at line %d\n", __LINE__); exit(1); } } while (0)
static uint32_t ram[2048], frame, hcnt;
static uint32_t *expected[128];
static unsigned consumed, runs, peak, ordinary;

int renderer_init(void) { return 0; }
void renderer_finish(void) {}
void renderer_sync_ecmds(uint32_t *regs) {}
void renderer_set_interlace(int e, int o) {}
void renderer_set_config(const struct rearmed_cbs *cfg) {}
void renderer_notify_screen_change(const struct psx_gpu_screen *screen) {}
int vout_init(void) { return 0; }
int vout_finish(void) { return 0; }
int vout_update(struct psx_gpu *g, int x, int y) { return 0; }
void vout_blank(struct psx_gpu *g) {}
void vout_set_config(const struct rearmed_cbs *cfg) {}
void SysPrintf(const char *fmt, ...) {}
void *xbox_pcmem_vram_alloc(unsigned size) { return NULL; }
void renderer_flush_queues(void) {}
void renderer_update_caches(int x, int y, int w, int h, int state) {}
void renderer_vram_copy(int sx, int sy, int dx, int dy, int w, int h) {}
void renderer_read_display(int x, int y, int w, int h) {}

void renderer_do_polygons(uint32_t *const *p, int n, uint32_t *regs)
{
    int i;
    CHECK(n>0 && n<=32 && regs==gpu.ex_regs);
    ++runs;
    if (peak<(unsigned)n) peak=n;
    for(i=0;i<n;i++) {
        CHECK(consumed<128 && p[i]==expected[consumed++]);
        CHECK((*p[i]>>29)==1);
    }
}

int renderer_do_cmd_list(uint32_t *p, int n, uint32_t *regs,
                         int *cycles, int *last, int *cmd)
{
    int pos=0;
    while (pos<n) {
        unsigned op=p[pos]>>24, len=1+cmd_lengths[op];
        if (pos+len>(unsigned)n) { *cmd=-1; break; }
        CHECK(consumed<128 && p+pos==expected[consumed++]);
        ++ordinary;
        if (op==0xe1) regs[1]=p[pos];
        *cmd=op;
        pos+=len;
    }
    return pos;
}

static void reset(void)
{
    memset(&gpu,0,sizeof(gpu));
    memset(ram,0,sizeof(ram));
    gpu.state.frame_count=&frame;
    gpu.state.hcnt=&hcnt;
    gpu.state.draw_display_intersect=1;
    consumed=runs=peak=ordinary=0;
}

static uint32_t *packet(unsigned i, unsigned len, unsigned cmd, int end)
{
    uint32_t *p=ram+i*16;
    p[0]=(len<<24)|(end?0xffffff:(i+1)*64);
    p[1]=(cmd<<24)|i;
    return p+1;
}

int main(void)
{
    unsigned i, next;
    int last=0;
    long clocks;
    reset();
    for(i=0;i<70;i++) expected[i]=packet(i,9,0x34,i==69);
    CHECK(GPUdmaChain(ram,0,NULL,&last)==70*24);
    CHECK(consumed==70 && runs==3 && peak==32 && !ordinary);
    CHECK(gpu.state.fb_dirty && gpu.state.fb_dirty_display_area && !last);

    /* The 512-cycle break must include link 22, then resume at 23. */
    reset();
    for(i=0;i<30;i++) expected[i]=packet(i,9,0x34,i==29);
    clocks=GPUdmaChain(ram,0,&next,&last);
    CHECK(clocks==528 && next==22*64 && consumed==22 && !last);
    clocks=GPUdmaChain(ram,next,&next,&last);
    CHECK(clocks==192 && (next & 0x800000) && consumed==30 && runs==2);

    /* Empty links can stay between draws. A state command and a
     * multi-command packet must go through the standard decoder. */
    reset();
    expected[0]=packet(0,4,0x20,0);
    packet(1,0,0,0);
    expected[1]=packet(2,6,0x32,0);
    expected[2]=packet(3,1,0xe1,0);
    expected[3]=packet(4,8,0x20,0);
    expected[4]=expected[3]+4;
    *expected[4]=0x20000000;
    expected[5]=packet(5,12,0x3c,1);
    CHECK(GPUdmaChain(ram,0,NULL,&last)==116);
    CHECK(consumed==6 && runs==2 && peak==2 && ordinary==3);
    CHECK(gpu.ex_regs[1]==0xe1000003);

    /* A partial triangle has to finish in the shared command buffer. */
    reset();
    expected[0]=packet(0,4,0x20,0);
    packet(1,2,0x20,0);
    packet(2,2,0x00,0);
    expected[1]=gpu.cmd_buffer;
    expected[2]=packet(3,4,0x21,1);
    CHECK(GPUdmaChain(ram,0,NULL,&last)==72);
    CHECK(!gpu.cmd_len && consumed==3 && ordinary==1 && runs==2);

    reset();
    expected[0]=packet(0,4,0x20,0);
    ram[0]=4u<<24;
    CHECK(GPUdmaChain(ram,0,NULL,&last)==19);
    CHECK(consumed==1 && runs==1);
    puts("DMA order, limits, state commands, partial packets and loop exit passed");
    return 0;
}
