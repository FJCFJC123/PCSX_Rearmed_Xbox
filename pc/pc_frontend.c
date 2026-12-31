/*
 * pc_frontend.c - Windows (Win32/GDI) frontend for the PS1 core.
 *
 * Same emulation core as the Xbox build (libpcsxcore + lightrec + lightning +
 * cdrom + xbox_spu + gpulib + gpu_unai); only the *present* differs. The Xbox
 * build draws gpu_unai's VRAM with DX8; here we StretchDIBits it into a plain
 * Win32 window. The point of this build is DEBUGGING: real CRT (printf/fopen/
 * snprintf all work), a real debugger, fast iteration -- so we can diagnose the
 * BIOS/CD/SPU logic on the PC, then carry the verified core back to the NV2A.
 *
 * Provides the gpulib vout_* interface + GPUopen/GPUclose (like the Xbox vout)
 * and a main() that boots the real BIOS. Reuses xbox_gpu_wire()/cdra_init().
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "psxcommon.h"
#include "r3000a.h"
#include "plugins/gpulib/gpu.h"   /* struct psx_gpu gpu; PSX_GPU_STATUS_* */
#include "xbox_gui_settings.h"
#include "xbox_pgxp.h"            /* pgxp_set_mode (PS1_PGXP env var for testing) */

extern void xbox_gpu_wire(void);
extern int  cdra_init(void);
extern void xbox_spu_wire(void);

#ifdef PC_DX8
/* DX8/D3D9 hardware-renderer build: the device is created in pc_gpu_d3d9.cpp and
 * the glue (xbox_gpu_dx8_glue.c) provides vout_* and GPUopen, so this file's
 * software present path (g_fb/blit/vout_*) is compiled out below. */
extern int  xbox_dx8_pc_create_device(void *hwnd, int w, int h);
extern void xbox_dx8_overlay(int on);
#endif

/* The front-end GUI (and its g_gui_settings definition) is Xbox-only; this PC
 * harness defines the object itself with debug-friendly defaults. Field order
 * matches xbox_gui_settings.h: full volume, live CD decode (no X/Y/Z on PC). */
xbox_gui_settings_t g_gui_settings = {
	1,            /* valid */
	0, 0, 0, 0,   /* cpu_interp, use_hle, region, fast_boot */
	100, 0, 0, 0, /* volume, reverb, interp, xa_pitch */
	0, 0,         /* xa_audio, cd_audio */
	0, 0, 1, 0    /* master_clock, diag_overlay, chd_live, gui_sfx */
};

#define WIN_W 640
#define WIN_H 480

static HWND g_hwnd;
static volatile int g_quit;
int g_gp0log = 0;   /* >0 = dump that many GP0 commands to stdout (F12 in vout_update) */
#ifndef PC_DX8
static unsigned int g_fb[1024 * 512];   /* 32-bit ARGB scratch framebuffer */
static int g_fb_w = 320, g_fb_h = 240;
#endif

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_CLOSE:
	case WM_DESTROY:
		g_quit = 1;
		PostQuitMessage(0);
		return 0;
	case WM_KEYDOWN:
		if (wp == VK_ESCAPE) { g_quit = 1; PostQuitMessage(0); }
		return 0;
	}
	return DefWindowProc(h, m, wp, lp);
}

static void pump_messages(void)
{
	MSG msg;
	while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
	if (g_quit)
		psxRegs.stop = 1;   /* break out of psxCpu->Execute */
}

#ifndef PC_DX8   /* software present path; DX8 build uses the glue's vout_* + GPUopen */
static void blit_to_window(void)
{
	HDC dc = GetDC(g_hwnd);
	BITMAPINFO bmi;
	memset(&bmi, 0, sizeof(bmi));
	bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
	bmi.bmiHeader.biWidth = g_fb_w;
	bmi.bmiHeader.biHeight = -g_fb_h;        /* top-down */
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	StretchDIBits(dc, 0, 0, WIN_W, WIN_H, 0, 0, g_fb_w, g_fb_h,
	              g_fb, &bmi, DIB_RGB_COLORS, SRCCOPY);
	ReleaseDC(g_hwnd, dc);
}

/* ------------------------------- vout API ------------------------------- */

