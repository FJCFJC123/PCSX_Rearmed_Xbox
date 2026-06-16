/*
 * xbox_gpu_funcs.c - raw addresses of gpulib's GPU* entry points.
 *
 * gpulib names its functions GPUwriteData, GPUreadStatus, ... which collide
 * with the core's function-pointer *typedefs* of the same name in plugins.h.
 * pcsx_rearmed's own frontend/plugin.c dodges this by declaring the gpulib
 * functions as plain externs in a TU that does NOT include plugins.h. We do the
 * same: expose their addresses as void* here, and the typed assignment happens
 * in xbox_gpu_glue.c (which includes plugins.h). Mirrors plugin_funcs[] upstream.
 */
#include <stdint.h>

/* gpulib (plugins/gpulib/gpu.c) */
extern long     GPUinit(void);
extern long     GPUshutdown(void);
extern void     GPUwriteStatus(uint32_t);
extern void     GPUwriteData(uint32_t);
extern void     GPUwriteDataMem(uint32_t *, int);
extern uint32_t GPUreadStatus(void);
extern uint32_t GPUreadData(void);
extern void     GPUreadDataMem(uint32_t *, int);
extern long     GPUdmaChain(uint32_t *, uint32_t, uint32_t *, int32_t *);
extern long     GPUfreeze(uint32_t, void *, uint16_t **);
extern void     GPUvBlank(int, int);
extern void     GPUgetScreenInfo(int *, int *);
extern void     GPUrearmedCallbacks(const void *cbs);

/* our DX8 vout (xbox_vout.cpp) */
extern long     GPUopen(unsigned long *, char *, char *);
extern long     GPUclose(void);

void *xbox_gpu_addr_readStatus   = (void *)GPUreadStatus;
void *xbox_gpu_addr_readData     = (void *)GPUreadData;
void *xbox_gpu_addr_readDataMem  = (void *)GPUreadDataMem;
void *xbox_gpu_addr_writeStatus  = (void *)GPUwriteStatus;
void *xbox_gpu_addr_writeData    = (void *)GPUwriteData;
void *xbox_gpu_addr_writeDataMem = (void *)GPUwriteDataMem;
void *xbox_gpu_addr_dmaChain     = (void *)GPUdmaChain;
void *xbox_gpu_addr_freeze       = (void *)GPUfreeze;
void *xbox_gpu_addr_vBlank       = (void *)GPUvBlank;
void *xbox_gpu_addr_getScreenInfo = (void *)GPUgetScreenInfo;

/* thin wrappers so the glue can drive init without the name clash */
void xbox_gpu_call_init(void)               { GPUinit(); }
void xbox_gpu_call_rearmed_cbs(const void *cbs) { GPUrearmedCallbacks(cbs); }
long xbox_gpu_call_open(void)               { return GPUopen(0, 0, 0); }
void xbox_gpu_call_writeData(uint32_t v)    { GPUwriteData(v); }
void xbox_gpu_call_writeStatus(uint32_t v)  { GPUwriteStatus(v); }
void xbox_gpu_call_vblank(int a, int b)     { GPUvBlank(a, b); }
