// Exercise the Xbox blit and glue code on the host without an Xbox SDK device.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "xbox_dx8.h"

typedef unsigned long DWORD;
struct D3DLOCKED_RECT { int Pitch; void *pBits; };
enum { D3DTSS_COLOROP, D3DTOP_SELECTARG1, D3DRS_ALPHATESTENABLE,
       D3DRS_ALPHABLENDENABLE, D3DPT_TRIANGLELIST, FVF_TEX, FALSE };
#define FAILED(n) ((n) < 0)
#define PSX_GPU_STATUS_RGB24 1
static struct {
    struct { int src_x, src_y, w, h; } screen;
    unsigned status;
} gpu;
static int g_scene = 1, g_bmode, g_bslot, g_bblend;
static int g_img_x = 4, g_img_y = 2, g_img_w = 24, g_img_h = 12;
static int g_fb_w=640,g_fb_h=480;
struct D3DRECT { int x1,y1,x2,y2; };
static D3DRECT cleared[4];
static int rects;
enum { D3DTSS_ADDRESSU=100,D3DTSS_ADDRESSV,D3DTADDRESS_CLAMP,D3DTSS_MAGFILTER,
       D3DTSS_MINFILTER,D3DTEXF_POINT,D3DCLEAR_TARGET };
static int flushes, invalidations, draws;
static void flush_batch() { ++flushes; }
static void invalidate_state_cache() { ++invalidations; }
#include "display_types.h"
static DXVT captured[6];

static struct Texture {
    bool locked, fail;
    unsigned short data[8][16];
    int LockRect(int, D3DLOCKED_RECT *r, void *, int) {
        assert(!locked && flushes == draws + 1);
        if (fail) return -1;
        locked = true;
        r->pBits = data;
        r->Pitch = sizeof data[0];
        return 0;
    }
    void UnlockRect(int) { assert(locked); locked = false; }
} texture, *g_vram_tex = &texture;
typedef Texture IDirect3DTexture8;
static Texture *g_strip_tex;
enum { D3DFMT_LIN_X8R8G8B8, D3DPOOL_DEFAULT };
static struct Device {
    bool no_memory;
    int CreateTexture(int w, int h, int, int, int fmt, int, Texture **out) {
        assert(w == 1024 && h == DX8_STRIP_ROWS && fmt == D3DFMT_LIN_X8R8G8B8);
        if (no_memory) return -1;
        *out = &texture;
        return 0;
    }
    void SetTextureStageState(int, int, int) {}
    void SetRenderState(int, int) {}
    void SetTexture(int, Texture *t) { assert(!t || (t == &texture && !t->locked)); }
    void Clear(int n,D3DRECT *r,int flags,int color,float,int) {
        assert(n<=4 && flags==D3DCLEAR_TARGET && color==0);
        memcpy(cleared,r,n*sizeof(*r)); rects=n;
    }
    void SetVertexShader(int fvf) { assert(fvf == FVF_TEX); }
    void DrawPrimitiveUP(int, int n, const DXVT *v, size_t stride) {
        assert(n == 2 && stride == sizeof(DXVT));
        memcpy(captured, v, sizeof captured);
        ++draws;
    }
} device, *g_dev = &device;
static int front_band() { return 1; }
static Texture *band_tex(int b) { assert(b==1); return &texture; }
#include "display_under_test.h"

static void scanout_test()
{
    gpu.screen.w = 640; gpu.screen.h = 480; gpu.screen.src_y = 16;
    assert(xbox_dx8_show_draw_band(0));
    assert(xbox_dx8_show_draw_band(1));
    gpu.status = PSX_GPU_STATUS_RGB24;
    assert(!xbox_dx8_show_draw_band(0));
    gpu.status = 0;
    gpu.screen.src_y = 33;
    assert(!xbox_dx8_show_draw_band(0)); // wrapped screen
    gpu.screen.src_y = 0;
    gpu.screen.w = 512;
    assert(!xbox_dx8_show_draw_band(0)); // two side by side
    gpu.screen.w = 640; gpu.screen.h = 256;
    assert(!xbox_dx8_show_draw_band(1)); // two stacked
    assert(xbox_dx8_show_draw_band(2));
}

