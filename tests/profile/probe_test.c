/* Real recorder, simulated TSC and file output. */
#include <assert.h>
#define PSX_PROFILE
#define XP_JIT_TRACE
#define XP_COMBINED
#define XP_GENERAL
#define XP_PROBE
#define XP_HOST_TEST
#define XP_BUILD pcsx_
#include "../../xbox/xbox_profile.c"

int main(void)
{
    unsigned i;
    xp_ticks a;
    xp_init("DEVICE",0,0,0,0,1,1,0,1,64);
    destination="device.csv";
    xp_fb_width=xp_bb_width=1280; xp_fb_height=xp_bb_height=720;
    xp_boot_video=xp_mode_attempt=1; xp_video_flags=3;
    xp_pgxp_requested=1; xp_pgxp_bytes=1572864;
    xp_note_memory(1); /* outside recording */
    sim_us=100000;
    xp_boundary();
    for (i=1; i<=179; ++i) {
        sim_us+=20000;
        if (!(i&1)) ++xp_quiet_flips;
        xp_button(i==179);
        xp_boundary();
    }
    assert(xp_recording && before_us==2380000 && before_n==119 && before_flips==59);
    xp_button(0);
    xp_note_memory(3010); xp_note_memory(912);
    XP_BEGIN(lightrec);
    XP_INC(lr_calls);
    for (i=0; i<6000; ++i) {
        if (++xp_events.gte_calls >= xp_next_gte) {
            a=xp_probe_start(); sim_us+=2; xp_probe_end(XP_GTE,a);
        } else sim_us+=2;
        if (++xp_events.hw_reads >= xp_sample_at)
            xp_sample_read(0x4000,0x5008,0x8ca20000,0x1f801110,8u << (i%3),77,i,100000);
        if (++xp_events.fast_reads >= xp_next_hw) {
            a=xp_probe_start(); ++sim_us; xp_probe_end(XP_HW,a);
        } else ++sim_us;
    }
    XP_BEGIN(gp0);
    a=xp_probe_start(); sim_us+=200; xp_probe_end(XP_DRAW,a);
    a=xp_probe_start(); sim_us+=500; xp_probe_end(XP_DRAW,a);
    XP_ADD(vertex_bytes,216); XP_ADD(upload_bytes,65536);
    XP_END(gp0);
    XP_END(lightrec);
    XP_INC(flips); XP_ADD(band_pixels,1280*720);
    xp_boundary();
    assert(frames[0].time[XP_lightrec]==18000 && frames[0].time[XP_gp0]==700);
    assert(frames[0].events.draw_us==700 && frames[0].events.draw_peak_us==500);
    assert(!xp_events.draw_us && !xp_events.gte_calls);
    a=xp_probe_start(); sim_us+=19; xp_probe_end(XP_READBACK,a);
    a=xp_probe_start(); sim_us+=88; xp_probe_end(XP_DRAW,a);
    XP_INC(open_checks); XP_INC(open_pending); XP_INC(end_checks); XP_INC(flips);
    xp_note_memory(2412);
    assert(free_min_kib==912 && free_samples==3);
    xp_button(1); xp_boundary(); xp_button(0);
    assert(!xp_recording && !xp_error && xp_done==2);
    sim_us+=3000000; /* Simulated file write. */
    xp_boundary();
    sim_us+=10000; xp_button(1); xp_boundary(); xp_button(0);
    assert(xp_recording && before_us==10000 && before_n==1 && !before_flips);
    assert(!free_samples && !free_min_kib && !xp_band_failures);
    destination="device_jit.csv";
    for (i=0; i<JIT_CAPACITY+1; ++i) {
        xp_jit_input(8,0x3030,0,0);
        XP_BEGIN(compile); sim_us+=200;
        xp_compile_done(0x4000,128,0,0);
    }
    xp_boundary();
    assert(frames[0].events.jit_omitted==1);
    xp_finish();
    assert(!xp_error);
    printf("Device recorder arrays %u bytes, JIT capacity %u\n", (unsigned)
        (sizeof(frames)+sizeof(attempts)+sizeof(tags)+sizeof(reads)+sizeof(scratch)+sizeof(scratch_widths)),JIT_CAPACITY);
    return 0;
}
