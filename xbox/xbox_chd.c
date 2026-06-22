/*
 * xbox_chd.c - extract a PS1 CHD to a flat .bin + .cue for boot.
 *
 * Pre-extract model (Approach B): rather than decode CHD hunks live during play
 * (CPU tax on the 733MHz console), decompress the whole disc once to a raw .bin
 * + generated .cue, then boot that uncompressed via the normal cdriso path.
 *
 * libchdr is fed a Win32-backed core_file (RXDK's CRT can't fopen disc files);
 * output is written with Win32 too. The .bin is the concatenation of every CD
 * frame's 2352 data bytes (subcode dropped) in cumulative-track order -- the same
 * layout cdriso's own CHD reader assumes -- and the .cue lists each track at its
 * cumulative MSF offset (pregaps emitted as PREGAP so cdriso synthesises them).
 */
/* Win32 API source for both targets: <xtl.h> on Xbox (RXDK), <windows.h> on the
 * PC D3D9 debug build (PC_DX8). Only xbox_chd_open_win32() is used on PC (the live
 * cdriso CHD path); the extract/slot/serial helpers are Xbox-only but still build. */
#ifdef PC_DX8
#include <windows.h>
#else
#include <xtl.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <libchdr/chd.h>

#define CHD_RAW  2352            /* CD_MAX_SECTOR_DATA */
#define CHD_FRM  2448            /* 2352 data + 96 subcode = CD_FRAME_SIZE */

#ifdef PC_DX8
/* The PC frontend reads CHDs live and never pre-extracts, so the GUI popup is
 * absent here -- stub it so xbox_chd_extract() still links. */
static void xbox_gui_preload_progress(const char *game, int pct) { (void)game; (void)pct; }
#else
extern void xbox_gui_preload_progress(const char *game, int pct);  /* popup (xbox_gui.cpp) */
#endif

/* ---- Win32-backed core_file (bypasses libchdr's stdio path) ---- */
static uint64_t cf_size(struct chd_core_file *f)
{
	DWORD hi = 0, lo = GetFileSize((HANDLE)f->argp, &hi);
	if (lo == 0xFFFFFFFF && GetLastError() != NO_ERROR) return (uint64_t)-1;
	return ((uint64_t)hi << 32) | lo;
}
static size_t cf_read(void *p, size_t sz, size_t n, struct chd_core_file *f)
{
	DWORD got = 0;
	if (!ReadFile((HANDLE)f->argp, p, (DWORD)(sz * n), &got, NULL)) return 0;
	return sz ? got / sz : 0;
}
static int cf_close(struct chd_core_file *f) { CloseHandle((HANDLE)f->argp); return 0; }
static int cf_seek(struct chd_core_file *f, int64_t off, int whence)
{
	LONG hi = (LONG)(off >> 32), lo = (LONG)(off & 0xffffffff);
	DWORD method = whence == SEEK_SET ? FILE_BEGIN : whence == SEEK_CUR ? FILE_CURRENT : FILE_END;
	DWORD r = SetFilePointer((HANDLE)f->argp, lo, &hi, method);
	if (r == 0xFFFFFFFF && GetLastError() != NO_ERROR) return -1;
	return 0;
}

/* Live mode: open a CHD for cdriso via a Win32 core_file (RXDK's stdio FILE*
 * can't be fed to libchdr). The core_file must outlive the chd, so it's static
 * here -- one CHD is mounted at a time. Returns NULL on failure. */
