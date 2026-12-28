/* The runner extracts the real cache code. Replace only VRAM, clocks and the
 * device calls. Check both production and probe decisions against decoder addresses. */
#include <stdint.h>
#include <stdlib.h>
#define PSX_PROFILE
#define XP_HOST_TEST
#define XP_BUILD fixture
#include "../../xbox/xbox_profile.c"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static struct { unsigned short vram[1024*512]; } gpu;
static int g_tc_hit, g_tc_miss, g_pal_miss;
static unsigned g_texwin;
static int slots = 8;
static int xbox_dx8_idx_slots(void) { return slots; }
static int direct_slots=2, allow_growth;
static int xbox_dx8_tex_slots(void) { return direct_slots; }
static int xbox_dx8_grow_direct(void) {
    if (!allow_growth) return 0;
    CHECK(direct_slots<16);
    ++direct_slots;
    return 1;
}
static int xbox_dx8_pal_slots(void) { return 2; }
static void xbox_dx8_tex_update(int slot, const unsigned short *p)
{ CHECK(slot < direct_slots && p[0] == 0); sim_us += 50; }
static int check_pixels, upload_count;
static unsigned char pixels[256*256];
static void xbox_dx8_idx_update(int slot, const unsigned char *p)
{
    CHECK(slot < slots);
    if (check_pixels) {
        memcpy(pixels,p,sizeof(pixels));
        ++upload_count;
    }
    else CHECK(p[0] == 0);
    XP_BEGIN(idx_lock); sim_us += 7; XP_END(idx_lock);
    XP_BEGIN(idx_swizzle); sim_us += 33; XP_END(idx_swizzle);
    XP_BEGIN(idx_unlock); sim_us += 5; XP_END(idx_unlock);
}
static void xbox_dx8_pal_update(int slot, const unsigned *p, int count)
{ CHECK(slot < 2 && p[0] == 0 && count <= 256); sim_us += 4; }
#include "cache_under_test.h"

static void start_capture(const char *name)
{
    xp_init("CACHE",0,0,0,0,1,0,0,0,128);
    destination = name;
    xp_button(1); xp_button(0); xp_boundary();
    CHECK(xp_recording);
}
static void step(void)
{
    sim_us += 500;
    xp_boundary();
    CHECK(!xp_error);
    g_frame_lru0 = g_lru_clock;
    g_pal_binds = 0;
}

static unsigned seed = 71;
static unsigned rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 6; }
static void compare_decoder(void)
{
    int t;
    for (t = 0; t < 30000; ++t) {
        unsigned key = (rnd() & 0x1ffu) | ((rnd() & 0xfffffu) << 9);
        unsigned win = key >> 9, sh = (key & 128) ? 1 : 2;
        unsigned x = rnd()%1024, y = rnd()%512, w = 1+rnd()%256, h = 1+rnd()%256;
        unsigned u, bx = (key & 15)*64, by = ((key >> 4)&1)*256;
        int hitx = 0, hity = 0, fullx = 0, fully = 0;
        /* Cover unmasked and partial windows, thin writes, full-axis
         * updates and overlapping wrapped intervals on both axes. */
        if (t % 3 == 0) { key &= 0x1ffu; win = 0; }
        if (t % 5 == 0) { w = 1; h = 1; }
        if (t % 7 == 0) { w = 1+rnd()%1024; h = 1+rnd()%512; }
        if (t % 11 == 0) { x = 1023; y = 511; }
        if (t % 13 == 0) { w = 1024; h = 512; }
        /* Enumerate all possible u/v values independently using the same
         * word addresses the actual decoder would read. */
        for (u = 0; u < 256; ++u) {
            unsigned su = (u & ~TEXWIN_MX(win)) | TEXWIN_OX(win);
            unsigned sv = (u & ~TEXWIN_MY(win)) | TEXWIN_OY(win);
            hitx |= ((bx+(su>>sh)-x)&1023) < w;
            hity |= ((by+sv-y)&511) < h;
            fullx |= ((bx+(u>>sh)-x)&1023) < w;
            fully |= ((by+u-y)&511) < h;
        }
        CHECK(index_page_written(key,x,y,w,h) == (hitx && hity));
        CHECK(probe_page(key,x,y,w,h) == (hitx && hity ? PROBE_TOUCHED :
                                          fullx && fully ? PROBE_MASKED : PROBE_OUTSIDE));
    }
    CHECK(!index_page_written(0,0,0,0,1) && !index_page_written(0,0,0,1,-1));
    CHECK(!index_page_written(0,64,0,1,1) && index_page_written(128,64,0,1,1));
    CHECK(!index_page_written(128,128,0,1,1));
    CHECK(index_page_written(143,63,0,1,1) && !index_page_written(143,64,0,1,1));
    CHECK(index_page_written(0,1023,511,2,2) && !index_page_written(15,0,0,1,1));
    CHECK(!index_page_written(16,0,0,1,256) && index_page_written(16,0,0,1,257));
    /* Fix bit 3 in both texture coordinates. The first source is word
     * (2,8) on a 4-bit page. Check both exclusive edges after wrapping. */
    {
        unsigned key = ((1u|32u) * 1025u) << 9;
        CHECK(!index_page_written(key,1023,511,3,10));
        CHECK(!index_page_written(key,1023,511,4,9));
        CHECK(index_page_written(key,1023,511,4,10));
    }
    CHECK(probe_page(143,0,0,1,1) == PROBE_TOUCHED); /* 8-bit wraps */
    CHECK(probe_page(15,0,0,1,1) == PROBE_OUTSIDE); /* 4-bit ends at edge */
    CHECK(probe_page(0,1023,511,2,2) == PROBE_TOUCHED);
    CHECK(probe_page(0,63,255,1,1) == PROBE_TOUCHED);
    CHECK(probe_page(0,64,0,1,1) == PROBE_OUTSIDE);
    CHECK(probe_page(0,0,0,1024,512) == PROBE_TOUCHED);
}

