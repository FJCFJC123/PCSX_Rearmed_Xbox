/*
 * xbox_gui_settings.h - settings chosen in the front-end GUI, applied to the
 * core at boot. The GUI (xbox_gui.cpp) fills g_gui_settings when the user
 * launches; the boot path (pcsx_bios_render.c) and audio wire (xbox_spu_wire.c)
 * read it. Defaults match the previously-hardcoded config, so a boot with the
 * GUI untouched behaves exactly as before.
 */
#ifndef XBOX_GUI_SETTINGS_H
#define XBOX_GUI_SETTINGS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	int valid;        /* 1 once the GUI has committed a launch */
	/* system */
	int cpu_interp;   /* 0 = dynarec, 1 = interpreter */
	int use_hle;      /* 0 = real BIOS, 1 = HLE */
	int region;       /* 0 = NTSC-U, 1 = NTSC-J, 2 = PAL */
	int fast_boot;    /* 0 = play BIOS intro, 1 = skip */
	/* audio */
	int volume;       /* 0..100 (-> spu_config.iVolume 0..1024) */
	int reverb;       /* 0/1 */
	int interp;       /* 0..3 = none/simple/gaussian/cubic */
	int xa_pitch;     /* 0/1 */
	int xa_audio;     /* 0/1 (-> Config.Xa, inverted) */
	int cd_audio;     /* 0/1 (-> Config.Cdda, inverted) */
	int hw_spu;       /* 0/1 hardware-SPU prototype (-> xbox_hwspu_enabled) */
	/* xbox */
	int master_clock; /* 0 = wall-clock, 1 = audio-driven (-> xbox_frametime_set_enabled) */
	int diag_overlay; /* Video > Debug Overlay. Serialized as diag. */
	int chd_live;     /* 0 = preload (extract to X/Y/Z), 1 = live decode via cdriso */
	int gui_sfx;      /* 0/1 menu sound effects + ambient loop */
	/* video */
	int aspect;       /* display aspect: 0 = 4:3 (pillarbox), 1 = Stretch (anamorphic),
	                   * 2 = 16:9 (true widescreen: GTE FOV scale + 16:9 image area).
	                   * Applied at boot; no soft reset needed. */
	int pgxp;         /* PGXP anti-wobble: 0 off, 1 geometry, 2 memory, 3 full/cpu */
	int video_mode;   /* output resolution: 0 = SD 480, 1 = 720p, 2 = 1080i.
	                   * Applied at boot (device create) from the saved value; a change
	                   * in the GUI takes effect via a soft reset. Forced to 0 on 64MB. */
	int cpu_speed;    /* Launch only, dynarec. 0 normal, 1/2/3 overclock, 4 PCSX 57%. */
	int ftp_enabled;  /* menu only, off by default */
	int scanlines;    /* Video > Scanlines: 0/1, drawn on the outgoing frame */
	int show_fps;     /* Video > Show FPS: 0/1 small top-right counter */
	int multitap;     /* System > Multitap: 0 off, 1 in PS1 port 1, 2 in PS1 port 2 */
} xbox_gui_settings_t;

extern xbox_gui_settings_t g_gui_settings;

/* The menu setting owns debug input, recording and display together.
 * Cycling a panel in-game does not change the saved setting. */
static __inline int xbox_debug_overlay_enabled(void)
{
	return g_gui_settings.diag_overlay == 1;
}

#ifdef __cplusplus
}
#endif

#endif /* XBOX_GUI_SETTINGS_H */
