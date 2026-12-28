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

void cdra_close(void)
{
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

int cdra_getStatus(struct CdrStat *stat)
{
	if (s_disc_open) {
		ISOgetStatus(stat);              /* fills Type */
		stat->Status = STATUS_ROTATING;  /* disc present, lid closed */
		return 0;
	}
	stat->Type = 0;
	stat->Status = STATUS_SHELLOPEN;     /* no disc -> shell */
	return 0;
}

int cdra_readTrack(const unsigned char *time)
{
	int result;
	XP_INC(sectors);
	XP_BEGIN(cd);
	result = s_disc_open ? ISOreadTrack(time, NULL) : -1;
	XP_END(cd);
	if (result < 0) XP_INC(cd_errors);
	return result;
}

int cdra_readCDDA(const unsigned char *time, void *buffer)
{
	int result;
	XP_INC(cdda_reads);
	XP_BEGIN(cd);
	result = s_disc_open ? ISOreadCDDA(time, buffer) : -1;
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
