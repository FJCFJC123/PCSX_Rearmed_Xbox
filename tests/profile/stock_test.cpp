/* Exercise the real launcher teardown, overlay glyph table and direct page allocator. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define FAILED(n) ((n)<0)
enum { D3DFMT_LIN_A1R5G5B5, D3DPOOL_DEFAULT };
static int g_is128,g_tex_loaded,g_ram_mb,g_fb_w,g_fb_h,g_texpool_n;
static int released,waits,tries,fail;
struct IDirect3DTexture8 { void Release() { ++released; } };
static IDirect3DTexture8 textures[210], *g_texpool[208];
struct guitex { IDirect3DTexture8 *t; int w,h; };
static guitex g_tx_outer,g_tx_filter,g_tx_filter_h,g_tx_cover,g_tx_dir,g_tx_dir_h;
static guitex g_tx_title,g_tx_btn[3],g_cover_img,g_tx_font;
static struct Device {
    void SetTexture(int stage, IDirect3DTexture8 *t) { assert(!stage && !t); }
    void BlockUntilIdle() { ++waits; }
    int CreateTexture(int w,int h,int levels,int usage,int fmt,int pool,IDirect3DTexture8 **t) {
        assert(w==256 && h==256 && levels==1 && !usage);
        assert(fmt==D3DFMT_LIN_A1R5G5B5 && pool==D3DPOOL_DEFAULT);
        assert(tries<208);
        if (++tries==fail) return -1;
        *t=&textures[tries-1];
        return 0;
    }
} device,*g_dev=&device;
#include "stock_under_test.h"

static void launch(int upper)
{
    g_is128=upper; g_tex_loaded=1; released=waits=0;
    g_tx_font.t=&textures[208]; g_tx_font.w=1024; g_tx_font.h=384;
    g_tx_dir.t=&textures[209]; g_tx_dir.w=g_tx_dir.h=32;
    xbox_gui_release_textures();
    assert(!g_tex_loaded && released==1 && xbox_gui_vram_bytes()==1572864u);
    xbox_gui_finish_preload();
    xbox_gui_finish_preload();
    assert(waits==1-upper && released==2-upper);
    assert(xbox_gui_vram_bytes()==(upper?1572864u:0u));
}
static void pool(int ram,int w,int h,int limit,int failure)
{
    g_ram_mb=ram; g_fb_w=w; g_fb_h=h;
    g_texpool_n=tries=0; fail=failure;
    create_low_pool(limit);
}
int main()
{
    launch(0); launch(0); launch(1);
    assert(sizeof(DFONT)/sizeof(DFONT[0])==sizeof(DFONT_CHARS)-1);
    const char *s="0123456789.MEMORYTOTALUSEDFREEPSJITINDEXFBPALRTSWAPPUSHCMDPGXPGUISYSPAGESFLIPRETRYMISS";
    while (*s) { assert(strchr(DFONT_CHARS,*s)); ++s; }
    pool(64,1280,720,16,0);
    assert(g_texpool_n==4);
    for (int i=4;i<16;++i) assert(xbox_dx8_grow_direct() && g_texpool_n==i+1);
    assert(!xbox_dx8_grow_direct() && tries==16);
    pool(64,1280,720,16,6);
    assert(xbox_dx8_grow_direct() && !xbox_dx8_grow_direct());
    assert(!xbox_dx8_grow_direct() && tries==6 && g_texpool_n==5);
    assert(g_texpool[0]==textures && g_texpool[4]==textures+4);
    pool(64,1280,720,16,3);
    assert(g_texpool_n==2 && !xbox_dx8_grow_direct() && tries==3);
    pool(64,640,480,16,0);
    assert(g_texpool_n==16);
    pool(128,1280,720,208,0);
    assert(g_texpool_n==208 && !xbox_dx8_grow_direct());
    puts("Launcher lifetime, memory display glyphs and direct texture allocation passed");
    return 0;
}
