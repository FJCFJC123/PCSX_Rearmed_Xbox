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

/* Display alpha tracks PSX bit 15 for E6 check-and-set additive
 * passes. Encode screen state in the queued batch, never in the
 * native feedback replay's ordinary blend number. */
extern unsigned int xbox_gpu_mask_mode;
enum { DX8_MASK_ACTIVE = 4, DX8_MASK_SOLID = 8 };
enum { DX8_MASK_ADD = 5, DX8_MASK_CLEAR = 6 };
#ifdef __cplusplus
static inline int dx8_flat_batch(int blend)
{
	return (blend == 2 && (xbox_gpu_mask_mode & 3) == 3) ? DX8_MASK_ADD : blend;
}
static inline int dx8_texture_batch(int blend)
{
	return (!blend && (xbox_gpu_mask_mode & DX8_MASK_SOLID)) ? DX8_MASK_CLEAR : blend;
}
#endif

/* When the second target cannot be allocated, draws for both pages go
 * to page zero. Only alias a read of freshly rendered content. A stored
 * page request (0/1) must still fail if that specific page is missing. */
#define DX8_RENDERED_BAND1 2
#ifdef __cplusplus
static inline int dx8_snapshot_source(int band, int have_second)
{
	return band == DX8_RENDERED_BAND1 ? (have_second ? 1 : 0) : band;
}
#endif

/* Copy one full, rendered display page without swapping the two bands. */
int xbox_dx8_copy_band(int from, int to);
int xbox_dx8_move_row(int band, int sx, int dx, int y, int w, int h);

/* Full-color 1:1 restores. Fall back to 1555 on allocation or lock failure. */
#define DX8_STRIP_ROWS 8
int xbox_dx8_restore_strip(const void *pixels, int w, int h, int x, int y);

/* A successful read lock must be paired with xbox_dx8_bb_snapshot_end. */
const unsigned int *xbox_dx8_snapshot_band(int band, int *width, int *height, int *pitch);
void xbox_dx8_bb_snapshot_end(void);

/* Exclusive right and bottom. Native bounds also constrain VRAM replay. */
typedef struct { int left, top, right, bottom; } dx8_area;
void xbox_dx8_draw_area(const dx8_area *screen, const dx8_area *native);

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
int  xbox_dx8_img_x(void);             /* left edge of picture on the current game page */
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
#ifndef PC_DX8
int  xbox_dx8_grow_direct(void);
#endif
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

/* A display that cannot fit a second, disjoint buffer in VRAM is
 * already unambiguous on its first flip. Otherwise retain the existing
 * detection for titles that reuse one of several possible bands. */
int xbox_single_scanout(void);
int xbox_scanout_pingpong(void);   /* glue: the scanout flipped away and back since the last present */
static __inline int xbox_dx8_show_draw_band(int stable_flips)
{
	return stable_flips >= 2 || xbox_single_scanout();
}

/* Desktop stages an image before presenting. Xbox can read packed VRAM
 * directly during presentation and never retains the caller's pointer. */
#ifdef PC_DX8
void xbox_dx8_present(int src_x, int src_y, int w, int h);
#else
void xbox_dx8_present_vram(int src_x, int src_y, int w, int h,
                           const unsigned short *rgb24_vram);
#endif

/* draw the displayed VRAM region (A1R5G5B5) as a full-screen background -- used
 * for image-only frames (loading screens / logos uploaded to VRAM, no polys). */
void xbox_dx8_blit_vram_bg(const unsigned short *vram_a1rgb1555, int w, int h);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_DX8_H */
