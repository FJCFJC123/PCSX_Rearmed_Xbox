/* Exercise the real GP0(C0) readback with two display pages and padded rows. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define PSX_GPU_STATUS_RGB24 1
#define PSX_GPU_STATUS_BLANKING 2
static unsigned short vram[512][1024];
static struct { unsigned short *vram; unsigned status, ex_regs[8]; struct { int w,h,src_x,src_y; } screen; } gpu = { &vram[0][0], 0, {0}, {4,4} };
static unsigned int color[6][12];
static int g_flip_scr_w = 4, g_flip_scr_h = 2, g_flip_crop = 1;
static int g_flip_mode_w = 4, g_flip_mode_h = 4;
static int g_disp_x = 16, g_disp_y, g_disp_w = 4, g_disp_h = 4;
static int g_img_w_px = 8, g_img_h_px = 4, g_px_off = 1, g_py_off = 1;
static int g_ox = 16, g_oy = 1;
#define XP_BEGIN(x) ((void)0)
#define XP_END(x) ((void)0)
static int transfer, copies, uploads, blits, gpu_fail, source_fail;
static int attempts, releases, dirty, discarded, fail, bad_pitch;
static const unsigned int *xbox_dx8_snapshot_band(int band, int *w, int *h, int *pitch)
{
    assert(band == (g_disp_y >= 128) || (transfer && copies && band == 0));
    if (source_fail && band == 1) return NULL;
    ++attempts;
    *w = 10;
    *h = 6;
    *pitch = bad_pitch ? 20 : sizeof color[0];
    return fail ? NULL : &color[0][0];
}
static void xbox_dx8_bb_snapshot_end(void) { ++releases; }
static void invalidate_saved_rect(int x, int y, int w, int h)
{
    if (g_disp_w == 376) assert(x == 3 && y == 414 && w == 381 && h == 1);
    else if (transfer) assert(x == 16 && y == 0 && w == (transfer == 2 ? 4 : 8) && h == 4);
    else assert(x == g_ox && y == g_oy && w == 4 && h == 2);
    ++discarded;
}
static void invalidate_texture_pages(int x, int y, int w, int h)
{
    if (g_disp_w == 376) assert(x == 3 && y == 414 && w == 381 && h == 1);
    else if (transfer) assert(x == 16 && y == 0 && w == (transfer == 2 ? 4 : 8) && h == 4);
    else assert(x == g_ox && y == g_oy && w == 4 && h == 2);
    ++dirty;
}
static int xbox_dx8_copy_band(int from, int to)
{
    assert(from == 1 && to == 0);
    ++copies;
    return !gpu_fail;
}
void xbox_dx8_rt_upload(int x, int y, int w, int h, const unsigned short *pixels)
{
    assert(x == 16 && y == 0 && w == (transfer == 2 ? 4 : 8) && h == 4 && pixels == &vram[0][16]);
    assert(vram[1][16] == (transfer == 2 ? 0x7123 : 31));
    ++uploads;
}
void xbox_dx8_vram_blit_band(const unsigned short *pixels, int x, int y, int w, int h,
                             int band, int left, int top, int width, int height)
{
    assert(pixels == gpu.vram && x == 16 && y == 1 + band * 256 && w == 4 && h == 2);
    assert(left == 1 && top == 1 && width == 8 && height == 4);
    if (transfer == 3) {
        assert(band == blits);
        assert(pixels[y*1024+x] == (band ? 0x1234 : 0x4321));
    } else if (transfer == 2) {
        assert(band == (blits == 0));
        assert(pixels[y*1024+x] == 0x7123);
    } else assert(!band);
    ++blits;
}
#define DX8_STRIP_ROWS 8
static int row_calls;
static int xbox_dx8_move_row(int page,int sx,int dx,int y,int w,int h)
{
    assert(page == 1 && sx == 240 && dx == 251 && y == 731 && w == 1429 && h == 5);
    ++row_calls;
    return 1;
}
#include "readback_under_test.h"

static void check_page_transfer(void)
{
    transfer = 1;
    dirty = discarded = 0;
    /* A real source read still backs up a failed GPU copy. */
    gpu_fail = 1;
    assert(copy_display_page(16,256,16,0,8,4));
    assert(copies == 1 && blits == 1 && uploads == 1 && !xbox_page_retries);
    gpu_fail = 0;
    source_fail = 1;
    vram[1][16] = 0x1234;
    assert(copy_display_page(16,256,16,0,8,4));
    assert(copies == 2 && blits == 1 && uploads == 2 && vram[1][16] == 31);
    assert(xbox_page_retries == 1 && !xbox_page_misses);
    /* A successful GPU copy must never get painted over on a second failure. */
    vram[1][16] = 0x1234;
    fail = 1;
    assert(copy_display_page(16,256,16,0,8,4));
    assert(copies == 3 && blits == 1 && uploads == 2 && vram[1][16] == 0x1234);
    assert(dirty == 3 && discarded == 3 && xbox_page_retries == 2 && xbox_page_misses == 1);
    gpu_fail = 1;
    assert(!copy_display_page(16,256,16,0,8,4));
    assert(copies == 4 && xbox_page_retries == 3 && xbox_page_misses == 2);
    gpu_fail = source_fail = fail = 0;
    assert(!copy_display_page(16,256,16,0,2,4));
    g_flip_scr_w = 5;
    assert(!copy_display_page(16,256,16,0,8,4));
    g_flip_scr_w = 4;
    assert(copies == 4 && uploads == 2 && blits == 1 && dirty == 3);
    transfer = 0;
}

