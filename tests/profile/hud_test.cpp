// Exercise the shared native/projection state and Xbox scissor API.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xbox_dx8.h"
struct D3DRECT { long x1,y1,x2,y2; };
#define FALSE 0
#define XP_INC(x) ((void)0)
static int changes, flushes, enabled, draws;
static D3DRECT bounds;
static struct MockDevice {
    void SetScissors(int n, int exclusive, const D3DRECT *area) {
        assert(!exclusive && (n == 0 || n == 1));
        assert(!!n == !!area);
        if (area) bounds = *area;
        enabled = n; ++changes;
    }
} device, *g_dev = &device;
static struct { int type,fx,fy,fw,fh; } g_rtcmd[3];
static void flush_batch() { ++flushes; }
#include "xbox_draw_area.h"

static int g_off_x, g_off_y, g_scr_w=320, g_scr_h=214, g_px_off=160, g_py_off=0, g_crop=13;
static int g_img_w_px=960, g_img_h_px=720, g_prim_count, g_cur_blend;
static float g_sx=3, g_sy=720.0f/214;
static int base_y;
static int geo_base_x() { return 0; }
static int geo_base_y() { return base_y; }
static dx8_vert seen[16][6];
void xbox_dx8_draw_tris(const dx8_vert *p, int n, int blend) {
    assert(draws<16 && n==2 && blend==g_cur_blend);
    memcpy(seen[draws++],p,sizeof seen[0]);
}
#include "hud_under_test.h"

static void clipping()
{
    uint32_t regs[8] = {};
    regs[3] = 250 | (170<<10);
    regs[4] = 309 | (221<<10);
    update_draw_area(regs);
    update_draw_area(regs);
    assert(flushes==1);
    assert(screen_area.left==910 && screen_area.right==1090);
    assert(screen_area.top==529 && screen_area.bottom==704);
    remember_area(0);
    AreaState clip;
    assert(clip.replay(0) && enabled && bounds.x2==310 && bounds.y2==222);
    assert(clip.replay(0) && changes==1);
    g_rtcmd[1].type=2; // image upload must not inherit the clip
    assert(clip.replay(1) && !enabled);
    base_y=256;
    regs[3]+=256<<10; regs[4]+=256<<10;
    update_draw_area(regs);
    assert(!same_area(0) && flushes==2);
    assert(screen_area.top==529 && screen_area.bottom==704);
    regs[3]=896 | (384<<10); regs[4]=959 | (511<<10);
    update_draw_area(regs);
    assert(area_empty(screen_area) && !area_empty(native_area));
    remember_area(2);
    assert(clip.replay(2) && enabled && bounds.x1==896 && bounds.y1==384);
    clip.reset(); assert(!enabled);
    regs[3]=100; regs[4]=80;
    update_draw_area(regs);
    remember_area(0);
    assert(!clip.replay(0));
    base_y=0;
}
static void lines()
{
    uint32_t border[] = { 0x4c505050,0x0017000f,0x00170076,0x00220076,0x0022000f,0x55555555 };
    uint32_t mono[] = {0x40010203,0x00030005,0x00030002};
    uint32_t shade[] = {0x520000ff,0x00010001,0x00ff0000,0x00030005};
    uint32_t chain[] = {0x580000ff,0x00010001,0x0000ff00,0x00030002,0x00ff0000,0x00070003,0x55555555};
    assert(packet(border,5,3)==-1 && draws==0);
    assert(packet(border,6,3)==6 && draws==3);
    assert(seen[0][0].nx==15 && seen[0][2].nx==118);
    assert(seen[1][0].nx==118 && seen[1][2].ny==34);
    assert(seen[2][0].nx==15 && seen[2][2].nx==119 && seen[2][2].ny==35);
    assert(packet(mono,3,2)==3 && seen[3][0].nx==2 && seen[3][2].nx==6);
    assert(packet(shade,4,3)==4 && seen[4][0].color==0xffff0000 && seen[4][2].color==0xff0000ff);
    assert(packet(chain,6,4)==-1 && draws==5);
    assert(packet(chain,7,4)==7 && draws==7);
    draw_line(0,0,0,0,1); assert(draws==8 && seen[7][2].nx==1 && seen[7][2].ny==1);
    draw_line(0,0x02000000,0,0,1); assert(draws==8);
}
int main()
{
    clipping(); lines();
    puts("Drawing areas, band switches, transfers, lines and polylines passed");
    return 0;
}
