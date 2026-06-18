/*
 * xbox_fileio.h - force-included (cl /FI) ahead of cdriso.c on the XBOX build to
 * route its stdio file I/O through Win32 (xbox_file.c). RXDK's CRT can't open
 * files off the running title's disc. Guarded by _XBOX so it's inert elsewhere.
 *
 * Include <stdio.h> first (real FILE/size_t + the genuine decls) BEFORE the
 * redirect macros, so the macros only rewrite the *call sites* in cdriso.c, not
 * the library declarations. fseeko/ftello are handled in cdriso.c's own _WIN32
 * branch (it #defines them) -> mapped to xbox_fseek64/xbox_ftell64 there.
 */
#ifndef XBOX_FILEIO_H
#define XBOX_FILEIO_H

#ifdef _XBOX
#include <stdio.h>

FILE  *xbox_fopen(const char *path, const char *mode);
int    xbox_fclose(FILE *fp);
size_t xbox_fread(void *ptr, size_t size, size_t n, FILE *fp);
size_t xbox_fwrite(const void *ptr, size_t size, size_t n, FILE *fp);
int    xbox_fseek(FILE *fp, long off, int whence);
long   xbox_ftell(FILE *fp);
int    xbox_fseek64(FILE *fp, __int64 off, int whence);
__int64 xbox_ftell64(FILE *fp);
void   xbox_rewind(FILE *fp);
int    xbox_fgetc(FILE *fp);
char  *xbox_fgets(char *buf, int n, FILE *fp);
int    xbox_feof(FILE *fp);
int    xbox_fileno(FILE *fp);
int    xbox_setvbuf(FILE *fp, char *buf, int mode, size_t size);

#define fopen   xbox_fopen
#define fclose  xbox_fclose
#define fread   xbox_fread
#define fwrite  xbox_fwrite
#define fseek   xbox_fseek
#define ftell   xbox_ftell
#define rewind  xbox_rewind
#define fgetc   xbox_fgetc
#define getc    xbox_fgetc
#define fgets   xbox_fgets
#define feof    xbox_feof
#define fileno  xbox_fileno
#define setvbuf xbox_setvbuf
/* (cdriso get_size's fstat path is #if'd out under _XBOX -> ftello fallback) */
#endif /* _XBOX */

#endif /* XBOX_FILEIO_H */