int vout_init(void)   { return 0; }
int vout_finish(void) { return 0; }
void vout_set_config(const struct rearmed_cbs *config) { (void)config; }

int vout_update(struct psx_gpu *gpu, int src_x, int src_y)
{
	const unsigned char *vram;
	int x, y, w, h, row, i, byte_offset;

	pump_messages();
	/* F12 -> dump exactly ONE frame of GP0 commands (frame-aligned via this per-flip hook,
	 * so the menu, drawn last, lands at the tail). 0=off, 1=armed, 2=capturing. */
	{ static int f12prev = 0; int f12 = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
	  if (f12 && !f12prev && g_gp0log == 0) { g_gp0log = 1; }
	  f12prev = f12; }
	if (g_gp0log == 2)      { g_gp0log = 0; printf("GP0 ==== FRAME END ====\n"); fflush(stdout); }
	else if (g_gp0log == 1) { g_gp0log = 2; printf("GP0 ==== FRAME START ====\n"); fflush(stdout); }
	/* DIAG: log the display-area (GP1 05h) pattern + call rate to understand the
	 * Xbox flicker. Print every call for ~the first/each distinct src. */
	{
		static int psx = -2, psy = -2, n = 0;
		if (src_x != psx || src_y != psy) {
			printf("vout #%d FLIP src=%d,%d  screen w=%d h=%d status=%08x\n",
			       n, src_x, src_y, gpu->screen.w, gpu->screen.h, gpu->status);
			psx = src_x; psy = src_y;
		}
		n++;
		if ((n & 0x3f) == 0) printf("vout #%d (src unchanged %d,%d)\n", n, src_x, src_y);
	}
	if (gpu->status & PSX_GPU_STATUS_RGB24)
		return 0;                        /* 24bpp FMV not handled yet */

	vram = (const unsigned char *)gpu->vram;
	x = gpu->screen.x; y = gpu->screen.y;
	w = gpu->screen.w; h = gpu->screen.h;
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; src_y -= y; y = 0; }
	if (w <= 0 || h <= 0) return 0;
	if (w > 1024) w = 1024;
	if (h > 512)  h = 512;
	g_fb_w = w; g_fb_h = h;

	byte_offset = (src_y * 1024 + src_x) * 2;
	for (row = 0; row < h; row++) {
		const unsigned short *s = (const unsigned short *)(vram + byte_offset + row * 1024 * 2);
		unsigned int *d = g_fb + row * w;
		for (i = 0; i < w; i++) {
			unsigned short p = s[i];
			unsigned int r5 =  p        & 0x1f;
			unsigned int g5 = (p >>  5) & 0x1f;
			unsigned int b5 = (p >> 10) & 0x1f;
			d[i] = (((r5 << 3) | (r5 >> 2)) << 16)   /* 0x00RRGGBB for BI_RGB */
			     | (((g5 << 3) | (g5 >> 2)) <<  8)
			     |  ((b5 << 3) | (b5 >> 2));
		}
	}
	blit_to_window();
	return 1;
}

void vout_blank(struct psx_gpu *gpu)
{
	(void)gpu;
	pump_messages();
}

long GPUopen(unsigned long *disp, char *cap, char *cfg)
{
	(void)disp; (void)cap; (void)cfg;
	gpu.frameskip.active = 0;
	gpu.frameskip.frame_ready = 1;
	return 0;
}
long GPUclose(void) { return 0; }
#endif /* !PC_DX8 */

/* per-frame frontend hook (EmuUpdate in pcsx_stubs.c is a no-op; keep the
 * window responsive even when the display isn't being redrawn) */

/* --------------------------------- main --------------------------------- */

/* DEBUG: game-code pc ring (filled by execI_ in psxinterpreter.c) */
unsigned int g_pcring[2048];
volatile unsigned int g_pcring_pos;
volatile int g_pcring_on = 1;

/* DEBUG: BIOS syscall trace (A=0xa0,B=0xb0,C=0xc0). Dedups consecutive identical
 * calls so the post-hang spin shows as one line. Gated by PS1_BIOSTRACE. */