static void upload_test()
{
    unsigned short src[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    memset(&captured, 0xcd, sizeof captured);
    xbox_dx8_blit_vram_rect(src, 4, 2, 50, 90, 4, 2);
    assert(draws == 1 && invalidations == 1);
    assert(texture.data[1][0] == 5 && texture.data[0][4] == 0);
    assert(captured[0].x == 50 && captured[2].y == 92);
    for (int j = 0; j < 6; ++j) {
        const DXVT &v = captured[j];
        assert(v.rhw == 1 && v.z == 0 && v.color == 0xffffffff);
        assert(v.u - (v.x - 50) > 0 && v.u - (v.x - 50) < 0.5f);
        assert(v.v - (v.y - 90) > 0 && v.v - (v.y - 90) < 0.5f);
    }
    xbox_dx8_blit_vram_bg(src, 4, 2);
    assert(draws == 2 && captured[2].x == 28 && captured[2].y == 14);
    assert(captured[2].u == 4 && captured[2].v == 2);
    for (int j = 0; j < 6; ++j) assert(captured[j].rhw == 1);
    unsigned int rgb[] = { 0x0007192b, 0x00ffaa11, 0x00123456, 0x00ba5432 };
    assert(!xbox_dx8_restore_strip(rgb, 2, DX8_STRIP_ROWS + 1, 0, 0));
    device.no_memory = true;
    assert(!xbox_dx8_restore_strip(rgb, 2, 2, 0, 0));
    device.no_memory = false;
    assert(xbox_dx8_restore_strip(rgb, 2, 2, 10, 12));
    assert(draws == 3 && captured[0].x == 10 && captured[2].y == 14);
    assert(!memcmp(texture.data[0], rgb, 8) && !memcmp(texture.data[1], rgb+2, 8));
    texture.fail = true;
    xbox_dx8_blit_vram_rect(src, 4, 2, 0, 0, 4, 2);
    assert(draws == 3 && invalidations == 3 && !texture.locked);
}

static void saved_rect_test()
{
    assert(display_end(291, 480, 428) == 327);
    assert(display_end(292, 480, 428) == 328);
    assert(display_end(428, 720, 428) == 720);
    static unsigned short vram[512][1024];
    unsigned int bb[4][16] = {};
    bb[1][2] = 0x00ff0000; bb[1][3] = 0x0000ff00; bb[2][4] = 0x000000ff;
    vram[401][903] = vram[61][53] = 17;
    save_display_rect(&bb[0][0], 12, 4, sizeof bb[0], &vram[0][0], 50, 60, 900, 400, 4, 2, 2, 1, 7, 3);
    assert(upload_pixels[0] == 0xfc00 && upload_pixels[1] == 0x83e0 && upload_pixels[9] == 0x801f);
    assert(saved_rect.rgb_offset == 7 * 3 + 4 * 2);
    for (int row = 0; row < 3; ++row)
        assert(!memcmp(upload_pixels + saved_rect.rgb_offset + row * 14, &bb[1+row][2], 28));
    invalidate_saved_rect(896, 400, 4, 2); // adjacent write
    assert(matches_saved_rect(&vram[0][0], 900, 400, 50, 60, 4, 2, 2, 1, 7, 3));
    assert(!matches_saved_rect(&vram[0][0], 901, 400, 50, 60, 4, 2, 2, 1, 7, 3));
    assert(!matches_saved_rect(&vram[0][0], 900, 400, 50, 60, 4, 2, 2, 1, 7, 2));
    vram[61][53] ^= 1;
    assert(!matches_saved_rect(&vram[0][0], 900, 400, 50, 60, 4, 2, 2, 1, 7, 3));
    invalidate_saved_rect(903, 401, 4, 2);
    assert(!saved_rect.valid);
    save_display_rect(&bb[0][0], 1024, 512, 4096, &vram[0][0], 50, 60, 900, 400, 4, 2, 0, 0, 1024, 512);
    assert(!saved_rect.valid); // too little space for image plus native words
}

unsigned int xbox_gpu_mask_mode;

static void mask_and_snapshot_test()
{
    for (int mask = 0; mask < 4; ++mask) {
        xbox_gpu_mask_mode = DX8_MASK_ACTIVE | mask;
        for (int blend = 0; blend <= 4; ++blend) {
            assert(dx8_flat_batch(blend) == (mask == 3 && blend == 2 ? DX8_MASK_ADD : blend));
            assert(dx8_texture_batch(blend) == blend);
        }
    }
    xbox_gpu_mask_mode = DX8_MASK_ACTIVE | DX8_MASK_SOLID;
    assert(dx8_texture_batch(0) == DX8_MASK_CLEAR);
    assert(dx8_texture_batch(2) == 2);
    xbox_gpu_mask_mode = 0;
    assert(dx8_texture_batch(0) == 0 && dx8_flat_batch(2) == 2);
    for (int b = -1; b <= 1; ++b) {
        assert(dx8_snapshot_source(b, 0) == b);
        assert(dx8_snapshot_source(b, 1) == b);
    }
    assert(dx8_snapshot_source(DX8_RENDERED_BAND1, 0) == 0);
    assert(dx8_snapshot_source(DX8_RENDERED_BAND1, 1) == 1);
}

static void compact_test()
{
    g_fb_w=1280; g_fb_h=g_img_h=720;
    g_img_x=160; g_img_y=0; g_img_w=960;
    g_page_w=display_page_width(64,g_fb_w,g_fb_h,g_img_w);
    assert(xbox_dx8_img_x()==0);
    draw_band_quad(1,0);
    assert(captured[0].x==0 && captured[2].x==960 && captured[2].u==960);
    present_comp_quad();
    assert(captured[0].x==160 && captured[0].u==0 && captured[0].y==0);
    assert(captured[2].x==1120 && captured[2].u==960 && captured[2].v==720);
    clear_pillarbox_bars();
    assert(rects==2 && cleared[0].x1==0 && cleared[0].x2==160);
    assert(cleared[1].x1==1120 && cleared[1].x2==1280);
    assert(cleared[0].y2==720 && cleared[1].y2==720);
    g_page_w=display_page_width(128,g_fb_w,g_fb_h,g_img_w);
    assert(xbox_dx8_img_x()==160);
    present_comp_quad();
    assert(captured[0].x==0 && captured[2].x==1280 && captured[2].u==1280);
    g_img_x=rects=0; g_img_w=1280;
    clear_pillarbox_bars();
    assert(!rects);
}

int main()
{
    mask_and_snapshot_test();
    scanout_test();
    upload_test();
    saved_rect_test();
    compact_test();
    puts("Display selection, Xbox blits and saved regions passed");
    return 0;
}
