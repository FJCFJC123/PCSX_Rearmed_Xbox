/*
 * xbox_cdra.c - synchronous cdra_* (disc access) layer.
 *
 * Replaces pcsx_rearmed's threaded cdrom-async.c. cdrom.c (the CD controller)
 * calls this small interface (cdrom-async.h); we serve it synchronously by
 * forwarding to cdriso.c's ISO* functions (the disc-image parser/reader).
 *
 *   no image set  -> report lid open / no disc  => BIOS shows its shell
 *   image open    -> forward TN/TD/status/read to cdriso => the game boots
 *
 * Also provides the frontend Set/GetIsoFile pair (the path to the .bin/.cue).
 */
#include "xbox_profile.h"
#include <string.h>

#include "psxcommon.h"
#include "plugins.h"          /* struct CdrStat, Set/GetIsoFile decls */
#include "cdriso.h"           /* ISO* + ISOgetBuffer */

#define STATUS_SHELLOPEN 0x10 /* cdrom.c cdr.StatP: lid open    */
#define STATUS_ROTATING  0x02 /* cdrom.c cdr.StatP: disc present */

static char s_iso_path[1024];
static int  s_disc_open;

void SetIsoFile(const char *filename)
{
	if (filename) {
		strncpy(s_iso_path, filename, sizeof(s_iso_path) - 1);
		s_iso_path[sizeof(s_iso_path) - 1] = 0;
	} else {
		s_iso_path[0] = 0;
	}
}

const char *GetIsoFile(void)
{
	return s_iso_path;
}

int  cdra_init(void)     { return ISOinit(); }
void cdra_shutdown(void) { ISOshutdown(); }

int cdra_open(void)
{
	if (s_iso_path[0] == 0) { s_disc_open = 0; return -1; }   /* no disc */
	if (ISOopen(s_iso_path) == 0) { s_disc_open = 1; return 0; }
	s_disc_open = 0;
	return -1;
}

void xbox_cdlog_flush(void);
void cdra_close(void)
{
	xbox_cdlog_flush();
	if (s_disc_open) ISOclose();
	s_disc_open = 0;
}

int cdra_getTN(unsigned char *tn)
{
	if (s_disc_open) return ISOgetTN(tn);
	tn[0] = 1; tn[1] = 1;
	return 0;
}

int cdra_getTD(int track, unsigned char *rt)
{
	if (s_disc_open) return ISOgetTD(track, rt);
	rt[0] = rt[1] = rt[2] = 0;
	return 0;
}

/* ---- disc change ---------------------------------------------------------
 * A PS1 game that spans several discs keeps running while the player opens
 * the lid, swaps the disc and closes the lid. The game sees the lid-open bit
 * in the drive status, waits for it to clear, then reads the new disc and
 * checks it is the one it asked for. Nothing else carries state across the
 * change: the game is still in memory.
 *
 * xbox_disc_change() does the same thing with image files: close the current
 * image, open the new one, and report the lid as open for LID_OPEN_CYCLES of
 * emulated time so the game notices. Call it between frames on the
 * emulation thread. Returns 0 on success; on failure the previous image is
 * reopened and -1 is returned. */
#include "r3000a.h"           /* psxRegs */
#include "cdrom.h"            /* LidInterrupt */
#include "misc.h"             /* CdromId, CdromLabel */

#define LID_OPEN_CYCLES (PSXCLK * 2u)   /* about two seconds */
static int s_lid_open;
static u32 s_lid_close_at;

static int lid_is_open(void)
{
	if (s_lid_open && (s32)(psxRegs.cycle - s_lid_close_at) >= 0)
		s_lid_open = 0;
	return s_lid_open;
}

int xbox_disc_change(const char *path)
{
	char previous[sizeof(s_iso_path)];
	int result = 0;

	if (!path || !path[0]) return -1;
	strcpy(previous, s_iso_path);

	cdra_close();
	SetIsoFile(path);
	if (cdra_open() != 0) {
		result = -1;
		SetIsoFile(previous);
		cdra_open();
	}
	/* cleared so the lid-close rescan (CheckCdrom) reads the new disc's id */
	CdromId[0] = 0;
	CdromLabel[0] = 0;

	s_lid_open = 1;
	s_lid_close_at = psxRegs.cycle + LID_OPEN_CYCLES;
	LidInterrupt();
	return result;
}

