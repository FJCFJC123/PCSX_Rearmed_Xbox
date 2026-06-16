#ifndef _XBOX_SHIM_PTHREAD_H
#define _XBOX_SHIM_PTHREAD_H
/*
 * Stub <pthread.h> for the Xbox/MSVC build of GNU Lightning.
 * The only pthread usage is jit_fallback.c's compare-and-swap mutex, a path
 * that is never taken on x86 (native cmpxchg is used instead). Single-threaded
 * no-op stubs are sufficient to compile it.
 */
typedef int pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER 0

static __inline int pthread_mutex_lock(pthread_mutex_t *m)   { (void)m; return 0; }
static __inline int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }

#endif /* _XBOX_SHIM_PTHREAD_H */
