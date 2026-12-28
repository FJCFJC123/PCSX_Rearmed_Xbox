/* Host test of Xbox display reservations and partial allocation failure. */
#include <assert.h>
#include <stdio.h>
#include "../../xbox/xbox_feedback.h"
#include "../../xbox/xbox_pace.h"
struct D3DPalette { int index; };
enum { FALSE, TRUE, D3DTSS_COLOROP, D3DTOP_DISABLE, D3DTOP_MODULATE2X, D3DRS_ALPHATESTENABLE };
#define FAILED(n) ((n)<0)
#define IDX_POOL_N 288
enum { D3DUSAGE_RENDERTARGET, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, D3DCLEAR_TARGET };
static int g_fb_w, g_fb_h, created, released, cleared, bound, fail;
struct IDirect3DSurface8 {
    void Release() { ++released; }
};
struct IDirect3DTexture8 {
    IDirect3DSurface8 surface;
    int GetSurfaceLevel(int, IDirect3DSurface8 **out) {
        if (fail == created) return -1;
        *out = &surface;
        return 0;
    }
    void Release() { ++released; }
};
static IDirect3DTexture8 textures[4], *g_comp_tex, *g_dbuf1_tex;
static IDirect3DSurface8 *g_comp, *g_dbuf1;
static struct Device {
    int mode, alpha, state_calls, texture_calls, palette_calls;
    D3DPalette *palette;
    IDirect3DTexture8 *texture;
    void SetTextureStageState(int stage,int state,int op) {
        assert(!stage && state==D3DTSS_COLOROP); mode=op; ++state_calls;
    }
    void SetRenderState(int state,int on) {
        assert(state==D3DRS_ALPHATESTENABLE); alpha=on; ++state_calls;
    }
    void SetTexture(int stage,IDirect3DTexture8 *t) {
        assert(!stage); texture=t; ++texture_calls;
    }
    void SetPalette(int stage,D3DPalette *p) {
        assert(!stage); palette=p; ++palette_calls;
    }
    int CreateTexture(int w,int h,int,int usage,int fmt,int,IDirect3DTexture8 **t) {
        assert(w == (g_fb_h==720 ? 960 : 1920) && h == g_fb_h && usage == D3DUSAGE_RENDERTARGET && fmt == D3DFMT_LIN_A8R8G8B8);
        assert(created < 4);
        *t = &textures[created++];
        return 0;
    }
    int SetRenderTarget(IDirect3DSurface8 *s,void *) { assert(s); ++bound; return 0; }
    void Clear(int,int,int,int,float,int) { ++cleared; }
} device, *g_dev = &device;

#include "targets_under_test.h"

static void replay()
{
    D3DPalette a = {1}, b = {2};
    ReplayState s;
    s.bind(0,NULL,NULL);
    s.bind(0,NULL,NULL);
    assert(device.mode==D3DTOP_DISABLE && !device.alpha && !device.texture);
    assert(device.texture_calls==1 && device.state_calls==2);
    s.bind(1,textures,NULL);
    s.bind(2,textures+1,&a);
    s.bind(2,textures+1,&b);
    s.bind(2,textures+1,&b);
    assert(device.mode==D3DTOP_MODULATE2X && device.alpha);
    assert(device.state_calls==4 && device.texture_calls==3 && device.palette_calls==2);
    assert(device.texture==textures+1 && device.palette==&b);
    s.invalidate();  /* upload or feedback invalidates all deferred geometry state */
    s.bind(2,textures+1,&b);
    assert(device.state_calls==6 && device.texture_calls==4 && device.palette_calls==3);
    s.bind(0,NULL,NULL);
    assert(!device.texture && !device.alpha && device.mode==D3DTOP_DISABLE);
}

static void feedback()
{
    FeedbackBounds f;
    assert(!f.any && !f.partial());
    f.include(19.5f, 240.0f);
    f.include(60.0f, 300.5f);
    assert(f.partial() && f.left==16 && f.top==224 && f.right==64 && f.bottom==304);
    f.include(256, 512);
    assert(f.partial() && f.left==16 && f.right==272 && f.bottom==512);
    f.include(1025, 256);
    assert(f.any && !f.partial());
    FeedbackBounds edges;
    edges.include(1024, 0);
    assert(edges.partial() && edges.top==0 && edges.right==1024);
    edges.include(0, 512);
    assert(!edges.partial());
    FeedbackBounds invalid;
    invalid.include(-0.1f, 0);
    assert(invalid.any && !invalid.partial());
}

static void pace()
{
    assert(xbox_cycle_cost(0,0)==100 && xbox_cycle_cost(0,1)==80);
    assert(xbox_cycle_cost(0,2)==67 && xbox_cycle_cost(0,3)==60);
    assert(xbox_cycle_cost(1,2)==100 && xbox_cycle_cost(0,4)==100);
    PaceMeter m = {};
    m.present(0, 120);
    for (unsigned i=1;i<=15;++i) m.present(500*i/15, 120+2*i);
    assert(m.fps==30 && m.vbl==60);
    for (unsigned j=1;j<=25;++j) m.present(500+20*j, 150+j);
    assert(m.fps==50 && m.vbl==50);
    PaceMeter wrap = {};
    wrap.present(0xffffff00u, 10);
    wrap.present(244, 40);
    assert(wrap.fps==2 && wrap.vbl==60);
}

int main()
{
    replay(); feedback(); pace();
    puts("Replay state, VRAM sampling bounds, CPU choices and FPS/VBL passed");
    int direct, indexed;
    g_fb_w = 1280; g_fb_h = 720;
    display_budget(&direct,&indexed);
    assert(!created && direct == 208 && indexed == 288);
    g_page_w = g_fb_w = 1920; g_fb_h = 1080;
    fail = 1;
    display_budget(&direct,&indexed);
    assert(created == 1 && released == 1 && !g_comp_tex && !g_comp && !g_dbuf1);
    fail = 3;
    display_budget(&direct,&indexed);
    assert(direct == 96 && indexed == 160 && created == 3 && released == 2);
    assert(g_comp && g_comp_tex && !g_dbuf1 && !g_dbuf1_tex && !bound);
    assert(5*1920*1080*4 + (direct*2+indexed)*65536 <= 5*1280*720*4 + (208*2+288)*65536);
    ensure_band1();
    assert(g_dbuf1 && g_dbuf1_tex && bound == 1 && cleared == 1 && created == 4);
    display_budget(&direct,&indexed);
    ensure_band1();
    assert(created == 4 && cleared == 1 && bound == 1);
    assert(display_page_width(128,1280,720,960)==1280);
    assert(display_page_width(0,1280,720,960)==1280);
    assert(display_page_width(64,1280,720,1280)==1280);
    assert(display_page_width(64,640,480,640)==640);
    assert(display_page_width(128,1920,1080,1440)==1920);
    g_fb_w=1280; g_fb_h=720;
    g_page_w=display_page_width(64,g_fb_w,g_fb_h,960);
    assert(g_page_w==960 && page_dest_x()==160);
    g_comp=g_dbuf1=NULL; g_comp_tex=g_dbuf1_tex=NULL;
    created=cleared=bound=fail=0;
    assert(allocate_display_rt(&g_comp_tex,&g_comp));
    ensure_band1();
    assert(created==2 && cleared==1 && bound==1 && g_dbuf1 && g_comp);
    assert((1280-g_page_w)*720*4*2==1843200);
    puts("HD display allocation, cache budget and retry passed");
    return 0;
}