int cdra_getStatus(struct CdrStat *stat)
{
	if (lid_is_open()) {
		stat->Type = 0;
		stat->Status = STATUS_SHELLOPEN;
		return 0;
	}
	if (s_disc_open) {
		ISOgetStatus(stat);              /* fills Type */
		stat->Status = STATUS_ROTATING;  /* disc present, lid closed */
		return 0;
	}
	stat->Type = 0;
	stat->Status = STATUS_SHELLOPEN;     /* no disc -> shell */
	return 0;
}

/* ---- disc read log -------------------------------------------------------
 * Every sector read happens on the emulation thread, so a slow one freezes
 * the frame. This records how long reads take and lists the slow ones, with
 * the time split between the kernel's seek and read calls, in D:\cdlog.txt.
 * Written when the disc is closed or the emulator exits, never mid-game,
 * and only while the debug display (Xbox Settings) is switched on. */
#ifdef _XBOX
#include <xtl.h>
#include <intrin.h>
extern unsigned __int64 xbox_file_seek_ticks, xbox_file_read_ticks;
extern char CdromId[10];
#include "xbox_gui_settings.h"
#define CDLOG_SLOW   2200000u   /* 3 ms at 733 MHz */
#define CDLOG_ROWS   400
static struct { unsigned n, lba, jump, total, seek, read; unsigned char cdda; } s_slow[CDLOG_ROWS];
static unsigned s_rows, s_reads, s_prev_lba, s_bucket[6];
static unsigned __int64 s_ticks, s_t0, s_seek0, s_read0;

static void cdlog_begin(void)
{
	s_seek0 = xbox_file_seek_ticks;
	s_read0 = xbox_file_read_ticks;
	s_t0 = __rdtsc();
}
static void cdlog_end(const unsigned char *time, int cdda)
{
	unsigned __int64 dt = __rdtsc() - s_t0;
	unsigned lba = (time[0] * 60u + time[1]) * 75u + time[2];
	unsigned us = (unsigned)(dt * 3 / 2200);
	++s_reads;
	s_ticks += dt;
	++s_bucket[us < 1000 ? 0 : us < 3000 ? 1 : us < 10000 ? 2 : us < 30000 ? 3 : us < 100000 ? 4 : 5];
	if (dt >= CDLOG_SLOW && s_rows < CDLOG_ROWS) {
		s_slow[s_rows].n = s_reads;
		s_slow[s_rows].lba = lba;
		s_slow[s_rows].jump = lba - s_prev_lba;
		s_slow[s_rows].total = us;
		s_slow[s_rows].seek = (unsigned)((xbox_file_seek_ticks - s_seek0) * 3 / 2200);
		s_slow[s_rows].read = (unsigned)((xbox_file_read_ticks - s_read0) * 3 / 2200);
		s_slow[s_rows].cdda = (unsigned char)cdda;
		++s_rows;
	}
	s_prev_lba = lba;
}
static char *cdlog_num(char *o, unsigned v, int width)
{
	char t[12]; int n = 0;
	do t[n++] = (char)('0' + v % 10); while (v /= 10);
	while (width-- > n) *o++ = ' ';
	while (n) *o++ = t[--n];
	return o;
}
static char *cdlog_put(char *o, const char *s) { while (*s) *o++ = *s++; return o; }

