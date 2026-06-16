#ifndef _XBOX_SHIM_UNISTD_H
#define _XBOX_SHIM_UNISTD_H
/*
 * Stub <unistd.h> for the Xbox/MSVC build of GNU Lightning.
 * lightning.h includes <unistd.h> unconditionally, but in the no-mmap
 * (user-supplied code buffer) configuration nothing from it is actually
 * referenced by the x86-32 translation unit. Lightrec references the standard
 * stream fd constants for its logger, so provide those.
 */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#endif /* _XBOX_SHIM_UNISTD_H */
