/* Exercise the actual GP0 dispatch and vertex colors without D3D or a disc. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xbox_dx8.h"

static int g_prim_count, g_off_x, g_off_y, g_cur_blend, texture;
static uint32_t ex_regs[8], g_texwin;
#define XP_INC(x) ((void)0)
static struct { unsigned short *vram; } gpu;
static uint32_t pass_cluts[2], pass_count;
#define get_texture(page, clut) ((void)(gpu.vram && pass_count < 2 ? pass_cluts[pass_count++] = (clut) : 0), texture)
#define pgxp_addr_of(v) 0
#define prim_too_big_3(a,b,c) 0
#define tx(x) ((float)(x))
#define ty(y) ((float)(y))
#include "../../xbox/xbox_pgxp.h"
void pgxp_lookup_triangle(unsigned a, unsigned b, unsigned c, const pgxp_screen *hit[3])
{
    static pgxp_screen probe[3];
    probe[0].tag=a; probe[1].tag=b; probe[2].tag=c;
    hit[0]=&probe[0]; hit[1]=&probe[1]; hit[2]=&probe[2];
}
static int tvert(dx8_tvert *v, uint32_t pos, unsigned long color, float u, float t, unsigned addr,
                 const pgxp_screen *hit)
{
    assert(hit && hit->tag==pos);
    (void)u; (void)t; (void)addr;
    v->color = color;
    return 0;
}
void xbox_dx8_draw_tris_fb(const dx8_tvert *, int, int);
#include "texture_under_test.h"

static unsigned long expected[6];
static int count, expected_blend;
static void collect(const dx8_tvert *v, int n, int blend)
{
    int i;
    if (gpu.vram) {
        uint32_t pass_clut;
        assert(n == 2 && count < 2 && (unsigned)count < pass_count);
        pass_clut = pass_cluts[count];
        assert(blend == (pass_clut == CLUT_SOLID ? 0 : expected_blend));
        if (pass_clut) assert(pass_clut == (count ? CLUT_BLEND : CLUT_SOLID));
        ++count;
        return;
    }
    assert(blend == expected_blend && count + n*3 <= 6);
    for (i=0; i<n*3; ++i) {
        assert(v[i].color == expected[count]);
        ++count;
    }
}
void xbox_dx8_draw_tris_fb(const dx8_tvert *v, int n, int blend)
{
    assert(texture == TEX_FROMRT);
    collect(v,n,blend);
}
void xbox_dx8_draw_tris_tex(const dx8_tvert *v, int n, int slot, int blend)
{
    assert(slot == 7 && texture == 7);
    collect(v,n,blend);
}
void xbox_dx8_draw_tris_pal(const dx8_tvert *v, int n, int slot, int pal, int blend)
{
    assert(slot == 7 && pal == 2 && (texture & TEX_PALETTED));
    collect(v,n,blend);
}

static void check(unsigned cmd, unsigned rgb, unsigned mode)
{
    uint32_t p[12] = { (cmd<<24)|rgb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    int sprite = cmd >= 0x60, gouraud = !sprite && (cmd & 16);
    int i, n = sprite || (cmd & 8) ? 6 : 3;
    if (gouraud) {
        p[3]=0x00112233; p[6]=0x00445566; p[9]=0x00778899;
    }
    if (sprite) p[3]=0x00100010;
    else p[gouraud ? 5 : 4]=mode << 21;
    for (i=0; i<n; ++i) {
        int j = i < 3 ? i : i-2;
        expected[i] = (cmd & 1) ? 0xff808080ul : col(p[gouraud ? 3*j : 0]);
    }
    /* A polygon overrides the active mode. A sprite inherits it. */
    ex_regs[1] = 0xe1003600u | ((sprite ? mode : (mode ^ 3u)) << 5);
    if (!sprite) p[gouraud ? 5 : 4] |= 0xfe000000u;  /* ignored TPAGE bits */
    expected_blend = (cmd & 2) ? (int)mode+1 : 0;
    count = 0;
    dispatch(p);
    assert(count == n && ex_regs[1] == (0xe1003600u | (mode << 5)));
    if (!sprite) {
        /* A following untextured glow inherits TPAGE until an explicit
         * restore. Simulate the duplicate E1 filter at a new DMA node. */
        uint32_t restore = 0xe1003600u | ((mode ^ 3u) << 5);
        assert(blend_of(0x32000000u,ex_regs[1]) == (int)mode+1);
        if (restore != ex_regs[1]) dispatch(&restore);
        assert(ex_regs[1] == restore);
        assert(blend_of(0x32000000u,ex_regs[1]) == (int)(mode ^ 3u)+1);
    }
}
static void sprite_test(void)
{
    unsigned short palette[256] = {0};
    uint32_t p[4] = {0x67000000, 0, 0, 0x00100008};
    int mode, before;
    gpu.vram = palette;
    texture = TEX_PALETTED | (2<<10) | 7;
    for (mode = 0; mode < 4; ++mode) {
        memset(mask_parts,0,sizeof(mask_parts));
        palette[1] = 0x7fff;
        palette[2] = 0x8000;
        ex_regs[1] = mode << 5;
        before = g_prim_count;
        expected_blend = mode+1;
        count = 0;
        pass_count = 0;
        dispatch(p);
        assert(count == 2 && g_cur_blend == mode+1 && g_prim_count == before+1);
        memset(mask_parts,0,sizeof(mask_parts));
        palette[2] = 0;
        count = expected_blend = 0;
        pass_count = 0;
        dispatch(p);
        assert(count == 1 && pass_cluts[0] == 0 && g_cur_blend == mode+1);
        memset(mask_parts,0,sizeof(mask_parts));
        palette[1] = 0x8000;
        expected_blend = mode+1;
        count = 0;
        pass_count = 0;
        dispatch(p);
        assert(count == 1 && pass_cluts[0] == 0);
    }
    /* Direct color must bypass even a warm mixed palette entry. */
    memset(mask_parts,0,sizeof(mask_parts));
    palette[2]=0x7fff;
    assert(mask_palette_parts(0,0)==CLUT_PARTS);
    ex_regs[1]=256; count=pass_count=0; expected_blend=1;
    dispatch(p);
    assert(count==1 && pass_cluts[0]==0);
    gpu.vram = NULL;
}