volatile int g_biostrace;
volatile unsigned int g_hit[16];   /* libcd address hit counters (TD investigation) */
void ps1_biostrace(unsigned int vec, unsigned int fn, unsigned int a0,
                   unsigned int a1, unsigned int a2, unsigned int ra)
{
	static unsigned int lv, lf, la0, la1, la2, rep;
	char c = vec == 0xa0 ? 'A' : vec == 0xb0 ? 'B' : 'C';
	/* skip the noisiest known-benign ones (putchar B(0x3d), std_out_putchar) */
	if (vec == 0xb0 && (fn == 0x3d || fn == 0x3c)) return;
	if (vec == lv && fn == lf && a0 == la0 && a1 == la1 && a2 == la2) { rep++; return; }
	if (rep) { printf("   (x%u)\n", rep + 1); rep = 0; }
	lv = vec; lf = fn; la0 = a0; la1 = a1; la2 = a2;
	printf("[bios] %c(%02x) a0=%08x a1=%08x a2=%08x  ra=%08x", c, fn, a0, a1, a2, ra);
	printf("\n");
	fflush(stdout);
}

/* DeliverEvent(class, spec) — logs CD (0xf0000003) deliveries prominently. */
void ps1_deliverevent(unsigned int cls, unsigned int spec, unsigned int ra)
{
	static unsigned int lc, ls, lr, rep;
	/* CD (BIOS f0000003 + game f000000b) and memory-card (f4000001) events only */
	if (cls != 0xf0000003 && cls != 0xf000000b && cls != 0xf4000001) return;
	if (cls == lc && spec == ls && ra == lr) { rep++; return; }
	if (rep) { printf("   (DeliverEvent x%u)\n", rep + 1); rep = 0; }
	lc = cls; ls = spec; lr = ra;
	printf("[DELIV] class=%08x spec=%08x ra=%08x%s\n", cls, spec, ra,
	       cls == 0xf4000001 ? "   <== CARD" : cls == 0xf000000b ? "   <== gameCD" : "   <== CD");
	fflush(stdout);
}

static void dump_pcring(void)
{
	unsigned int pos = g_pcring_pos;
	int i, shown = 0;
	unsigned int prev = 0xffffffff;
	printf("[pcring] last game-code pcs before stall (oldest->newest):\n");
	/* walk the last 400 slots, collapse runs of the same pc */
	for (i = 400; i >= 1; i--) {
		unsigned int p = g_pcring[(pos - i) & 2047];
		if (p == prev) continue;
		prev = p;
		printf(" %08x", p);
		if ((++shown & 7) == 0) printf("\n");
	}
	printf("\n");
	fflush(stdout);
}

