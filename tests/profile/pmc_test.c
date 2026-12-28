/* Real recorder with simulated Pentium III event counters. */
#include <assert.h>
#define PSX_PROFILE
#define XP_JIT_TRACE
#define XP_COMBINED
#define XP_GENERAL
#define XP_PROBE
#define XP_PMC
#define XP_HOST_TEST
#define XP_BUILD pcsx_
#include "../../xbox/xbox_profile.c"

static void tick(unsigned us, unsigned a, unsigned b)
{
    sim_us += us;
    sim_pmc[0] += a;
    sim_pmc[1] += b;
}

/* One vblank with work in all three groups. The Lightrec counts vary so a
 * row cannot pass by repeating its neighbour. */
static void vblank(unsigned i, int last)
{
    tick(100, 7, 9);
    XP_BEGIN(lightrec);
    XP_INC(lr_calls);
    tick(9000, 1000 + i, 50 + i);
    XP_BEGIN(gp0);
    tick(3000, 300, 30);
    XP_END(gp0);
    tick(1000, 100, 10);
    XP_END(lightrec);
    XP_BEGIN(replay);
    tick(1500, 40, 4);
    XP_END(replay);
    XP_BEGIN(spu);
    tick(400, 5, 6);
    XP_END(spu);
    XP_INC(flips);
    xp_button(last);
    xp_boundary();
    xp_button(0);
}

int main(void)
{
    unsigned i;
    xp_init("COUNTERS",0,0,0,0,1,1,0,1,64);
    destination = "pmc.csv";
    xp_fb_width = xp_bb_width = 1280; xp_fb_height = xp_bb_height = 720;
    xp_boot_video = xp_mode_attempt = 1; xp_video_flags = 3;
    xp_pgxp_requested = 1; xp_pgxp_bytes = 1572864;
    sim_us = 100000;
    xp_button(1); xp_boundary(); xp_button(0);
    assert(xp_recording && pmc_state == 1 && sim_selects == 1);
    assert(sim_sel[0] == 0xC0 && sim_sel[1] == 0xC2);

    /* Fourteen vblanks cover all twelve pairs and the return to the first. */
    for (i = 0; i < 14; ++i) {
        vblank(i, i == 13);
        if (i < 13) {
            assert(xp_recording && sim_selects == i + 2);
            assert(sim_sel[0] == pmc_events[(i + 1) % PMC_SETS][0]);
            assert(sim_sel[1] == pmc_events[(i + 1) % PMC_SETS][1]);
        }
    }
    assert(!xp_recording && !xp_error && xp_done == 14);
    assert(sim_selects == 14 && sim_stops == 1);
    for (i = 0; i < 14; ++i) {
        const struct xp_counts *e = &frames[i].events;
        assert(e->pmc_set == i % PMC_SETS + 1);
        /* The simulated counters start just below 2^32 and wrap in Lightrec. */
        assert(e->pmc0_lr == 1100 + i && e->pmc1_lr == 60 + i);
        assert(e->pmc0_gpu == 340 && e->pmc1_gpu == 34);
        assert(e->pmc0_rest == 12 && e->pmc1_rest == 15);
        assert(frames[i].time[XP_lightrec] == 10000 && frames[i].time[XP_gp0] == 3000);
    }

    /* A processor or emulator without usable counters still records. */
    sim_us += 3000000;
    xp_boundary();
    pmc_state = 0;
    sim_pmc_ok = 0;
    destination = "pmc_off.csv";
    xp_button(1); xp_boundary(); xp_button(0);
    assert(xp_recording && pmc_state == -1);
    vblank(0, 0);
    vblank(1, 1);
    assert(!xp_recording && !xp_error && xp_done == 2);
    assert(sim_selects == 14 && sim_stops == 1);
    for (i = 0; i < 2; ++i) {
        const struct xp_counts *e = &frames[i].events;
        assert(!e->pmc_set && !e->pmc0_lr && !e->pmc1_lr && !e->pmc0_gpu &&
               !e->pmc1_gpu && !e->pmc0_rest && !e->pmc1_rest);
    }
    printf("Event counters rotated %u pairs across 14 vblanks\n", PMC_SETS);
    return 0;
}
