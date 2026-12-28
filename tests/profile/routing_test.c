/* Host checks for display selection, hidden uploads and movie data. */
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include "xbox_dx8.h"
#define PSX_GPU_STATUS_RGB24 1
#define PSX_GPU_STATUS_BLANKING 2
#define XP_INC(x) ((void)0)
static unsigned short memory[1024*512];
static struct psx_gpu {
    unsigned short *vram;
    unsigned status;
    struct { int src_x, src_y, w, h; } screen;
} gpu = { memory, 0, {0, 240, 320, 240} };
static int g_disp_x, g_disp_y, g_disp_w=320, g_disp_h=240, g_crop=13;
static int g_flip_mode_w=640, g_flip_mode_h=478, g_px_off, g_py_off;
static int g_img_w_px=640, g_img_h_px=480, g_upl_count;
static int dirty, discarded, drawn;

static void invalidate_saved_rect(int x,int y,int w,int h)
{
    assert(x>=0 && y>=0 && x+w<=1024 && y+h<=512);
    discarded++;
}
static void invalidate_texture_pages(int x,int y,int w,int h)
{
    assert(x>=0 && y>=0 && x+w<=1024 && y+h<=512);
    dirty++;
}
void xbox_dx8_vram_blit_band(const unsigned short *v, int x, int y, int w, int h,
                             int band, int left, int top, int width, int height)
{
    assert(v == memory && x == 0 && y == 253 && w == 320 && h == 214);
    assert(band == 1 && left == 0 && top == 0 && width == 640 && height == 480);
    ++drawn;
}
#include "routing_under_test.h"

static void check_pages(void)
{
    uint32_t regs[8] = {0};
    regs[3] = 24 | (280<<10);
    regs[4] = 311 | (415<<10);
    assert(area_page_y(regs) == -1);
    page_y[0] = 0; page_y[1] = 240;
    assert(area_page_y(regs) == 240);
    regs[3] -= 240<<10;
    regs[4] -= 240<<10;
    assert(area_page_y(regs) == 0);
    regs[4] += 240<<10;
    assert(area_page_y(regs) == -1);
    regs[3] += 240<<10;
    page_y[1] = 230;
    assert(area_page_y(regs) == -1);
    page_y[1] = 240;
    gpu.screen.w = 640;
    assert(area_page_y(regs) == -1);
    gpu.screen.w = 320;
    gpu.status = PSX_GPU_STATUS_RGB24;
    assert(area_page_y(regs) == -1);

    /* Full clip opposite the live scanout before the first new-mode flip. */
    g_disp_h = 480;
    regs[3] = 0; regs[4] = 319 | (239<<10);
    assert(transition_page_y(regs) == -1); /* 24-bit */
    gpu.status = 0;
    assert(transition_page_y(regs) == 0);
    regs[4]--;
    assert(transition_page_y(regs) == -1); /* partial clip */
    regs[4]++;
    gpu.screen.src_y = 230;
    assert(transition_page_y(regs) == -1); /* overlaps */
    gpu.screen.src_y = 0;
    regs[3] = 256<<10; regs[4] = 319 | (495<<10);
    assert(transition_page_y(regs) == 256);
    g_disp_h = 240;
    assert(transition_page_y(regs) == -1); /* ordinary frame */
    gpu.screen.src_y = 240;
}
static void check_uploads(void)
{
    gpu.status = PSX_GPU_STATUS_BLANKING;
    assert(defer_upload(0,0,64,48));
    assert(defer_upload(0,48,16,1));
    assert(defer_upload(0,240,320,240));
    gpu.status = 0;
    present_uploads(0,240,320,240);
    assert(!pending_count && drawn==1 && g_upl_count==1);
    assert(!defer_upload(0,0,64,48));
    gpu.status = PSX_GPU_STATUS_BLANKING;
    assert(defer_upload(0,240,320,240));
    gpu.status = PSX_GPU_STATUS_RGB24;
    present_uploads(0,240,320,240);
    assert(!pending_count && drawn==1);
}
static void check_hidden_page_switch(void)
{
    int before = drawn;
    g_flip_mode_w = 320;
    g_flip_mode_h = 240;
    gpu.status = PSX_GPU_STATUS_BLANKING;

    /* Same mode, new page. Only the image on the new page should reach
     * the blitter, cropped and mapped as checked in the stub above. */
    assert(defer_upload(0,96,16,1));
    assert(defer_upload(0,0,64,96));
    assert(defer_upload(0,240,320,240));
    assert(pending_count == 3 && drawn == before);
    gpu.status = 0;
    present_uploads(0,240,320,240);
    assert(!pending_count && drawn == before + 1);
    assert(!defer_upload(0,0,64,96));

    gpu.status = PSX_GPU_STATUS_BLANKING;
    g_disp_y = 240;
    assert(!defer_upload(0,240,64,96));  /* unchanged scanout */
    gpu.screen.src_x = 320;
    assert(defer_upload(0,240,64,96));   /* horizontal page switch */
    present_uploads(320,240,320,240);
    assert(!pending_count && drawn == before + 1);
    gpu.status |= PSX_GPU_STATUS_RGB24;
    assert(!defer_upload(0,240,64,96));
    gpu.screen.src_x = 0;
    gpu.status = 0;
    g_disp_y = 0;
}

