/* Run the menu, boot gate and final display pass with a mock device. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "xbox_gui_settings.h"
#include "xbox_fan.h"

#define XP_GENERAL
enum { N_BTN=5, PGXP_GEOMETRY=1, D3DRS_BLENDOP=1, D3DBLENDOP_ADD=1 };
static int saves, boots, draws, mem, perf, status, xp_cpu_percent;
static unsigned xp_run_mode=2;
static const char *g_path_roms="R", *g_path_covers="C", *g_path_bios="B";
static int xbox_dx8_ram_mb(void) { return 64; }
static void xbox_config_save(void) { ++saves; }
static struct { int cycle_multiplier; } Config = {100};
char CdromId[11];
#define xp_init(...) (++boots)
struct Device { void SetRenderState(int,int) { ++draws; } };
static Device device, *g_dev=&device;
static void set_states() { ++draws; }
static void draw_overlay(int,unsigned) { ++perf; }
static void draw_mem_overlay() { ++mem; }
static void draw_corner() { ++status; }
typedef unsigned long DWORD;
static int g_fb_w, g_fb_h, g_ov_n, fills, batches;
static xbox_fan_view panel;
extern "C" int xbox_fan_snapshot(xbox_fan_view *v) { *v=panel; return 1; }
static void ov_rect(float x, float y, float w, float h, DWORD c)
{
    assert(x >= 0 && y >= 0 && w > 0 && h > 0);
    assert(x+w <= g_fb_w && y+h <= g_fb_h);
    if (c==0xff55f0bf || c==0xffffbb59) ++fills;
    g_ov_n+=6;
    assert(g_ov_n<=8192);
}
static void ov_flush() { assert(g_ov_n); g_ov_n=0; ++batches; }
#include "overlay_under_test.h"
static void fan_layout()
{
    int widths[]={640,1280,1920}, heights[]={480,720,1080};
    for (int i=0; i<3; ++i) {
        g_fb_w=widths[i]; g_fb_h=heights[i];
        for (int pct=FAN_AUTO;pct<=100;pct+=10) {
            panel.open=1;
            panel.selected=panel.active=pct;
            panel.cpu=panel.board=panel.drive=100;
            panel.confirm=pct>=0 && pct<20;
            batches=0;
            draw_fan_panel();
            assert(batches==2 && !g_ov_n);
        }
        panel.open=0;
        panel.confirm=0;
        panel.notice="FAN ERROR / RETRYING AUTO";
        batches=0;
        draw_fan_panel();
        assert(batches==1 && !g_ov_n);
        panel.notice=NULL;
    }
}

int main()
{
    assert(!xbox_debug_overlay_enabled());
    assert(g_cats[1].nrows==8 && g_cats[3].nrows==5);
    assert(!strcmp(vid_rows[VID_DEBUG_ROW].name,"Debug Overlay"));
    assert(!strcmp(vid_rows[VID_RES_ROW].name,"Resolution"));
    assert(!strcmp(xbox_rows[XBOX_FTP_ROW].name,"FTP"));

    assert(!strcmp(xbox_rows[XBOX_FAN_ROW].name,"Fan Override"));
    assert(xbox_rows[XBOX_FAN_ROW].type==ROW_SLIDER);
    assert(xbox_gui_fan_target()==FAN_AUTO);
    xbox_rows[XBOX_FAN_ROW].val=60;
    g_gui_settings.chd_live=1;
    g_gui_settings.gui_sfx=0;
    g_gui_settings.ftp_enabled=1;
    g_gui_settings.video_mode=1;
    gui_load_settings();
    assert(!vid_rows[VID_DEBUG_ROW].val && vid_rows[VID_RES_ROW].val==1);
    assert(xbox_rows[1].val && !xbox_rows[2].val && xbox_rows[XBOX_FTP_ROW].val);
    xp_run_mode=0;
    gui_commit_settings();
    assert(xbox_gui_fan_target()==60);
    assert(saves==1 && xp_run_mode==2 && !xbox_debug_overlay_enabled());
    boot_recorder();
    xbox_dx8_overlay(1);
    xbox_dx8_overlay_cycle();
    draw_profile_overlays(1,0);
    assert(!boots && !draws && !perf && !mem && !status && g_overlay_mode==1);

    vid_rows[VID_DEBUG_ROW].val=1;
    xbox_rows[1].val=0;
    xbox_rows[2].val=1;
    xp_run_mode=1;
    gui_commit_settings();
    assert(saves==2 && xp_run_mode==1 && xbox_debug_overlay_enabled());
    assert(!g_gui_settings.chd_live && g_gui_settings.gui_sfx && g_gui_settings.ftp_enabled);
    gui_load_settings();
    assert(vid_rows[VID_DEBUG_ROW].val && vid_rows[VID_RES_ROW].val==1);
    boot_recorder();
    assert(boots==1);
    xbox_dx8_overlay(1);
    draw_profile_overlays(1,0);
    assert(perf==1 && mem==0 && status==1);
    xbox_dx8_overlay_cycle();
    draw_profile_overlays(1,0);
    assert(perf==1 && mem==1 && status==2);
    xbox_dx8_overlay_cycle();
    draw_profile_overlays(1,0);
    assert(perf==1 && mem==1 && status==3 && draws==6);
    vid_rows[VID_DEBUG_ROW].val=0;
    gui_commit_settings();
    boot_recorder();
    draw_profile_overlays(1,0);
    assert(boots==1 && status==3 && draws==6 && xp_run_mode==2);
    fan_layout();
    puts("Fan panel passed 480, 720 and 1080 bounds and vertex capacity");
    puts("Debug Overlay passed menu placement, settings, boot gate, draw suppression and panel cycling");
    return 0;
}