static core_file g_live_cf;
chd_file *xbox_chd_open_win32(const char *path)
{
	chd_file *chd = 0;
	HANDLE h = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL,
	                      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (h == INVALID_HANDLE_VALUE) return 0;
	g_live_cf.argp = h;
	g_live_cf.fsize = cf_size; g_live_cf.fread = cf_read;
	g_live_cf.fclose = cf_close; g_live_cf.fseek = cf_seek;
	if (chd_open_core_file(&g_live_cf, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE) {
		CloseHandle(h);
		return 0;
	}
	return chd;
}

/* Extract chd_path -> out_bin + out_cue. Returns 0 on success. */
int xbox_chd_extract(const char *chd_path, const char *out_bin, const char *out_cue)
{
	HANDLE hin, hbin = INVALID_HANDLE_VALUE, hcue;
	core_file cf;
	chd_file *chd = 0;
	const chd_header *hdr;
	unsigned char *hbuf = 0;
	unsigned sph, cur = 0xffffffff, total = 0, s, outf;
	int ntr = 0, i, rc = -1;
	struct { int data, mode, frames, pregap; } trk[100];

	hin = CreateFile(chd_path, GENERIC_READ, FILE_SHARE_READ, NULL,
	                 OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (hin == INVALID_HANDLE_VALUE) return -1;
	cf.argp = hin; cf.fsize = cf_size; cf.fread = cf_read; cf.fclose = cf_close; cf.fseek = cf_seek;

	if (chd_open_core_file(&cf, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE) {
		CloseHandle(hin);                /* libchdr didn't take ownership on failure */
		return -1;
	}
	/* chd now owns cf; chd_close() will CloseHandle(hin) */
	hdr = chd_get_header(chd);
	sph = hdr->hunkbytes / CHD_FRM;
	if (!sph) goto done;

	/* track table from CHD metadata */
	for (;;) {
		char meta[256]; unsigned msz = 0;
		char type[64], subtype[32], pgtype[32], pgsub[32];
		int tno = 0, frames = 0, pregap = 0, postgap = 0;
		type[0] = subtype[0] = pgtype[0] = pgsub[0] = 0;
		if (chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, ntr, meta, sizeof(meta), &msz, 0, 0) == CHDERR_NONE)
			sscanf(meta, CDROM_TRACK_METADATA2_FORMAT, &tno, type, subtype, &frames, &pregap, pgtype, pgsub, &postgap);
		else if (chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, ntr, meta, sizeof(meta), &msz, 0, 0) == CHDERR_NONE)
			sscanf(meta, CDROM_TRACK_METADATA_FORMAT, &tno, type, subtype, &frames);
		else break;
		if (ntr >= 100) break;
		trk[ntr].data   = strncmp(type, "AUDIO", 5) != 0;
		trk[ntr].mode   = strncmp(type, "MODE1", 5) == 0 ? 1 : 2;
		trk[ntr].frames = frames;
		trk[ntr].pregap = pregap;
		total += (unsigned)frames;
		ntr++;
	}
	if (!ntr || !total) goto done;

	hbuf = (unsigned char *)malloc(hdr->hunkbytes);
	if (!hbuf) goto done;

	hbin = CreateFile(out_bin, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hbin == INVALID_HANDLE_VALUE) goto done;
	{
		char gname[48]; const char *bn = chd_path, *p; int gn, last = -1;
		for (p = chd_path; *p; p++) if (*p == '\\' || *p == '/') bn = p + 1;
		for (gn = 0; bn[gn] && gn < 47; gn++) gname[gn] = bn[gn];
		gname[gn] = 0;
		for (gn = (int)strlen(gname) - 1; gn >= 0; gn--) if (gname[gn] == '.') { gname[gn] = 0; break; }
		for (s = 0; s < total; s++) {
			unsigned hunk = s / sph, fih = s % sph; DWORD wr = 0; int pct;
			if (hunk != cur) {
				if (chd_read(chd, hunk, hbuf) != CHDERR_NONE) goto done;
				cur = hunk;
			}
			if (!WriteFile(hbin, hbuf + fih * CHD_FRM, CHD_RAW, &wr, NULL) || wr != CHD_RAW) goto done;
			pct = (int)((unsigned __int64)(s + 1) * 100 / total);   /* once-per-percent popup */
			if (pct != last) { xbox_gui_preload_progress(gname, pct); last = pct; }
		}
	}
	CloseHandle(hbin); hbin = INVALID_HANDLE_VALUE;

	/* generate the .cue (cumulative MSF; pregaps as PREGAP directives) */
	hcue = CreateFile(out_cue, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hcue == INVALID_HANDLE_VALUE) goto done;
	{
		char line[256]; DWORD wr; const char *bn = out_bin, *p;
		int n;
		for (p = out_bin; *p; p++) if (*p == '\\' || *p == '/') bn = p + 1;
		n = sprintf(line, "FILE \"%s\" BINARY\r\n", bn); WriteFile(hcue, line, n, &wr, NULL);
		outf = 0;
		for (i = 0; i < ntr; i++) {
			const char *ty = !trk[i].data ? "AUDIO" : (trk[i].mode == 1 ? "MODE1/2352" : "MODE2/2352");
			n = sprintf(line, "  TRACK %02d %s\r\n", i + 1, ty); WriteFile(hcue, line, n, &wr, NULL);
			if (trk[i].pregap > 0) {
				unsigned g = (unsigned)trk[i].pregap;
				n = sprintf(line, "    PREGAP %02u:%02u:%02u\r\n", g / 4500, (g / 75) % 60, g % 75);
				WriteFile(hcue, line, n, &wr, NULL);
			}
			n = sprintf(line, "    INDEX 01 %02u:%02u:%02u\r\n", outf / 4500, (outf / 75) % 60, outf % 75);
			WriteFile(hcue, line, n, &wr, NULL);
			outf += (unsigned)trk[i].frames;
		}
		CloseHandle(hcue);
	}
	rc = 0;

done:
	if (hbin != INVALID_HANDLE_VALUE) CloseHandle(hbin);
	if (hbuf) free(hbuf);
	if (chd) chd_close(chd); else CloseHandle(hin);
	return rc;
}

/* ============================ disc serial ============================ */
/* Read the PS1 disc serial (e.g. "SLUS-00214") from a CHD by parsing SYSTEM.CNF.
 * Track 1 (data) starts at CHD frame 0, so logical block N == CHD frame N. */

static int chd_userdata(chd_file *chd, unsigned char *hbuf, unsigned sph,
                        unsigned *cur, unsigned lba, int doff, unsigned char *out2048)
{
	unsigned hunk = lba / sph, fih = lba % sph;
	if (hunk != *cur) { if (chd_read(chd, hunk, hbuf) != CHDERR_NONE) return 0; *cur = hunk; }
	memcpy(out2048, hbuf + fih * CHD_FRM + doff, 2048);
	return 1;
}

/* out must hold >=16 bytes. Returns 0 on success (out filled), -1 otherwise. */
int xbox_chd_serial(const char *chd_path, char *out)
{
	HANDLE hin;
	core_file cf;
	chd_file *chd = 0;
	const chd_header *hdr;
	unsigned char *hbuf = 0, sec[2048], dir[2048];
	unsigned sph, cur = 0xffffffff, rootlba, rootsz, cnflba = 0, nsec, s2;
	int doff = 24, rc = -1, i;

	out[0] = 0;
	hin = CreateFile(chd_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (hin == INVALID_HANDLE_VALUE) return -1;
	cf.argp = hin; cf.fsize = cf_size; cf.fread = cf_read; cf.fclose = cf_close; cf.fseek = cf_seek;
	if (chd_open_core_file(&cf, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE) { CloseHandle(hin); return -1; }
	hdr = chd_get_header(chd); sph = hdr->hunkbytes / CHD_FRM;
	if (!sph) goto done;
	hbuf = (unsigned char *)malloc(hdr->hunkbytes);
	if (!hbuf) goto done;

	/* detect the user-data offset within the 2352 frame at LBA 16 (PVD):
	 * Mode2/Form1 = 24, Mode1 = 16 (confirmed by the "CD001" magic). */
	{
		unsigned hunk = 16 / sph, fih = 16 % sph; unsigned char *f;
		if (chd_read(chd, hunk, hbuf) != CHDERR_NONE) goto done;
		cur = hunk; f = hbuf + fih * CHD_FRM;
		if (f[25]=='C'&&f[26]=='D'&&f[27]=='0'&&f[28]=='0'&&f[29]=='1') doff = 24;
		else if (f[17]=='C'&&f[18]=='D'&&f[19]=='0'&&f[20]=='0'&&f[21]=='1') doff = 16;
		else goto done;
	}
	if (!chd_userdata(chd, hbuf, sph, &cur, 16, doff, sec)) goto done;   /* PVD */
	rootlba = sec[158] | (sec[159]<<8) | (sec[160]<<16) | ((unsigned)sec[161]<<24);
	rootsz  = sec[166] | (sec[167]<<8) | (sec[168]<<16) | ((unsigned)sec[169]<<24);
	nsec = (rootsz + 2047) / 2048;

	for (s2 = 0; s2 < nsec && !cnflba; s2++) {                            /* scan root dir */
		unsigned off = 0;
		if (!chd_userdata(chd, hbuf, sph, &cur, rootlba + s2, doff, dir)) goto done;
		while (off < 2048) {
			unsigned len = dir[off];
			if (!len) break;
			if (dir[off+32] >= 10) {
				const char *nm = (const char *)&dir[off+33];
				if (nm[0]=='S'&&nm[1]=='Y'&&nm[2]=='S'&&nm[3]=='T'&&nm[4]=='E'&&nm[5]=='M') {
					cnflba = dir[off+2] | (dir[off+3]<<8) | (dir[off+4]<<16) | ((unsigned)dir[off+5]<<24);
					break;
				}
			}
			off += len;
		}
	}
	if (!cnflba) goto done;
	if (!chd_userdata(chd, hbuf, sph, &cur, cnflba, doff, sec)) goto done; /* SYSTEM.CNF */
	sec[2047] = 0;
	{
		char *c = 0;
		for (i = 0; i < 2042; i++)
			if (sec[i]=='c'&&sec[i+1]=='d'&&sec[i+2]=='r'&&sec[i+3]=='o'&&sec[i+4]=='m'&&sec[i+5]==':')
				{ c = (char *)&sec[i+6]; break; }
		if (!c) goto done;
		while (*c == '\\' || *c == '/') c++;
		{
			char raw[24]; int o = 0, L = 0, k = 0, j;
			for (; *c && *c != ';' && *c != '\r' && *c != '\n' && o < 23; c++) {
				char ch = *c;
				if (ch>='a'&&ch<='z') ch -= 32;
				if ((ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')) raw[o++] = ch;
			}
			raw[o] = 0;
			while (raw[L] && !(raw[L]>='0'&&raw[L]<='9')) L++;   /* letters | digits */
			for (j = 0; j < L; j++) out[k++] = raw[j];
			out[k++] = '-';
			for (j = L; raw[j]; j++) out[k++] = raw[j];
			out[k] = 0;
		}
	}
	rc = (out[0] && out[1]) ? 0 : -1;

done:
	if (hbuf) free(hbuf);
	if (chd) chd_close(chd); else CloseHandle(hin);
	return rc;
}

/* ---- disc serial from a RAW image (.bin/.img/.iso, + .cue indirection) ---- */
/* parse "BOOT = cdrom:\SLUS_002.14;1" in a SYSTEM.CNF buffer -> "SLUS-00214" */
static void cnf_to_serial(const unsigned char *cnf, char *out)
{
	const char *c = 0; int i;
	out[0] = 0;
	for (i = 0; i < 2042; i++)
		if (cnf[i]=='c'&&cnf[i+1]=='d'&&cnf[i+2]=='r'&&cnf[i+3]=='o'&&cnf[i+4]=='m'&&cnf[i+5]==':')
			{ c = (const char *)&cnf[i+6]; break; }
	if (!c) return;
	while (*c == '\\' || *c == '/') c++;
	{
		char raw[24]; int o = 0, ln = 0, k = 0, j;
		for (; *c && *c != ';' && *c != '\r' && *c != '\n' && o < 23; c++) {
			char ch = *c; if (ch >= 'a' && ch <= 'z') ch -= 32;
			if ((ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')) raw[o++] = ch;
		}
		raw[o] = 0;
		while (raw[ln] && !(raw[ln] >= '0' && raw[ln] <= '9')) ln++;
		for (j = 0; j < ln; j++) out[k++] = raw[j];
		out[k++] = '-';
		for (j = ln; raw[j]; j++) out[k++] = raw[j];
		out[k] = 0;
	}
}

static int raw_userdata(HANDLE f, int secsz, int doff, unsigned lba, unsigned char *out)
{
	DWORD got = 0; LONG hi = 0;
	unsigned __int64 ofs = (unsigned __int64)lba * secsz + doff;
	LONG lo = (LONG)(ofs & 0xffffffff); hi = (LONG)(ofs >> 32);
	SetFilePointer(f, lo, &hi, FILE_BEGIN);
	if (!ReadFile(f, out, 2048, &got, NULL) || got != 2048) return 0;
	return 1;
}

/* Disc serial for any supported image. out >= 16 bytes. Returns 0 on success. */
int xbox_disc_serial(const char *path, char *out)
{
	int L = 0, secsz = 0, doff = 0, i, rc = -1;
	const char *target = path; char binpath[260];
	HANDLE f;
	unsigned char sec[2048], dir[2048];
	unsigned rootlba, rootsz, cnflba = 0, nsec, s2;

	out[0] = 0;
	while (path[L]) L++;
	if (L >= 4 && (path[L-3]|32)=='c' && (path[L-2]|32)=='h' && (path[L-1]|32)=='d')
		return xbox_chd_serial(path, out);

	if (L >= 4 && (path[L-3]|32)=='c' && (path[L-2]|32)=='u' && (path[L-1]|32)=='e') {
		HANDLE cf = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		char cb[1024]; DWORD got = 0; char *q, *a, *b2;
		if (cf == INVALID_HANDLE_VALUE) return -1;
		ReadFile(cf, cb, sizeof(cb) - 1, &got, NULL); CloseHandle(cf); cb[got] = 0;
		q = strstr(cb, "FILE"); if (!q) return -1;
		a = strchr(q, '"'); if (!a) return -1; a++;
		b2 = strchr(a, '"'); if (!b2) return -1; *b2 = 0;
		{ int d = L; while (d > 0 && path[d-1] != '\\' && path[d-1] != '/') d--;
		  int j; for (j = 0; j < d; j++) binpath[j] = path[j]; binpath[d] = 0;
		  { int k = d, m = 0; while (a[m] && k < 259) binpath[k++] = a[m++]; binpath[k] = 0; } }
		target = binpath;
	}

	f = CreateFile(target, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (f == INVALID_HANDLE_VALUE) return -1;
	{	/* detect sector size + data offset via the "CD001" magic at LBA 16 */
		static const int cs[4] = { 2048, 2352, 2352, 2336 }, co[4] = { 0, 16, 24, 8 };
		unsigned char b[2352];
		for (i = 0; i < 4; i++) {
			DWORD got = 0; LONG hi = 0; unsigned __int64 o = (unsigned __int64)16 * cs[i];
			LONG lo = (LONG)(o & 0xffffffff); hi = (LONG)(o >> 32);
			SetFilePointer(f, lo, &hi, FILE_BEGIN);
			if (!ReadFile(f, b, cs[i], &got, NULL) || got != (DWORD)cs[i]) continue;
			if (b[co[i]+1]=='C'&&b[co[i]+2]=='D'&&b[co[i]+3]=='0'&&b[co[i]+4]=='0'&&b[co[i]+5]=='1')
				{ secsz = cs[i]; doff = co[i]; break; }
		}
	}
	if (!secsz) goto rdone;
	if (!raw_userdata(f, secsz, doff, 16, sec)) goto rdone;
	rootlba = sec[158] | (sec[159]<<8) | (sec[160]<<16) | ((unsigned)sec[161]<<24);
	rootsz  = sec[166] | (sec[167]<<8) | (sec[168]<<16) | ((unsigned)sec[169]<<24);
	nsec = (rootsz + 2047) / 2048;
	for (s2 = 0; s2 < nsec && !cnflba; s2++) {
		unsigned off = 0;
		if (!raw_userdata(f, secsz, doff, rootlba + s2, dir)) goto rdone;
		while (off < 2048) {
			unsigned len = dir[off];
			if (!len) break;
			if (dir[off+32] >= 10) {
				const char *nm = (const char *)&dir[off+33];
				if (nm[0]=='S'&&nm[1]=='Y'&&nm[2]=='S'&&nm[3]=='T'&&nm[4]=='E'&&nm[5]=='M') {
					cnflba = dir[off+2] | (dir[off+3]<<8) | (dir[off+4]<<16) | ((unsigned)dir[off+5]<<24);
					break;
				}
			}
			off += len;
		}
	}
	if (!cnflba) goto rdone;
	if (!raw_userdata(f, secsz, doff, cnflba, sec)) goto rdone;
	sec[2047] = 0;
	cnf_to_serial(sec, out);
	rc = (out[0] && out[1]) ? 0 : -1;
rdone:
	CloseHandle(f);
	return rc;
}

/* ============================ slot manager ============================ */
/* X:/Y:/Z: utility partitions = three ~750MB "cartridge slots". A preloaded CHD
 * lives in a slot as ps1game.bin/.cue + a ps1slot.id marker (the disc serial).
 * Resolve = quick-boot if this serial is already in a slot, else extract into an
 * empty slot, else evict the least-recently-used (oldest marker) slot. */
#define NSLOT 3
static const char *const g_slot_drv[NSLOT] = { "X:", "Y:", "Z:" };

static int xc_exists(const char *p) { return GetFileAttributes(p) != 0xFFFFFFFF; }
static void xc_slotpath(int i, const char *leaf, char *out) { sprintf(out, "%s\\%s", g_slot_drv[i], leaf); }

static int xc_drive_ok(int i) { char d[8]; sprintf(d, "%s\\", g_slot_drv[i]); return xc_exists(d); }

static int xc_slot_ready(int i)
{
	char p[160];
	xc_slotpath(i, "ps1game.cue", p); if (!xc_exists(p)) return 0;
	xc_slotpath(i, "ps1game.bin", p); if (!xc_exists(p)) return 0;
	xc_slotpath(i, "ps1slot.id",  p); return xc_exists(p);
}

static int xc_slot_holds(int i, const char *key)
{
	char mp[160], buf[80]; HANDLE h; DWORD got = 0;
	xc_slotpath(i, "ps1slot.id", mp);
	h = CreateFile(mp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return 0;
	ReadFile(h, buf, sizeof(buf) - 1, &got, NULL); CloseHandle(h); buf[got] = 0;
	while (got && (buf[got-1]=='\r' || buf[got-1]=='\n' || buf[got-1]==' ')) buf[--got] = 0;
	return strcmp(buf, key) == 0;
}

static void xc_slot_mark(int i, const char *key)        /* write marker (also = newest LRU) */
{
	char mp[160]; HANDLE h; DWORD wr = 0;
	xc_slotpath(i, "ps1slot.id", mp);
	h = CreateFile(mp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) return;
	WriteFile(h, key, (DWORD)strlen(key), &wr, NULL); CloseHandle(h);
}

static unsigned __int64 xc_slot_age(int i)              /* marker last-write time as u64 */
{
	char mp[160]; HANDLE h; FILETIME ft; ULARGE_INTEGER u;
	xc_slotpath(i, "ps1slot.id", mp);
	h = CreateFile(mp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return 0;
	if (!GetFileTime(h, NULL, NULL, &ft)) { CloseHandle(h); return 0; }
	CloseHandle(h);
	u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
	return u.QuadPart;
}

/* Returns the .cue to boot (extracting if needed), or NULL if no slot usable. */
const char *xbox_chd_resolve_slot(const char *chd_path)
{
	static char cue[160];
	char key[64], bin[160];
	int i, target = -1, any = 0;

	if (xbox_chd_serial(chd_path, key) != 0 || !key[0]) {   /* fall back to filename key */
		const char *bn = chd_path, *p; int n = 0;
		for (p = chd_path; *p; p++) if (*p=='\\' || *p=='/') bn = p + 1;
		while (bn[n] && n < 63) { key[n] = bn[n]; n++; } key[n] = 0;
	}

	for (i = 0; i < NSLOT; i++) {                            /* already extracted? */
		if (!xc_drive_ok(i)) continue;
		any = 1;
		if (xc_slot_ready(i) && xc_slot_holds(i, key)) {
			xc_slot_mark(i, key);                           /* refresh LRU */
			xc_slotpath(i, "ps1game.cue", cue);
			return cue;
		}
	}
	if (!any) return 0;

	{                                                       /* pick empty, else LRU */
		unsigned __int64 oldest = ~(unsigned __int64)0;
		for (i = 0; i < NSLOT; i++) {
			if (!xc_drive_ok(i)) continue;
			if (!xc_slot_ready(i)) { target = i; break; }
			{ unsigned __int64 a = xc_slot_age(i); if (a < oldest) { oldest = a; target = i; } }
		}
	}
	if (target < 0) return 0;

	xc_slotpath(target, "ps1game.bin", bin);
	xc_slotpath(target, "ps1game.cue", cue);
	if (xbox_chd_extract(chd_path, bin, cue) != 0) return 0;
	xc_slot_mark(target, key);
	return cue;
}