static void check_movie(void)
{
    unsigned short g_fmv24[320];
    unsigned char *v = (unsigned char *)memory;
    memset(memory,0xff,sizeof memory);
    video_fill(0,0,512,256,0x02000000);
    assert(!memory[0] && !memory[511] && memory[512]==65535);
    assert(!memory[255*1024+511] && memory[256*1024]==65535);
    video_fill(1023,511,24,2,0x020000ff);
    assert(memory[511*1024+1008]==31 && memory[15]==31 && !memory[16]);
    assert(dirty==2 && discarded==2);
    memset(memory,0,sizeof memory);
    v[319*3+1] = 255;
    fmv24_unpack(memory,0,0,320,1,g_fmv24,640);
    assert(g_fmv24[0]==0x8000 && g_fmv24[319]==0x83e0);
    v[2046]=255; v[2047]=0; v[0]=255; v[1]=0; v[2]=255; v[3]=0;
    fmv24_unpack(memory,1023,0,2,1,g_fmv24,640);
    assert(g_fmv24[0]==0xfc1f && g_fmv24[1]==0x83e0);
}
static void check_height(void)
{
    /* Keep interlaced field jitter and alternating loader sizes stable. */
    assert(mode_height(478,0)==478);
    assert(mode_height(472,0)==478);
    assert(!inset_window(432,24,480));
    assert(mode_height(240,0)==240);
    assert(mode_height(256,0)==240);
    assert(!inset_window(240,0,240));
    assert(!inset_window(238,1,240));
    assert(!inset_window(216,0,240));
    assert(!inset_window(216,12,256));
    assert(overscan_crop(240,0)==13);
    /* An intentional active window can fit inside the jitter tolerance. */
    assert(inset_window(216,12,240));
    assert(mode_height(216,1)==216);
    assert(overscan_crop(216,1)==0);
    assert(mode_height(216,1)==216);
    assert(mode_height(240,0)==240);
    assert(mode_height(224,0)==240);
    assert(inset_window(224,8,240));
    assert(mode_height(224,1)==224);
    assert(inset_window(240,8,256));
    assert(mode_height(240,1)==240);
    assert(mode_height(256,0)==256);
    puts("Active line changes, overscan and display jitter passed");
}

int main(void)
{
    check_pages();
    check_uploads();
    check_height();
    check_hidden_page_switch();
    g_disp_w = 640; g_disp_h = 480;
    assert(covers_scanout(0,0,640,511));
    assert(covers_scanout(15,0,637,480));
    assert(!covers_scanout(0,0,640,512));
    assert(!covers_scanout(0,0,640,479));
    assert(!covers_scanout(16,0,640,511));
    assert(!covers_scanout(0,0,624,511));
    check_movie();
    {
        /* Test padded locks, RGB triples split at byte 2047, and row
         * wrap from 511 to 0. Check the entire padding after each row. */
        unsigned char *src=(unsigned char *)memory;
        static unsigned short dst[512][1056];
        unsigned i,r,x,j;
        const unsigned widths[]={1,2,256,320,368,512,640,682,1024};
        for (i=0; i<sizeof memory; ++i) src[i]=(unsigned char)(i*37u+(i>>11)*11u);
        for (i=0; i<sizeof(widths)/sizeof(*widths); ++i) {
            unsigned sx=(1023-i*113)&1023, sy=(511-i)&511;
            memset(dst,0x55,sizeof(dst));
            fmv24_unpack(memory,sx,sy,widths[i],512,dst,sizeof(dst[0]));
            for (r=0; r<512; ++r) {
                unsigned char *line=src+((sy+r)&511)*2048;
                for (x=0; x<widths[i]; ++x) {
                    unsigned color=0x8000;
                    for (j=0; j<3; ++j)
                        color|=(line[(2*sx+3*x+j)&2047]>>3) << (10-5*j);
                    assert(dst[r][x]==color);
                }
                for (; x<1056; ++x) assert(dst[r][x]==0x5555);
            }
        }
        dst[0][0]=0x5555;
        fmv24_unpack(memory,0,0,320,1,dst,638);
        assert(dst[0][0]==0x5555);
    }
    puts("Display pages, hidden uploads, video clears and packed RGB passed");
    return 0;
}
