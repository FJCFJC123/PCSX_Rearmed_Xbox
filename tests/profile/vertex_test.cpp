/* Test the production vertex allocator and display selection without a GPU. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#define XP_PROBE
static unsigned xp_vertex_heap, xp_mode_attempt, xp_boot_video, xp_mode_result, xp_video_flags;
static int failures, allocations;
static const unsigned RT_VTX=16384, PAGE_READWRITE=4;
struct DXVT { unsigned v[9]; };
struct DXV { unsigned v[6]; };
static DXVT *g_btex;
static DXV *g_bflat;
static void *MmAllocateContiguousMemoryEx(unsigned bytes, unsigned low, unsigned high, unsigned align, unsigned flags)
{
    assert(bytes == RT_VTX*(allocations ? 24u : 36u));
    assert(!low && high == 0x7FFFFFFF && align == 4096 && flags == PAGE_READWRITE);
    return (failures & (1 << allocations++)) ? NULL : malloc(bytes);
}
typedef unsigned DWORD;
typedef long HRESULT;
#define SUCCEEDED(x) ((x)>=0)
#define ZeroMemory(p,n) (*(p)=D3DPRESENT_PARAMETERS{})
enum { D3DPRESENTFLAG_PROGRESSIVE=1, D3DPRESENTFLAG_INTERLACED=2, D3DPRESENTFLAG_WIDESCREEN=4,
       XC_VIDEO_FLAGS_HDTV_480p=16, XC_VIDEO_FLAGS_HDTV_720p=32, XC_VIDEO_FLAGS_HDTV_1080i=64,
       XC_VIDEO_FLAGS_WIDESCREEN=128, D3DFMT_X8R8G8B8=1, D3DSWAPEFFECT_FLIP, D3DPRESENT_INTERVAL_ONE,
       D3D_SDK_VERSION, D3DDEVTYPE_HAL, D3DCREATE_HARDWARE_VERTEXPROCESSING };
struct D3DPRESENT_PARAMETERS {
    int BackBufferWidth,BackBufferHeight,BackBufferFormat,BackBufferCount,SwapEffect;
    unsigned Flags,FullScreen_RefreshRateInHz,FullScreen_PresentationInterval;
};
struct IDirect3DDevice8 {} hardware;
static int first, max_height, selected_h, selected_w;
struct IDirect3D8 {
    void SetPushBufferSize(unsigned,unsigned) {}
    HRESULT CreateDevice(int,int,void*,int,D3DPRESENT_PARAMETERS *p,IDirect3DDevice8 **out) {
        if (!first) first=p->BackBufferHeight;
        if (p->BackBufferHeight>max_height) return (HRESULT)0x8876086c;
        *out=&hardware;
        return 0;
    }
} mock;
static IDirect3D8 *Direct3DCreate8(int) {return &mock;}
static void xbox_dx8_set_device(IDirect3DDevice8 *d) {assert(d==&hardware);}
static void xbox_dx8_set_req_mode(int) {}
static void xbox_dx8_set_vf(int bits) {assert(bits==3);}
static unsigned flip_count;
static void xbox_dx8_set_flip_count(unsigned count) { flip_count=count; }
static void xbox_dx8_set_screen(int w,int h) {selected_w=w; selected_h=h;}
static struct {int video_mode;} g_gui_settings;
#include "vertex_under_test.h"
int main()
{
    for (failures=0; failures<4; ++failures) {
        allocations=0;
        vertex_buffers();
        vertex_buffers();
        assert(allocations==2 && g_btex && g_bflat && xp_vertex_heap==(unsigned)failures);
        g_btex[RT_VTX-1].v[8]=7;
        g_bflat[RT_VTX-1].v[5]=9;
        free(g_btex); free(g_bflat); g_btex=NULL; g_bflat=NULL;
    }
    for (int ram=0; ram<2; ++ram) for (int mode=0; mode<3; ++mode) {
        const int h[]={480,720,1080}, w[]={640,1280,1920};
        const int attempt=ram||mode<2 ? mode : 1;
        for (int cap=0; cap<3; ++cap) {
            first=0; max_height=h[cap]; g_gui_settings.video_mode=mode;
            choose_mode(ram,XC_VIDEO_FLAGS_HDTV_480p|XC_VIDEO_FLAGS_HDTV_720p);
            assert(first==h[attempt] && xp_mode_attempt==(unsigned)attempt);
            assert(xp_boot_video==(unsigned)mode && xp_video_flags==3);
            assert(xp_mode_result==(attempt>cap?0x8876086cu:0u));
            int actual=attempt<cap ? attempt : cap;
            assert(flip_count==(ram?3u:2u));
            assert(selected_w==w[actual] && selected_h==h[actual]);
        }
    }
    puts("Vertex storage, allocator fallbacks and 18 device selection scenarios passed");
    return 0;
}