/* Check every output texel at both depths, including the last page
 * crossing the end of a row, ignored E2 offsets and the masked path. */
static void decode_pages(void)
{
    unsigned i, depth, page, k;
    static const unsigned windows[] = {0,0xffc00u,0x96af9u};
    check_pixels=1;
    for(i=0;i<1024*512;++i) gpu.vram[i]=(unsigned short)rnd();
    for(depth=0;depth<2;++depth) for(page=0;page<32;++page)
    for(k=0;k<3;++k) {
        unsigned x,y,bx=(page&15)*64,by=(page&16)*16,tp=page|(depth<<7);
        int slot, n=upload_count;
        g_texwin=windows[k];
        test_write_rect(0,0,1024,512);
        slot=get_idx_slot(tp,depth);
        CHECK(slot>=0 && slot<slots && upload_count==n+1);
        CHECK(get_idx_slot(tp|0x60,depth)==slot && upload_count==n+1);
        for(y=0;y<256;++y) for(x=0;x<256;++x) {
            unsigned u=(x&~TEXWIN_MX(g_texwin))|TEXWIN_OX(g_texwin);
            unsigned v=(y&~TEXWIN_MY(g_texwin))|TEXWIN_OY(g_texwin);
            unsigned word=gpu.vram[(by+v)*1024+((bx+(u>>(2-depth)))&1023)];
            unsigned index=depth?((word>>(8*(u&1)))&255):((word>>(4*(u&3)))&15);
            CHECK(pixels[y*256+x]==index);
        }
    }
    CHECK(upload_count==192);
    g_texwin=0;
}

static void hints(void)
{
    int a,b;
    unsigned h;
    memset(gpu.vram,0,sizeof(gpu.vram));
    test_write_rect(0,0,1024,512);
    g_frame_lru0=g_lru_clock; g_pal_binds=0;
    a=get_pal_slot(10,0); b=get_pal_slot(20,1);
    CHECK(a==0 && b==1 && g_pal_binds==2);
    h=(10u*2654435761u)>>21;
    pal_hint[h]=(unsigned short)b;
    CHECK(get_pal_slot(10,1)==a && g_palc[a].fill==256 && g_pal_binds==2);
    pal_hint[h]=1023;
    CHECK(get_pal_slot(10,0)==a);
    g_frame_lru0=g_lru_clock; g_pal_binds=PAL_MAX_BINDS;
    CHECK(get_pal_slot(10,0)==-1);
    g_pal_binds=0;
    CHECK(get_pal_slot(10,0)==a && g_pal_binds==1);
    gpu.vram[3]=1; gpu.vram[18]=0x8000;
    CHECK(mask_palette_parts(0,0)==CLUT_SOLID);
    CHECK(mask_palette_parts(128,0)==CLUT_PARTS);
    gpu.vram[3]=0x8001; test_write_rect(3,0,1,1);
    CHECK(mask_palette_parts(0,0)==CLUT_BLEND);
    gpu.vram[3]=0; test_write_rect(3,0,1,1);
    CHECK(mask_palette_parts(0,0)==0);
}