/* Samples the guest PC periodically; a value that stops changing = a spin. */
static DWORD WINAPI watchdog_thread(LPVOID arg)
{
	unsigned int last = 0;
	int same = 0, tick = 0;
	(void)arg;
	for (;;) {
		unsigned int pc = psxRegs.pc;
		if (pc == 0x00003ea8) {           /* the bit-0x1000 freeze poll: lw $t6,0($s0) */
			static int d2 = 0;
			if (!d2 && psxRegs.ptrs.psxH && psxRegs.ptrs.psxM) {
				unsigned int *hw = (unsigned int *)psxRegs.ptrs.psxH;
				const unsigned int *m = (const unsigned int *)psxRegs.ptrs.psxM;
				extern unsigned int xbox_irq_seen;
				unsigned int insn = m[0x3ea8 >> 2];
				int rs = (insn >> 21) & 0x1f, rt = (insn >> 16) & 0x1f;
				int simm = (int)(short)(insn & 0xffff);
				unsigned int base = psxRegs.GPR.r[rs];
				unsigned int ea = base + simm;
				int i;
				d2 = 1;
				printf("[freeze] I_STAT=%04x I_MASK=%04x  irqs-seen=%04x\n",
				       hw[0x1070 >> 2] & 0xffff, hw[0x1074 >> 2] & 0xffff, xbox_irq_seen);
				printf("[freeze] insn@3ea8=%08x  lw r%d, %d(r%d)  base=%08x  EA=%08x\n",
				       insn, rt, simm, rs, base, ea);
				(void)ea; (void)base;
				/* EvCB table: 16 entries @0x8648, stride 0x2c (sign-extended addr).
				 * Dump class/status/spec/mode/handler; flag bit 0x1000 in word0. */
				printf("[freeze] CD/IO state struct @0x800b1740..0x800b17c0:\n");
				for (i = 0xb1740; i <= 0xb17c0; i += 16)
					printf("    %08x: %08x %08x %08x %08x\n", 0x80000000 + i,
					       m[i >> 2], m[(i + 4) >> 2], m[(i + 8) >> 2], m[(i + 12) >> 2]);
				printf("[freeze] key globals: [800b1798]=%08x  [800b17a8]=%08x\n",
				       m[0xb1798 >> 2], m[0xb17a8 >> 2]);
				printf("[freeze] disasm 0x824d0..0x82528 (1798 clear, a1==1 path):\n");
				for (i = 0x824d0; i <= 0x82528; i += 4)
					printf("    %08x: %08x\n", 0x80000000 + i, m[i >> 2]);
				printf("[freeze] disasm 0x82940..0x82978 (1798 clear):\n");
				for (i = 0x82940; i <= 0x82978; i += 4)
					printf("    %08x: %08x\n", 0x80000000 + i, m[i >> 2]);
				printf("[freeze] disasm callback 0x6fa30..0x6fa80:\n");
				for (i = 0x6fa30; i <= 0x6fa80; i += 4)
					printf("    %08x: %08x\n", 0x80000000 + i, m[i >> 2]);
				{ extern void xbox_dump_spu_env(void); xbox_dump_spu_env(); }
				fflush(stdout);
			}
		}
		if (pc == last) {
			if (++same == 2) {
				static int dumped = 0;
				printf("[watchdog] STUCK at pc=%08x (cycle=%u)\n", pc, psxRegs.cycle);
				if (!dumped && psxRegs.ptrs.psxM) {
					unsigned int base = (pc & 0x1fffff) & ~0x3;
					const unsigned int *m = (const unsigned int *)psxRegs.ptrs.psxM;
					int i;
					dumped = 1;
					for (i = -8; i <= 8; i++) {
						unsigned int a = base + i * 4;
						printf("  %08x: %08x%s\n", (pc & ~0x1fffff) + a,
						       m[a / 4], i == 0 ? "   <== pc" : "");
					}
				}
			}
		} else {
			same = 0;
			printf("[watchdog] pc=%08x\n", pc);
		}
		if (psxRegs.ptrs.psxM) {
			const unsigned int *mm = (const unsigned int *)psxRegs.ptrs.psxM;
			static int cd_dumped = 0;
			printf("[wd] pc=%08x  [800b1798]=%08x [800b17a8]=%08x [800b179c]=%08x\n",
			       pc, mm[0xb1798 >> 2], mm[0xb17a8 >> 2], mm[0xb179c >> 2]);
			/* the REAL TD CD hang: pending ptr == the &obj (0x800b174c) sentinel */
			/* (a) data-only CD-pending hang, or (b) full-cue TestEvent-loop stall (pc in 0x8003f0xx) */
			{
				unsigned int la = pc & 0x1fffff;
				int hang_a = (mm[0xb1798 >> 2] == 0x800b174c && mm[0xb179c >> 2] != 0);
				int hang_b = (la >= 0x3f0b0 && la <= 0x3f160);
				if (!cd_dumped && (hang_a || hang_b)) {
					FILE *f;
					cd_dumped = 1;
					printf("[CDHANG] %s detected: pc=%08x 1798=%08x 179c=%08x -- dumping pc ring + RAM\n",
					       hang_a ? "CDpend" : "TestEvtLoop", pc, mm[0xb1798 >> 2], mm[0xb179c >> 2]);
					dump_pcring();
					f = fopen("td_ram.bin", "wb");
					if (f) { fwrite(psxRegs.ptrs.psxM, 1, 0x200000, f); fclose(f);
					         printf("[CDHANG] wrote td_ram.bin (2MB)\n"); }
				}
			}
		}
		if (++tick >= 10) { extern void cdr_trace_dump(void); tick = 0; cdr_trace_dump();
			printf("[hit] poll822f4=%u gate827c0=%u gate827d8=%u dlv8000=%u dlv400=%u drain=%u isr6fa30=%u rfetch82428=%u\n",
			       g_hit[0],g_hit[1],g_hit[2],g_hit[3],g_hit[4],g_hit[5],g_hit[6],g_hit[7]); }
		last = pc;
		fflush(stdout);
		Sleep(300);
	}
}