int main(void)
{
    static const int paths[] = { 7, TEX_PALETTED | (2<<10) | 7, TEX_FROMRT };
    static const unsigned base[] = {0x24,0x2c,0x34,0x3c,0x64,0x6c,0x74,0x7c};
    unsigned i,j,k,mode;
    for (i=0; i<256; ++i) {
        assert(texel_center[i] == (float)i + 0.5f);
        assert(texel_center[i] * (1.0f/256.0f) == ((float)i + 0.5f) / 256.0f);
    }
    for (i=0; i<3; ++i) {
        texture = paths[i];
        for (j=0; j<8; ++j) for (k=0; k<4; ++k) {
            for (mode=0; mode<4; ++mode) {
                check(base[j]+k,0,mode);
                check(base[j]+k,0x4b018d,mode);
            }
        }
    }
    for (i=0;i<65536;++i) {
        ex_regs[1]=0xe1003fffu;
        polygon_page(ex_regs,i);
        assert(ex_regs[1]==(0xe1003e00u | (i&511u)));
    }
    sprite_test();
    {
        /* Pixel-aligned quad. The next row contains its 16-color palette. */
        uint32_t quad[9] = {0x2c808080,0,0x08000000,32,32,32<<16,32<<8,(32<<16)|32,(32<<8)|32};
        assert(palette_edge(quad));
        g_texwin = 1;
        assert(!palette_edge(quad));
        g_texwin = 0;
        ++quad[3];
        assert(!palette_edge(quad));
        --quad[3];
        quad[2] += 0x00010000;
        assert(!palette_edge(quad));
    }
    puts("Mixed, opaque and STP-only sprites passed");
    puts("Texture colors passed 32 GP0 opcodes x 3 texture paths x 2 RGB inputs x 4 blend modes");
    return 0;
}
