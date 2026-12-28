/*
 * xbox_file.c - minimal stdio-over-Win32 for the Xbox build.
 *
 * RXDK's CRT can't fopen files off the running title's disc (D:\), so cdriso.c
 * (the disc-image reader, 80+ stdio calls) is redirected to these via the
 * force-included xbox_fileio.h (fopen->xbox_fopen, ...). Signatures match the
 * C stdio ones so the redirect macros stay type-consistent with <stdio.h>; the
 * FILE* we return is really an (xfile*) we own and only ever hand back here.
 */
#include <xtl.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
	HANDLE h;
	int    eof;
} xfile;

FILE *xbox_fopen(const char *path, const char *mode)
{
	DWORD access = 0, disp = OPEN_EXISTING, share = FILE_SHARE_READ;
	xfile *f;
	HANDLE h;
	int rd = 0, wr = 0;
	const char *m;
	char win[520];
	int i;

	/* normalize '/' -> '\' (the PS1 core builds paths with forward slashes) */
	for (i = 0; path[i] && i < (int)sizeof(win) - 1; i++)
		win[i] = (path[i] == '/') ? '\\' : path[i];
	win[i] = 0;
	path = win;

	for (m = mode; *m; m++) {
		if (*m == 'r') rd = 1;
		else if (*m == 'w') { wr = 1; disp = CREATE_ALWAYS; }
		else if (*m == 'a') { wr = 1; disp = OPEN_ALWAYS; }
		else if (*m == '+') { rd = wr = 1; }
	}
	if (rd) access |= GENERIC_READ;
	if (wr) { access |= GENERIC_WRITE; if (disp == OPEN_EXISTING) disp = OPEN_ALWAYS; }

	h = CreateFileA(path, access, share, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return NULL;
	f = (xfile *)malloc(sizeof(xfile));
	if (!f) { CloseHandle(h); return NULL; }
	f->h = h; f->eof = 0;
	return (FILE *)f;
}

int xbox_fclose(FILE *fp)
{
	xfile *f = (xfile *)fp;
	if (!f) return -1;
	CloseHandle(f->h);
	free(f);
	return 0;
}

/* Time stamp ticks spent inside the kernel's seek and read calls, for the
 * disc read log (xbox_cdra.c). */
#include <intrin.h>
unsigned __int64 xbox_file_seek_ticks, xbox_file_read_ticks;

size_t xbox_fread(void *ptr, size_t size, size_t n, FILE *fp)
{
	xfile *f = (xfile *)fp;
	DWORD want = (DWORD)(size * n), got = 0;
	if (!f || want == 0) return 0;
	{
		unsigned __int64 t = __rdtsc();
		BOOL ok = ReadFile(f->h, ptr, want, &got, NULL);
		xbox_file_read_ticks += __rdtsc() - t;
		if (!ok) { f->eof = 1; return 0; }
	}
	if (got < want) f->eof = 1;
	return size ? got / size : 0;
}

size_t xbox_fwrite(const void *ptr, size_t size, size_t n, FILE *fp)
{
	xfile *f = (xfile *)fp;
	DWORD want = (DWORD)(size * n), put = 0;
	if (!f || want == 0) return 0;
	if (!WriteFile(f->h, ptr, want, &put, NULL)) return 0;
	return size ? put / size : 0;
}

int xbox_fseek64(FILE *fp, __int64 off, int whence)
{
	xfile *f = (xfile *)fp;
	LARGE_INTEGER li;
	DWORD method = (whence == SEEK_CUR) ? FILE_CURRENT :
	               (whence == SEEK_END) ? FILE_END : FILE_BEGIN;
	if (!f) return -1;
	li.QuadPart = off;
	{
		unsigned __int64 t = __rdtsc();
		li.LowPart = SetFilePointer(f->h, li.LowPart, &li.HighPart, method);
		xbox_file_seek_ticks += __rdtsc() - t;
	}
	if (li.LowPart == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR)
		return -1;
	f->eof = 0;
	return 0;
}

__int64 xbox_ftell64(FILE *fp)
{
	xfile *f = (xfile *)fp;
	LARGE_INTEGER li;
	if (!f) return -1;
	li.HighPart = 0;
	li.LowPart = SetFilePointer(f->h, 0, &li.HighPart, FILE_CURRENT);
	if (li.LowPart == INVALID_SET_FILE_POINTER && GetLastError() != NO_ERROR)
		return -1;
	return li.QuadPart;
}

int  xbox_fseek(FILE *fp, long off, int whence) { return xbox_fseek64(fp, off, whence); }
long xbox_ftell(FILE *fp)                       { return (long)xbox_ftell64(fp); }
void xbox_rewind(FILE *fp)                      { xbox_fseek64(fp, 0, SEEK_SET); }

int xbox_fgetc(FILE *fp)
{
	unsigned char c;
	return xbox_fread(&c, 1, 1, fp) == 1 ? (int)c : -1;
}

char *xbox_fgets(char *buf, int n, FILE *fp)
{
	int i = 0, c;
	if (n <= 0) return NULL;
	while (i < n - 1) {
		c = xbox_fgetc(fp);
		if (c < 0) break;
		buf[i++] = (char)c;
		if (c == '\n') break;
	}
	if (i == 0) return NULL;
	buf[i] = 0;
	return buf;
}

int xbox_feof(FILE *fp)   { xfile *f = (xfile *)fp; return f ? f->eof : 1; }
int xbox_fileno(FILE *fp) { (void)fp; return 3; }
int xbox_setvbuf(FILE *fp, char *buf, int mode, size_t size)
{ (void)fp; (void)buf; (void)mode; (void)size; return 0; }