static void check_uploaded_page(void)
{
    int reads = attempts;
    transfer = 2;
    blits = uploads = dirty = discarded = copies = 0;
    /* The source has never been visible. The destination was observed.
     * gpulib has already copied the freshly uploaded words. */
    page_y[1] = -1;
    vram[1][16] = vram[257][16] = 0x7123;
    note_page_upload(16,256,4,1);
    note_page_upload(16,257,4,2);
    note_page_upload(16,259,4,1);
    assert(copy_display_page(16,256,16,0,4,4));
    assert(!page_upload.rows && attempts == reads && !copies && blits == 2);
    assert(uploads == 1 && dirty == 1 && discarded == 1);
    assert(vram[1][16] == 0x7123);
    /* A previous or partial upload must never stand in for the next copy. */
    assert(!copy_display_page(16,256,16,0,4,4));
    note_page_upload(16,256,4,2);
    note_page_upload(16,259,4,1);
    assert(!copy_display_page(16,256,16,0,4,4));
    note_page_upload(16,256,4,2);
    note_page_upload(17,258,4,2);
    assert(!page_upload.rows);
    note_page_upload(16,256,4,4);
    observe_page(16,0,4,4,1);
    assert(!page_upload.rows);
    gpu.status = PSX_GPU_STATUS_BLANKING;
    note_page_upload(16,256,4,4);
    assert(!page_upload.rows);
    gpu.status = 0;
    gpu.ex_regs[6] = 2;
    note_page_upload(16,256,4,4);
    assert(!page_upload.rows);
    gpu.ex_regs[6] = 0;
    transfer = 0;
}

static void check_paired_uploads(void)
{
    transfer=3; blits=0;
    gpu.screen.src_x=16; gpu.screen.src_y=g_disp_y=256;
    page_upload.rows=0;
    vram[1][16]=0x4321; vram[257][16]=0x1234;
    note_page_upload(16,0,4,4);
    assert(!upload_pair(-1,16,0,4,4));
    note_page_upload(16,256,4,4);
    assert(upload_pair(0,16,256,4,4));
    blit_uploaded_page(16,0); blit_uploaded_page(16,256);
    assert(blits==2);
    assert(!upload_pair(256,16,256,4,4));
    assert(!upload_pair(255,16,256,4,4));
    assert(!upload_pair(0,16,256,4,3));
    assert(!upload_pair(0,15,256,4,4));
    gpu.screen.src_y=0;
    assert(!upload_pair(0,16,256,4,4));
    gpu.screen.src_y=256;
    note_page_upload(16,0,4,4);
    assert(upload_pair(256,16,0,4,4));
    assert(!upload_pair(240,16,0,4,4));
    gpu.ex_regs[6]=1;
    note_page_upload(16,256,4,4);
    assert(!upload_pair(0,16,256,4,4));
    gpu.ex_regs[6]=0;
    gpu.status=PSX_GPU_STATUS_BLANKING;
    note_page_upload(16,0,4,4);
    assert(!upload_pair(256,16,0,4,4));
    gpu.status=PSX_GPU_STATUS_RGB24;
    note_page_upload(16,0,4,4);
    assert(!upload_pair(256,16,0,4,4));
    gpu.status=0; transfer=blits=g_disp_y=0;
    puts("Paired uploads keep both source images and reject interrupted transfers");
}

