/*
 * xbox_dx8.h - C-callable interface between the gpulib renderer glue
 * (xbox_gpu_dx8_glue.c, the gpu.h world) and the DX8 backend
 * (xbox_gpu_dx8.cpp, the xtl.h world). Kept apart so no TU includes both
 * xtl.h and gpu.h (RXDK _Interlocked / C2733 clash).
 */
#ifndef XBOX_DX8_H
#define XBOX_DX8_H

#ifdef __cplusplus
extern "C" {
#endif

/* one PS1 vertex after draw-offset, ready for the NV2A. color = 0xAARRGGBB.
 * nx,ny = NATIVE VRAM position (raw GTE coord + E5 drawing offset), used by the
 * hybrid VRAM-RT mirror; the Xbox backend ignores them (Phase 3). */
typedef struct { float x, y; unsigned long color; float nx, ny; } dx8_vert;
/* textured variant: u,v in texel coords (0..255 within the 256x256 texpage).
 * w = PGXP homogeneous depth in (0,1]; 1.0 means no PGXP -> affine (PS1-native).
 * Drives perspective-correct texture interpolation (rhw = 1/w) in the backend.
 * nx,ny = native VRAM position for the VRAM-RT mirror (see dx8_vert). */
typedef struct { float x, y; unsigned long color; float u, v, w; float nx, ny; } dx8_tvert;

void xbox_dx8_set_device(void *dev);   /* IDirect3DDevice8* from main() */

/* EXPERIMENTAL 240p (video_mode==3): arm the off-script progressive-240 scanout.
 * main() arms it AFTER the front-end GUI (which stays 480i) so a no-signal result is
 * recoverable by reboot. The backend applies it once on the next present(). CRT-only,
 * unverified. xbox_dx8_240p_state(): 0=off, 1=armed, 2=applied; enc type in *enc. */
void xbox_dx8_arm_240p(void);
int  xbox_dx8_240p_state(int *enc);
/* live 240p timing tuner: sel_d (-1/+1) picks the field, adj_d (-1/+1) nudges it.
 * Called each frame from xbox_input.c; no-op unless 240p is active. */
void xbox_dx8_240p_tune(int sel_d, int adj_d);

/* Output geometry. main() creates the backbuffer at fb_w x fb_h (640x480 SD,
 * 1280x720, or 1920x1080) and calls this once. The backend derives the 4:3
 * "image" area pillarboxed inside it (full height, centered horizontally); the
 * glue scales PS1 coords into that area. SD (640x480) -> image == whole screen,
 * offset 0, i.e. byte-for-byte the old behavior. */
void xbox_dx8_set_screen(int fb_w, int fb_h);
/* Aspect: 0 = 4:3 (pillarbox, default), 1 = Stretch (anamorphic fill), 2 = 16:9
 * (full width, letterboxed on a 4:3 backbuffer). Recomputes the image area from
 * the stored backbuffer size; no device recreate, so safe to call at boot. 16:9
 * is paired with the GTE horizontal FOV scale (gteSetWidescreen) for true widescreen. */
void xbox_dx8_set_aspect(int aspect);
int  xbox_dx8_img_w(void);             /* width of the image area (pixels) */
int  xbox_dx8_img_h(void);             /* height of the image area (pixels) */
int  xbox_dx8_img_x(void);             /* left edge of the image area (pillarbox offset) */
int  xbox_dx8_img_y(void);             /* top edge of the image area (letterbox offset) */
void xbox_dx8_set_req_mode(int vm);    /* DIAG: the video_mode main() loaded from cfg (0/1/2) */
void xbox_dx8_set_vf(int bits);        /* DIAG: XGetVideoFlags HD bits (1=480p 2=720p 4=1080i 8=wide) */
void xbox_dx8_shutdown(void);          /* release the device before a soft-reset relaunch */

void xbox_dx8_prealloc(void);          /* allocate the texture pool early (before audio) */
int  xbox_dx8_init(void);              /* create the 1024x512 render target */
void xbox_dx8_finish(void);

void xbox_dx8_frame_begin(void);       /* bind the RT, set fixed states */
/* blend: 0=opaque, 1=avg(.5B+.5F), 2=add(B+F), 3=sub(B-F), 4=quarter(B+.25F)
 * == the four PS1 semi-transparency modes (texpage bits 5-6), +1, or 0 if the
 * primitive's ABE bit is clear. */
void xbox_dx8_draw_tris(const dx8_vert *v, int ntris, int blend);  /* 3*ntris verts */
void xbox_dx8_clear_rect(int x, int y, int w, int h, unsigned long argb);

/* textures: a fixed pool of 256x256 textures is created ONCE at init (NV2A
 * can't create textures mid-scene). The glue fills a slot (lock+copy) on a
 * cache miss and draws with it. */
int  xbox_dx8_tex_slots(void);
int  xbox_dx8_ram_mb(void);             /* DIAG: total physical RAM (MB) the kernel reports */
int  xbox_dx8_phys_lo_mb(void);         /* DIAG: lowest texture-pool physaddr (MB) */
int  xbox_dx8_phys_hi_mb(void);         /* DIAG: highest texture-pool physaddr (MB) */
int  xbox_dx8_pfn_patched(void);        /* DIAG: 1 = kernel 128MB cap lifted */
int  xbox_dx8_kfn_b0(void);             /* DIAG: first byte of resolved kernel code */
int  xbox_dx8_kfn_thunk(void);          /* DIAG: 1 = followed an import thunk */
int  xbox_dx8_pfn_reg(void);            /* DIAG: register index of the located cap mov, or -1 */
int  xbox_dx8_upper_ok(void);           /* DIAG: 1 = a probe alloc reached the upper bank */
int  xbox_dx8_take_flush_count(void);   /* DIAG: DrawPrimitiveUP calls since last call */
/* texels are 16-bit A1R5G5B5 (PS1's native 15-bit + 1 alpha): half the memory
 * and upload bandwidth of 32-bit, so the cache fits more pages in safe VRAM. */
void xbox_dx8_tex_update(int slot, const unsigned short *a1rgb1555_256x256);
void xbox_dx8_draw_tris_tex(const dx8_tvert *v, int ntris, int slot, int blend);

/* PALETTED path (PRIMARY cache, both console types): 4/8-bit texpages stored as
 * swizzled P8 INDEX textures (keyed on texpage) + a SEPARATE small pool of hardware
 * palettes (keyed on CLUT, the scarce NV2A resource). Decoupled so one index texture
 * serves many CLUTs and vice-versa -> big thrash reduction without exceeding the
 * palette ceiling. idx_slots()==0 only if the pools couldn't be created (an
 * unexpected alloc failure) -> the glue uses the 16bpp expansion path. Paletted prims
 * use NORMALIZED UVs (swizzled requirement). */
int  xbox_dx8_idx_slots(void);
int  xbox_dx8_pal_slots(void);
void xbox_dx8_idx_update(int slot, const unsigned char *idx_256x256);          /* swizzle indices */
void xbox_dx8_pal_update(int palslot, const unsigned int *pal_argb, int ncol); /* fill CLUT palette */
void xbox_dx8_draw_tris_pal(const dx8_tvert *v, int ntris, int idxslot, int palslot, int blend);

/* present the visible framebuffer rect (RT coords) to the 640x480 screen */
void xbox_dx8_present(int src_x, int src_y, int w, int h);

/* draw the displayed VRAM region (A1R5G5B5) as a full-screen background -- used
 * for image-only frames (loading screens / logos uploaded to VRAM, no polys). */
void xbox_dx8_blit_vram_bg(const unsigned short *vram_a1rgb1555, int w, int h);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_DX8_H */