static void create_window(void)
{
	WNDCLASS wc;
	RECT r;
	memset(&wc, 0, sizeof(wc));
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = GetModuleHandle(NULL);
	wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	wc.lpszClassName = "PS1EmuPC";
	RegisterClass(&wc);

	r.left = 0; r.top = 0; r.right = WIN_W; r.bottom = WIN_H;
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	g_hwnd = CreateWindow("PS1EmuPC", "PS1 Emu (PC debug build)",
	                      WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
	                      r.right - r.left, r.bottom - r.top,
	                      NULL, NULL, wc.hInstance, NULL);
	ShowWindow(g_hwnd, getenv("PS1_HIDE") ? SW_HIDE : SW_SHOW);   /* PS1_HIDE: unattended runs */
	UpdateWindow(g_hwnd);
	pump_messages();
}

unsigned int xbox_spu_desync;   /* satisfies dfsound spu.c diag ref on this build */
unsigned int xbox_spu_us_frame; /* SPU-mix profiler ref; no overlay on PC -> stubs */
void xbox_spu_prof_begin(void) {}
void xbox_spu_prof_end(void) {}
int  xbox_hwspu_enabled;        /* hardware SPU is Xbox-only -> stubs for the PC link */
unsigned int xbox_hwspu_sw_mask;
void xbox_hwspu_keyon(int ch) { (void)ch; }
void xbox_hwspu_frame(void) {}
void xbox_hwspu_ram_written(unsigned int a, unsigned int l) { (void)a; (void)l; }
#ifdef PC_DX8
/* DX8/D3D9 build: the glue's vout_update doesn't pump Win32 messages (the software
 * vout_update did), so pump here. EmuUpdate->xbox_frame_limit is called per-frame
 * from psxcounters on the main thread -> keeps the window responsive. Still unpaced. */
/* Unattended test runs (tools/pc_harness.py). pc_frame_tick counts emulated
 * frames; PS1_STOP_AT=<frame> ends the run there. PS1_SHOTS (pc_gpu_d3d9.cpp)
 * and PS1_KEYS (pc_input.c) are timed against the same counter. */
unsigned int pc_frame_tick;

/* ---- debugging aids for test runs (PC build only) ----
 * pc_dbg_callstack: print the guest pc, ra and every word on the guest stack
 * that looks like a return address. Use with PS1_INTERP=1 so pc is exact.
 * PS1_RAMDUMP="f,f,...": write the 2 MB of guest RAM to ram_<frame>.bin at
 * those frames. */