void xbox_cdlog_flush(void)
{
	static char text[512 + CDLOG_ROWS * 64];
	static const char *const label[6] = { "under 1 ms", "1-3 ms", "3-10 ms", "10-30 ms", "30-100 ms", "over 100 ms" };
	char *o = text;
	HANDLE f;
	DWORD done;
	unsigned i;
	/* A diagnostic: only write it while the debug display is on. */
	if (!s_reads || !xbox_debug_overlay_enabled()) {
		s_rows = s_reads = 0; s_ticks = 0;
		memset(s_bucket, 0, sizeof(s_bucket));
		return;
	}
	o = cdlog_put(o, "disc "); o = cdlog_put(o, s_iso_path);
	o = cdlog_put(o, "\r\nsector reads "); o = cdlog_num(o, s_reads, 0);
	o = cdlog_put(o, ", total ms "); o = cdlog_num(o, (unsigned)(s_ticks * 3 / 2200000), 0);
	o = cdlog_put(o, "\r\n");
	for (i = 0; i < 6; i++) {
		o = cdlog_put(o, "  "); o = cdlog_put(o, label[i]); o = cdlog_put(o, ": ");
		o = cdlog_num(o, s_bucket[i], 0); o = cdlog_put(o, "\r\n");
	}
	o = cdlog_put(o, "reads of 3 ms or more (microseconds; jump is sectors from the previous read)\r\n"
	                 "  read no.     sector       jump    total     seek     read\r\n");
	for (i = 0; i < s_rows; i++) {
		o = cdlog_num(o, s_slow[i].n, 10);
		o = cdlog_num(o, s_slow[i].lba, 11);
		*o++ = ' ';
		if ((int)s_slow[i].jump < 0) { o = cdlog_put(o, "-"); o = cdlog_num(o, 0u - s_slow[i].jump, 9); }
		else o = cdlog_num(o, s_slow[i].jump, 10);
		o = cdlog_num(o, s_slow[i].total, 9);
		o = cdlog_num(o, s_slow[i].seek, 9);
		o = cdlog_num(o, s_slow[i].read, 9);
		if (s_slow[i].cdda) o = cdlog_put(o, "  audio");
		o = cdlog_put(o, "\r\n");
	}
	if (s_rows == CDLOG_ROWS) o = cdlog_put(o, "  (list full; later slow reads are only in the counts above)\r\n");
	o = cdlog_put(o, "\r\n");
	f = CreateFileA("D:\\cdlog.txt", GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f != INVALID_HANDLE_VALUE) {
		SetFilePointer(f, 0, NULL, FILE_END);
		WriteFile(f, text, (DWORD)(o - text), &done, NULL);
		CloseHandle(f);
	}
	s_rows = s_reads = 0; s_ticks = 0;
	memset(s_bucket, 0, sizeof(s_bucket));
}
#else
#define cdlog_begin() ((void)0)
#define cdlog_end(time, cdda) ((void)0)
void xbox_cdlog_flush(void) { }
#endif

int cdra_readTrack(const unsigned char *time)
{
	int result;
	XP_INC(sectors);
	XP_BEGIN(cd);
	cdlog_begin();
	result = s_disc_open ? ISOreadTrack(time, NULL) : -1;
	cdlog_end(time, 0);
	XP_END(cd);
	if (result < 0) XP_INC(cd_errors);
	return result;
}

int cdra_readCDDA(const unsigned char *time, void *buffer)
{
	int result;
	XP_INC(cdda_reads);
	XP_BEGIN(cd);
	cdlog_begin();
	result = s_disc_open ? ISOreadCDDA(time, buffer) : -1;
	cdlog_end(time, 1);
	XP_END(cd);
	if (result < 0) XP_INC(cd_errors);
	return result;
}

int cdra_readSub(const unsigned char *time, void *buffer)
{
	return s_disc_open ? ISOreadSub(time, buffer) : -1;
}

void *cdra_getBuffer(void)
{
	return (s_disc_open && ISOgetBuffer) ? ISOgetBuffer() : 0;
}

int  cdra_prefetch(unsigned char m, unsigned char s, unsigned char f, int is_cdda)
                                       { (void)m; (void)s; (void)f; (void)is_cdda; return 1; }
int  cdra_is_physical(void)            { return 0; }
int  cdra_check_eject(int *inserted)   { if (inserted) *inserted = s_disc_open; return 0; }
void cdra_stop_thread(void)            { }
void cdra_set_buf_count(int count)     { (void)count; }
int  cdra_get_buf_count(void)          { return 1; }
int  cdra_get_buf_cached_approx(void)  { return 0; }