int main(void)
{
    int i;
    compare_decoder();
    start_capture("cache.csv");
    CHECK(get_idx_slot(0,0)==0 && get_idx_slot(128,1)==1);
    CHECK(get_idx_slot(0,0)==0 && g_tc_hit==1);
    CHECK(get_pal_slot(0,0)==0);
    test_write_rect(64,0,1,1);
    CHECK(g_idxc[0].valid && !g_idxc[1].valid && g_palc[0].valid);
    CHECK(xp_events.idx_invalid==1 && xp_events.idx_wide==0 && xp_events.pal_wide==0 && !xp_events.pal_invalid);
    step();
    CHECK(get_idx_slot(0,0)==0 && get_idx_slot(128,1)==1);
    CHECK(g_tc_hit==2 && xp_events.index_miss==1);
    CHECK(xp_events.idx_after_broad==0 && xp_events.idx_after_write==1);
    CHECK(xp_events.idx_evict==0 && xp_events.idx_peak==2);
    test_write_rect(64,0,1,1);
    test_write_rect(0,0,1,1);
    step();
    CHECK(get_idx_slot(0,0)==0);
    CHECK(xp_events.idx_after_write==1 && xp_events.idx_after_broad==0);
    /* Reusing the page under any semitransparency mode must hit.
     * A write still invalidates the shared entry for all four modes. */
    for (i=1; i<4; ++i) CHECK(get_idx_slot(i<<5,0)==0);
    CHECK(xp_events.idx_alias==0 && xp_events.index_miss==1);
    g_texwin=1024; /* offset bit without a mask, still a distinct key */
    CHECK(get_idx_slot(0,0)==1 && xp_events.idx_alias==1);
    g_texwin=1; /* texels 8..15 are excluded */
    CHECK(get_idx_slot(0,0)==2);
    test_write_rect(2,0,1,1);
    CHECK(g_idxc[2].valid && xp_events.idx_masked==0);
    CHECK(!g_idxc[0].valid && !g_idxc[1].valid);
    g_texwin=0;
    CHECK(get_idx_slot(143|96,1)==0);
    CHECK(get_idx_slot(143,1)==0 && get_idx_slot(143|32,1)==0);
    test_write_rect(0,0,1,1);
    CHECK(!g_idxc[0].valid && !g_idxc[2].valid && xp_events.idx_wrap_missed==0);
    test_write_rect(0,0,1024,512);
    CHECK(get_texture_16(256,0,0,2)==0);
    CHECK(get_pal_slot(0,0)==0 && get_pal_slot(0,1)==0 && xp_events.pal_upgrade==1);
    step();
    slots=1;
    CHECK(get_idx_slot(8,0)==0 && get_idx_slot(9,0)==-1 && xp_events.idx_blocked==1);
    step();
    CHECK(get_idx_slot(9,0)==0 && xp_events.idx_evict==1);
    step();
    CHECK(get_idx_slot(8,0)==0 && xp_events.idx_after_evict==1);
    test_write_rect(512,0,1,1);
    xp_button(1); xp_button(0); step();
    CHECK(xp_file==1 && !xp_recording);
    CHECK(frames[0].time[XP_texture]==94 && frames[0].time[XP_idx_swizzle]==66);
    start_capture("cache-next.csv");
    CHECK(get_idx_slot(8,0)==0 && !xp_events.idx_after_write);
    for (i=0; i<PROBE_HISTORY+2; ++i) probe_remember(i, PROBE_BROAD);
    CHECK(xp_events.idx_history_lost==2);
    xp_button(1); xp_button(0); step();
    CHECK(!xp_recording && !xp_error);
    /* Recording off. Change E2 after decoding and prove the write still
     * compares to the window stored in the cached key. */
    test_write_rect(0,0,1024,512);
    g_texwin=1;
    CHECK(get_idx_slot(0,0)==0);
    g_texwin=0;
    test_write_rect(2,0,1,1);
    CHECK(g_idxc[0].valid);
    test_write_rect(1023,511,2,2);
    CHECK(!g_idxc[0].valid);
    /* With one slot, changing only the blend cannot trigger fallback.
     * Page X, page Y and depth must still identify distinct data. */
    CHECK(get_idx_slot(96,0)==0);
    for (i=0; i<4; ++i) CHECK(get_idx_slot(i<<5,0)==0);
    CHECK(get_idx_slot(1,0)==-1 && get_idx_slot(16,0)==-1 && get_idx_slot(128,1)==-1);
    test_write_rect(0,0,1,1);
    CHECK(!g_idxc[0].valid);
    CHECK(get_idx_slot(128|32,1)==0);
    for (i=0; i<4; ++i) CHECK(get_idx_slot(128|(i<<5),1)==0);
    /* Solid and blended passes share indices but have distinct cached
     * palettes. Black with STP set is visible, while word zero is clear. */
    {
        unsigned p[256];
        int a, b;
        test_write_rect(0,0,1024,512);
        memset(gpu.vram,0,1024*sizeof(unsigned short));
        gpu.vram[1]=0x7fff;
        gpu.vram[16]=0x8000;
        CHECK(sprite_parts(0,0)==CLUT_SOLID);
        CHECK(sprite_parts(128,0)==CLUT_PARTS);
        CHECK(!sprite_parts(256,0));
        fill_pal(p, CLUT_SOLID, 256);
        CHECK(p[0]==0 && p[1]==0xfff8f8f8u && p[16]==0);
        fill_pal(p, CLUT_BLEND, 256);
        CHECK(p[0]==0 && p[1]==0 && p[16]==0xff000000u);
        CHECK(conv15(palette_word(gpu.vram,CLUT_SOLID,1))==0xffff);
        CHECK(conv15(palette_word(gpu.vram,CLUT_BLEND,1))==0);
        CHECK(conv15(palette_word(gpu.vram,CLUT_BLEND,16))==0x8000);
        g_pal_binds=0;
        a=get_pal_slot(CLUT_SOLID,1);
        b=get_pal_slot(CLUT_BLEND,1);
        CHECK(a>=0 && b>=0 && a!=b && a==get_pal_slot(CLUT_SOLID,1));
        test_write_rect(1,0,1,1);
        CHECK(!g_palc[a].valid && !g_palc[b].valid);
    }
    /* Neither neighboring 4-bit CLUTs nor wrapped 8-bit tails can be
     * tested as a fixed linear 256-word rectangle. */
    test_write_rect(0,0,1024,512);
    g_frame_lru0=g_lru_clock; g_pal_binds=0;
    CHECK(get_pal_slot(63,0)==0);
    test_write_rect(0,0,1,1);
    CHECK(g_palc[0].valid);
    CHECK(get_pal_slot(63,1)==0 && g_palc[0].fill==256);
    test_write_rect(240,0,1,1);
    CHECK(g_palc[0].valid);
    test_write_rect(239,0,1,1);
    CHECK(!g_palc[0].valid);
    CHECK(get_pal_slot(0,0)==0);
    test_write_rect(1023,511,1,2);
    CHECK(g_palc[0].valid);
    test_write_rect(1023,511,2,2);
    CHECK(!g_palc[0].valid);
    /* Compare the production invalidator against palette_word's actual
     * address set for 20,000 random wrapped CLUTs and rectangles. */
    {
        unsigned pal_seed = 234231;
        for (i=0; i<20000; ++i) {
            unsigned x,y,w,h,c,j,n,hit=0;
#define PICK(bound) ((pal_seed=1664525u*pal_seed+1013904223u) >> (32-bound))
            c=PICK(15); x=PICK(10); y=PICK(9); w=PICK(10)+1; h=PICK(9)+1;
            n=PICK(1)?16:256;
#undef PICK
            for (j=0; j<n; ++j) {
                unsigned px=((c&63)*16+j)&1023, py=c>>6;
                if (((px-x)&1023)<w && ((py-y)&511)<h) { hit=1; break; }
            }
            g_palc[0].key=c|CLUT_SOLID; g_palc[0].fill=n; g_palc[0].valid=1;
            test_write_rect(x,y,w,h);
            CHECK(g_palc[0].valid==!hit);
        }
    }
    hints();
    decode_pages();
    memset(gpu.vram,0,sizeof gpu.vram);
    memset(g_tc,0,sizeof g_tc);
    tc_used=0; direct_slots=4; allow_growth=1; g_frame_lru0=g_lru_clock;
    for (i=0;i<4;++i) CHECK(get_texture_16(256,0,i,2)==i);
    CHECK(get_texture_16(256,0,3,2)==3 && direct_slots==4);
    g_tc[1].valid=0;
    CHECK(get_texture_16(256,0,10,2)==1 && direct_slots==4);
    allow_growth=0;
    CHECK(get_texture_16(256,0,11,2)==-1 && direct_slots==4);
    allow_growth=1;
    for (i=4;i<16;++i) CHECK(get_texture_16(256,0,100+i,2)==i && direct_slots==i+1);
    CHECK(get_texture_16(256,0,200,2)==-1 && direct_slots==16);
    g_frame_lru0=g_lru_clock;
    CHECK(get_texture_16(256,0,200,2)==0 && direct_slots==16);
    puts("Direct page reuse, growth, allocation failure and in-flight protection passed");
    puts("Validated stale palette hints, mask invalidation and 192 complete texture pages");
    puts("Cache: 30000 production and probe comparisons, boundaries, wrap, E2, blend sharing, refills and recording off passed");
    return 0;
}