void pc_dbg_callstack(const char *tag)
{
	unsigned int sp = psxRegs.GPR.n.sp & 0x1ffffc, i, n = 0;
	const unsigned char *m = (const unsigned char *)psxRegs.ptrs.psxM;
	printf("[stack f%u] %s pc=%08x ra=%08x sp=%08x :", pc_frame_tick, tag, psxRegs.pc, psxRegs.GPR.n.ra, psxRegs.GPR.n.sp);
	for (i = 0; i < 0x400 && sp + i < 0x200000 && n < 16; i += 4) {
		unsigned int w = *(const unsigned int *)(m + sp + i);
		if (w >= 0x80010000u && w < 0x80200000u && !(w & 3)) { printf(" %08x", w); n++; }
	}
	printf("\n");
}
static void ram_dump_tick(void)
{
	static const char *next; static int init;
	if (!init) { init = 1; next = getenv("PS1_RAMDUMP"); }
	while (next && *next && (unsigned int)atoi(next) <= pc_frame_tick + 1) {
		if ((unsigned int)atoi(next) == pc_frame_tick + 1) {
			char name[64]; FILE *f;
			sprintf(name, "ram_%06u.bin", pc_frame_tick + 1);
			f = fopen(name, "wb");
			if (f) { fwrite(psxRegs.ptrs.psxM, 1, 0x200000, f); fclose(f); }
		}
		next = strchr(next, ',');
		if (next) next++;
	}
}
void xbox_frame_limit(void)
{
	static int stop = -1;
	pump_messages();
	ram_dump_tick();
	if (stop < 0) { const char *e = getenv("PS1_STOP_AT"); stop = e ? atoi(e) : 0; }
	/* PS1_SWAP="<frame>=<image>;<frame>=<image>": change the disc at those frames. */
	{
		extern int xbox_disc_change(const char *path);
		extern char CdromId[];
		static const char *next; static int init;
		if (!init) { init = 1; next = getenv("PS1_SWAP"); }
		if (next && pc_frame_tick + 1 >= (unsigned int)atoi(next)) {
			char path[1024]; const char *p = strchr(next, '='), *e; size_t n;
			if (p) {
				e = strchr(++p, ';'); n = e ? (size_t)(e - p) : strlen(p);
				if (n >= sizeof(path)) n = sizeof(path) - 1;
				memcpy(path, p, n); path[n] = 0;
				printf("disc change at frame %u, from disc id '%s' to %s\n", pc_frame_tick + 1, CdromId, path);
				if (xbox_disc_change(path) != 0) printf("disc change FAILED\n");
				fflush(stdout);
				next = e ? e + 1 : NULL;
			} else next = NULL;
		}
	}
	/* PS1_DISCLOG: print the disc id whenever it changes (after a lid-close rescan). */
	{
		extern char CdromId[];
		static char last[12]; static int on = -1;
		if (on < 0) on = getenv("PS1_DISCLOG") ? 1 : 0;
		if (on && strncmp(last, CdromId, 9)) {
			strncpy(last, CdromId, 9);
			printf("disc id at frame %u: '%s'\n", pc_frame_tick + 1, last);
			fflush(stdout);
		}
	}
	if (stop > 0 && ++pc_frame_tick >= (unsigned int)stop) {
		printf("stop at frame %u (pc=%08x)\n", pc_frame_tick, psxRegs.pc);
		fflush(stdout);
		exit(0);
	}
	if (stop <= 0) pc_frame_tick++;
}
#else
/* Software-renderer build (build_pc.bat): the reference picture. gpu_unai draws
 * into PS1 VRAM exactly, so what this build shows is what the game drew.
 * PS1_STOP_AT=<frame> ends the run; PS1_SOFTSHOTS="f,f,..." saves the displayed
 * area of VRAM as soft_<frame>.bmp at those frames. */
unsigned int pc_frame_tick;
void renderer_read_display(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void renderer_vram_copy(int sx, int sy, int dx, int dy, int w, int h)
{ (void)sx; (void)sy; (void)dx; (void)dy; (void)w; (void)h; }
static void soft_shot(unsigned int frame)
{
	const unsigned short *vram = (const unsigned short *)gpu.vram;
	int w = gpu.screen.w, h = gpu.screen.h, sx = gpu.screen.src_x, sy = gpu.screen.src_y, x, y;
	unsigned char hdr[54] = { 'B', 'M' };
	char name[64]; FILE *f;
	if (!vram || w <= 0 || h <= 0 || w > 1024 || h > 512) return;
	sprintf(name, "soft_%06u.bmp", frame);
	f = fopen(name, "wb");
	if (!f) return;
	*(unsigned int *)(hdr + 2) = 54 + w * h * 4; *(unsigned int *)(hdr + 10) = 54;
	*(unsigned int *)(hdr + 14) = 40; *(int *)(hdr + 18) = w; *(int *)(hdr + 22) = -h;
	*(unsigned short *)(hdr + 26) = 1; *(unsigned short *)(hdr + 28) = 32;
	fwrite(hdr, 1, 54, f);
	for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
		unsigned short p = vram[((sy + y) & 511) * 1024 + ((sx + x) & 1023)];
		unsigned char px[4];
		px[2] = (unsigned char)((p & 31) << 3); px[1] = (unsigned char)(((p >> 5) & 31) << 3);
		px[0] = (unsigned char)(((p >> 10) & 31) << 3); px[3] = 255;
		fwrite(px, 1, 4, f);
	}
	fclose(f);
}
void xbox_frame_limit(void)
{
	static int stop = -1; static const char *next; static int init;
	if (stop < 0) { const char *e = getenv("PS1_STOP_AT"); stop = e ? atoi(e) : 0; }
	if (!init) { init = 1; next = getenv("PS1_SOFTSHOTS"); }
	pc_frame_tick++;
	while (next && *next && (unsigned int)atoi(next) <= pc_frame_tick) {
		if ((unsigned int)atoi(next) == pc_frame_tick) soft_shot(pc_frame_tick);
		next = strchr(next, ',');
		if (next) next++;
	}
	if (stop > 0 && pc_frame_tick >= (unsigned int)stop) {
		printf("stop at frame %u (pc=%08x)\n", pc_frame_tick, psxRegs.pc);
		fflush(stdout);
		ExitProcess(0);
	}
}
#endif

