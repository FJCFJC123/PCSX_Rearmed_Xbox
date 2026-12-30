/*
 * xbox_disc.c - changing discs in a multi-disc game while it runs.
 *
 * The discs of one game are found by file name: the images sit in the same
 * folder, have the same extension, and differ only from the disc number
 * onward, e.g.
 *     Final Fantasy VII (E) (Disc 1) [SCES-00867].chd
 *     Final Fantasy VII (E) (Disc 2) [SCES-10867].chd
 * "Disc", "Disk" and "CD" are accepted, in any case, and a space and an
 * underscore count as the same character.
 *
 * The pad code asks for the next disc (xbox_disc_request_next); the change
 * itself is made between frames by xbox_disc_poll, on the emulation thread.
 * The discs go round in a ring, so a wrong pick is fixed by asking again: the
 * game checks the disc it is given and keeps waiting until it is the right one.
 */
#include <xtl.h>
#include <string.h>

#define MAX_DISCS 9

extern const char *GetIsoFile(void);                 /* xbox_cdra.c */
extern int  xbox_disc_change(const char *path);      /* xbox_cdra.c */
extern void xbox_dx8_notice(const char *text);       /* xbox_gpu_dx8.cpp */

static char s_disc[MAX_DISCS][MAX_PATH];             /* [n-1] = image of disc n, "" if absent */
static int  s_count;                                 /* discs found, 0 = not scanned */
static int  s_current;                               /* 1-based */
static volatile int s_pending;
static char s_note[24];

static int lower(int c)
{
	if (c >= 'A' && c <= 'Z') return c + 32;
	return c == '_' ? ' ' : c;
}

static int same(const char *a, const char *b, int n)
{
	while (n-- > 0)
		if (lower((unsigned char)*a++) != lower((unsigned char)*b++)) return 0;
	return 1;
}

/* Offset of the disc number's digit in a file name, or -1. */
static int number_at(const char *name)
{
	static const char *const word[] = { "disc", "disk", "cd" };
	int i, w, len = (int)strlen(name);
	for (i = 0; i < len; i++) {
		for (w = 0; w < 3; w++) {
			int n = (int)strlen(word[w]), p = i + n;
			if (i + n >= len || !same(name + i, word[w], n)) continue;
			if (i > 0 && lower((unsigned char)name[i - 1]) >= 'a' && lower((unsigned char)name[i - 1]) <= 'z')
				continue;                            /* part of a longer word */
			if (name[p] == ' ' || name[p] == '_') p++;
			if (name[p] >= '1' && name[p] <= '9' && !(name[p + 1] >= '0' && name[p + 1] <= '9'))
				return p;
		}
	}
	return -1;
}

static void scan(void)
{
	const char *cur = GetIsoFile();
	const char *name, *ext;
	char dir[MAX_PATH], pattern[MAX_PATH];
	WIN32_FIND_DATA fd;
	HANDLE h;
	int at, dirlen, extlen;

	s_count = 0;
	s_current = 0;
	memset(s_disc, 0, sizeof(s_disc));
	if (!cur || !cur[0]) return;

	name = strrchr(cur, '\\');
	name = name ? name + 1 : cur;
	ext = strrchr(name, '.');
	if (!ext) return;
	at = number_at(name);
	if (at < 0 || name + at >= ext) return;
	dirlen = (int)(name - cur);
	extlen = (int)strlen(ext);
	if (dirlen >= MAX_PATH - 8) return;
	memcpy(dir, cur, dirlen);
	dir[dirlen] = 0;

	strcpy(pattern, dir);
	strcat(pattern, "*");
	if (strlen(pattern) + extlen >= MAX_PATH) return;
	strcat(pattern, ext);
	h = FindFirstFile(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do {
		const char *f = fd.cFileName;
		int flen = (int)strlen(f), n;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
		if (flen <= at + extlen || dirlen + flen >= MAX_PATH) continue;
		if (!same(f, name, at)) continue;                 /* same title up to the number */
		if (f[at] < '1' || f[at] > '9' || (f[at + 1] >= '0' && f[at + 1] <= '9')) continue;
		if (!same(f + flen - extlen, ext, extlen)) continue;
		n = f[at] - '1';
		if (s_disc[n][0]) continue;
		strcpy(s_disc[n], dir);
		strcat(s_disc[n], f);
		s_count++;
	} while (FindNextFile(h, &fd));
	FindClose(h);

	s_current = name[at] - '0';
}

void xbox_disc_request_next(void)
{
	s_pending = 1;
}

/* Called once per frame from the emulation thread. */
void xbox_disc_poll(void)
{
	int n, i;
	if (!s_pending) return;
	s_pending = 0;

	if (!s_count) scan();
	if (s_count < 2 || s_current < 1) {
		xbox_dx8_notice("NO OTHER DISC FOUND");
		return;
	}
	n = s_current;
	for (i = 0; i < MAX_DISCS; i++) {
		n = n % MAX_DISCS + 1;
		if (s_disc[n - 1][0]) break;
	}
	if (xbox_disc_change(s_disc[n - 1]) != 0) {
		xbox_dx8_notice("DISC CHANGE FAILED");
		return;
	}
	s_current = n;
	strcpy(s_note, "DISC ");
	s_note[5] = (char)('0' + n);
	s_note[6] = 0;
	xbox_dx8_notice(s_note);
}