int main(void)
{
    int page;
    check_paired_uploads();
    color[2][2] = 0xffff0000;
    color[2][4] = 0x0000ff00;
    color[2][6] = 0x000000ff;
    color[2][8] = 0x00ffffff;
    color[4][2] = 0x00080808;
    for (page = 0; page <= 256; page += 256) {
        memset(vram, 0xa5, sizeof vram);
        g_disp_y = page;
        g_oy = page + 1;
        renderer_read_display(16, page, 8, 4);
        assert(vram[page+1][16] == 31 && vram[page+1][17] == 992);
        assert(vram[page+1][18] == 31744 && vram[page+1][19] == 32767);
        assert(vram[page+2][16] == 1057 && vram[page+2][19] == 0);
        assert(vram[page+1][15] == 0xa5a5 && vram[page+2][20] == 0xa5a5);
        assert(vram[page][16] == 0xa5a5 && vram[page+3][16] == 0xa5a5);
    }
    assert(attempts == 2 && releases == 2 && dirty == 2 && discarded == 2);
    renderer_read_display(16, 0, 4, 4);
    renderer_read_display(16, 256, 3, 4);
    renderer_read_display(16, 256, 4, 3);
    renderer_read_display(16, 256, 1024, 4);
    renderer_read_display(16, 256, 4, 257);
    gpu.status = PSX_GPU_STATUS_RGB24;
    renderer_read_display(16, 256, 4, 4);
    gpu.status = 0;
    assert(attempts == 2);
    vram[257][16] = 0x1234;
    fail = 1;
    renderer_read_display(16, 256, 4, 4);
    fail = 0;
    bad_pitch = 1;
    renderer_read_display(16, 256, 4, 4);
    bad_pitch = 0;
    g_px_off = 3;
    renderer_read_display(16, 256, 4, 4);
    assert(attempts == 5 && releases == 4 && dirty == 2 && discarded == 2);
    assert(vram[257][16] == 0x1234);
    g_px_off = 1;
    observe_page(16,256,4,4,0);
    assert(!display_pair(16,256,16,0,8,4,0));
    observe_page(16,0,4,4,0);
    assert(display_pair(16,256,16,0,8,4,0));
    assert(display_pair(16,0,16,256,4,4,0));
    assert(!display_pair(16,256,16,256,8,4,0));
    assert(!display_pair(16,256,16,0,3,4,0));
    assert(!display_pair(16,256,16,0,17,4,0));
    assert(!display_pair(16,256,16,0,8,3,0));
    assert(!display_pair(16,256,16,10,8,4,0));
    assert(!display_pair(16,256,20,0,8,4,0));
    gpu.ex_regs[6] = 1;
    assert(!display_pair(16,256,16,0,8,4,0));
    gpu.ex_regs[6] = 0;
    assert(capture_page(256,0));
    assert(vram[1][16] == 31 && vram[257][16] == 0x1234);
    assert(vram[0][16] == 0xa5a5 && vram[1][20] == 0xa5a5);
    check_page_transfer();
    check_uploaded_page();
    observe_page(16,0,4,4,1);
    g_disp_x = 0; g_disp_w = gpu.screen.w = g_flip_scr_w = 376;
    g_disp_h = gpu.screen.h = 240; g_flip_scr_h = 214; g_flip_crop = 13;
    g_img_w_px = 1440; g_img_h_px = 1080; g_px_off = 240; g_py_off = 0;
    observe_page(0,0,376,240,0);
    observe_page(0,256,376,240,0);
    assert(!display_row(0,414,0,254,384,1));
    assert(display_row(0,254,3,414,381,1));
    assert(!display_row(0,254,3,414,381,1));
    assert(!display_row(0,414,0,254,384,1));
    assert(!display_row(0,254,3,415,381,1));
    assert(!display_row(0,414,0,254,384,1));
    gpu.ex_regs[6] = 2;
    assert(!display_row(0,254,3,414,381,1));
    assert(row_calls == 1);
    assert(!display_pair(16,256,16,0,8,4,0));
    puts("Complete, partial and interrupted striped uploads passed");
    puts("Opposite display page copies and rejection cases passed");
    puts("Display readback, crop, pitch, padding and fallback passed");
    return 0;
}