/* loader-debug globals the misc.c/cdriso.c probes reference (Xbox defines these in
 * pcsx_bios_render.c; the PC build just needs them to exist so it links). */
unsigned int xbox_dbg_cc_step, xbox_dbg_cc_lic, xbox_dbg_sret, xbox_dbg_scus;
unsigned int xbox_dbg_t1len, xbox_dbg_hcount, xbox_dbg_parse;
unsigned int xbox_dbg_exe[4], xbox_dbg_scnf[2];

extern void SetIsoFile(const char *);
extern int  cdra_open(void);
extern int  CheckCdrom(void);
extern int  LoadCdrom(void);
extern int  padToggleAnalog(unsigned int index);

/* Catch the dynarec fault and report what it was: EXEC at a bad address =
 * jump to garbage (stale compiled code / code-invalidation); READ/WRITE at a
 * wild address = bad host pointer in lightrec's memory fast-path. */
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
		const char *op = "READ";
		if (er->ExceptionInformation[0] == 1) op = "WRITE";
		else if (er->ExceptionInformation[0] == 8) op = "EXEC";
		printf("\n*** ACCESS VIOLATION: %s faddr=%08X  hostEIP=%08X  guest pc=%08X cycle=%u\n",
		       op, (unsigned)er->ExceptionInformation[1],
		       (unsigned)(size_t)er->ExceptionAddress, psxRegs.pc, psxRegs.cycle);
	} else {
		printf("\n*** EXCEPTION %08X at hostEIP=%08X  guest pc=%08X\n",
		       (unsigned)er->ExceptionCode,
		       (unsigned)(size_t)er->ExceptionAddress, psxRegs.pc);
	}
	fflush(stdout);
	return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char **argv)
{
	const char *disc = (argc > 1) ? argv[1] : NULL;  /* a .bin/.cue boots a game */

	printf("PS1 Emu PC debug build\n");
	create_window();
#ifdef PC_DX8
	/* bring up the D3D9 HW renderer BEFORE xbox_gpu_wire() (which runs GPUinit ->
	 * renderer_init -> xbox_dx8_init and needs the device already set). */
	if (xbox_dx8_pc_create_device(g_hwnd, WIN_W, WIN_H) != 0) {
		printf("D3D9 device creation failed\n");
		return 1;
	}
	xbox_dx8_overlay(getenv("PS1_NO_OVERLAY") ? 0 : 1);
	printf("D3D9 HW renderer initialized (%dx%d)\n", WIN_W, WIN_H);
#endif

	{ extern int g_cdlog; g_cdlog = getenv("PS1_CDLOG") ? 1 : 0; }
	g_biostrace = getenv("PS1_BIOSTRACE") ? 1 : 0;
	Config.Cpu = getenv("PS1_INTERP") ? CPU_INTERPRETER : CPU_DYNAREC;
	{ const char *cm = getenv("PS1_CYCMULT"); Config.cycle_multiplier = cm ? atoi(cm) : 100; }
	{ const char *pg = getenv("PS1_PGXP"); pgxp_set_mode(pg ? atoi(pg) : 0); }  /* anti-wobble */
	printf("cycle_multiplier=%d\n", Config.cycle_multiplier);
	printf("CPU mode: %s\n", Config.Cpu == CPU_INTERPRETER ? "INTERPRETER" : "DYNAREC");

	SetUnhandledExceptionFilter(crash_filter);

	if (disc) {
		/* ---- boot a CD game via the REAL BIOS (lightrec-safe; the BIOS
		 *      boots the disc itself, so no HLE 0x3b exception path) ---- */
		Config.HLE = 0;
		Config.SlowBoot = 1;                  /* let the BIOS intro play (DuckStation does the same); ruled out as the hang cause */
		Config.PsxType = PSX_TYPE_NTSC;       /* USA disc + US BIOS */
		Config.PsxRegion = PSX_REGION_US;
		/* PS1_REGION mirrors the Xbox menu's Region: 1 = NTSC-J, 2 = PAL */
		{ const char *rg = getenv("PS1_REGION");
		  if (rg && atoi(rg) == 1) Config.PsxRegion = PSX_REGION_JP;
		  if (rg && atoi(rg) == 2) { Config.PsxType = PSX_TYPE_PAL; Config.PsxRegion = PSX_REGION_EU; } }
		/* Pads start in digital mode, as on the Xbox build. PS1_ANALOG=1 forces
		 * analog from the start (the old behaviour here). */
		Config.hacks.dualshock_init_analog = getenv("PS1_ANALOG") ? 1 : 0;
		snprintf(Config.BiosDir, sizeof(Config.BiosDir), "%s", ".");
		snprintf(Config.Bios[PSX_REGION_US], sizeof(Config.Bios[0]), "%s", "SCPH1001.BIN");

		if (psxInit() != 0) { printf("psxInit failed\n"); return 1; }
		xbox_gpu_wire();
		xbox_spu_wire();
		cdra_init();

		SetIsoFile(disc);
		if (cdra_open() != 0) { printf("cdra_open FAILED: %s\n", disc); return 1; }
		printf("disc opened: %s\n", disc);

		CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL);

		psxReset();                           /* real BIOS loads + boots the CD */
		if (getenv("PS1_ANALOG")) padToggleAnalog(0);   /* force pad 1 analog mode */
		CheckCdrom();
		printf(Config.HLE ? "WARN: BIOS not loaded (HLE)\n" : "real BIOS booting disc...\n");
	} else {
		/* ---- boot the real BIOS to its shell (no disc) ---- */
		Config.PsxType = PSX_TYPE_NTSC;
		Config.PsxRegion = PSX_REGION_US;
		Config.SlowBoot = 1;
		Config.HLE = 0;
		snprintf(Config.BiosDir, sizeof(Config.BiosDir), "%s", ".");
		snprintf(Config.Bios[PSX_REGION_US], sizeof(Config.Bios[0]), "%s", "SCPH1001.BIN");

		if (psxInit() != 0) { printf("psxInit failed\n"); return 1; }
		xbox_gpu_wire();
		xbox_spu_wire();
		cdra_init();

		CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL);

		psxReset();
		printf(Config.HLE ? "BIOS not loaded; HLE shell.\n" : "Real BIOS shell booting...\n");
	}
	fflush(stdout);

	/* Memory cards: match DuckStation — a FORMATTED card in slot 1, slot 2 empty.
	 * Our default left both slots as unformatted zero buffers (both "present"),
	 * which Test Drive's boot card-scan can't validate -> it never finishes the
	 * scan and hangs waiting for the card-complete event. LoadMcd() creates+loads
	 * a properly formatted card (CreateMcd writes the 'MC' header). */
	{
		extern void LoadMcd(int mcd, char *str);
		extern unsigned char McdDisable[2];
		snprintf(Config.Mcd1, sizeof(Config.Mcd1), "%s", "td_card1.mcd");
		LoadMcd(1, Config.Mcd1);     /* formatted card in slot 1 */
		if (getenv("PS1_HIDE")) {    /* test runs: a card in each slot, as on the Xbox build */
			snprintf(Config.Mcd2, sizeof(Config.Mcd2), "%s", "td_card2.mcd");
			LoadMcd(2, Config.Mcd2);
		} else
			LoadMcd(2, "none");          /* slot 2 unplugged */
		printf("[mcd] slot1='%s' (disable=%d) slot2=none (disable=%d)\n",
		       Config.Mcd1, McdDisable[0], McdDisable[1]);
	}

	psxRegs.stop = 0;
	psxCpu->Execute(&psxRegs);

	printf("Execute returned (quit).\n");
	return 0;
}
