/*
 * xbox_mcd.c - persistent PS1 memory card for the Xbox build.
 *
 * sio.c keeps the card image in Mcd1Data (128KB) and writes changes back via
 * SaveMcd(Config.Mcd1, ...).  On the Xbox build sio.c's file I/O is routed
 * through xbox_file.c (Win32 CreateFile/ReadFile/WriteFile) by the force-
 * included xbox_fileio.h, so SaveMcd persists to a real file.  This module:
 *   - loads that file into Mcd1Data at boot (or formats a fresh card if it
 *     doesn't exist yet, written once via fwrite -- no CreateMcd fputc storm),
 *   - selects slot 1 present / slot 2 unplugged (matches DuckStation; required
 *     by Test Drive Off-Road's boot card scan), and
 *   - points Config.Mcd1 at the file so SaveMcd persists subsequent writes.
 *
 * Card path = the title's persistent data partition (T:\), which the kernel
 * maps for us given the XBE's title id (see imagebld /TESTID in the vcxproj).
 *
 * Force-included with xbox_fileio.h + the lightning compat header; compiled
 * only into the Xbox vcxproj (the PC build does its own card setup in
 * pc_frontend.c).
 */
#include <stdio.h>
#include <string.h>
#include "psxcommon.h"     /* Config, SysPrintf */

#define MCD_SZ (128 * 1024)

extern char Mcd1Data[];
extern unsigned char McdDisable[2], McdFlag[2];

/* Build a freshly-formatted raw .mcd image in memory. Byte-for-byte the same
 * layout sio.c's CreateMcd writes (header frame + 15 free directory frames +
 * 20 broken-sector frames + zero data area), but in one pass so we can write
 * it with a single fwrite instead of 128K one-byte fputc/WriteFile calls. */
static void format_card(char *d)
{
	int i, j, p;
	memset(d, 0, MCD_SZ);
	d[0] = 'M'; d[1] = 'C'; d[127] = 0x0e;   /* frame 0: header + checksum */
	p = 128;
	for (i = 0; i < 15; i++) {                /* directory: 15 free blocks */
		d[p++] = 0xa0;
		for (j = 0; j < 7; j++) d[p++] = 0x00;
		d[p++] = 0xff; d[p++] = 0xff;
		for (j = 0; j < 117; j++) d[p++] = 0x00;
		d[p++] = 0xa0;
	}
	for (i = 0; i < 20; i++) {                /* broken-sector list: none */
		d[p++] = 0xff; d[p++] = 0xff; d[p++] = 0xff; d[p++] = 0xff;
		for (j = 0; j < 4; j++) d[p++] = 0x00;
		d[p++] = 0xff; d[p++] = 0xff;
		for (j = 0; j < 118; j++) d[p++] = 0x00;
	}
	/* remainder (save-data blocks) already zeroed */
}

void xbox_mcd_init(const char *path)
{
	FILE *f;
	int loaded = 0;

	f = fopen(path, "rb");                    /* -> xbox_fopen (Win32) */
	if (f) {
		if (fread(Mcd1Data, 1, MCD_SZ, f) == MCD_SZ)
			loaded = 1;
		fclose(f);
	}
	if (!loaded) {
		format_card(Mcd1Data);
		f = fopen(path, "wb");
		if (f) { fwrite(Mcd1Data, 1, MCD_SZ, f); fclose(f); }
	}

	McdDisable[0] = 0;                        /* slot 1: our card present  */
	McdDisable[1] = 1;                        /* slot 2: unplugged         */
	McdFlag[0] |= 8;                          /* "new card" until first read */

	strncpy(Config.Mcd1, path, sizeof(Config.Mcd1) - 1);
	Config.Mcd1[sizeof(Config.Mcd1) - 1] = 0;  /* SaveMcd writes here */
	Config.Mcd2[0] = 0;

	SysPrintf("[mcd] T-card '%s' %s (slot2 off)\n",
	          path, loaded ? "loaded" : "created");
}
