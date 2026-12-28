/*
 * xbox_mcd.c - persistent PS1 memory cards for the Xbox build.
 *
 * sio.c keeps the card images in Mcd1Data / Mcd2Data (128KB each) and writes
 * changes back via SaveMcd(Config.Mcd1 / Config.Mcd2, ...).  On the Xbox build
 * sio.c's file I/O is routed through xbox_file.c (Win32 CreateFile/ReadFile/
 * WriteFile) by the force-included xbox_fileio.h, so SaveMcd persists to a real
 * file.  This module:
 *   - loads each file at boot (or formats a fresh card if it doesn't exist yet,
 *     written once via fwrite -- no CreateMcd fputc storm),
 *   - marks both slots present, and
 *   - points Config.Mcd1 / Config.Mcd2 at the files so SaveMcd persists
 *     subsequent writes.
 *
 * The files are mcd1.mcd and mcd2.mcd in a "memcards" folder beside
 * default.xbe (xbox_paths_memcard picks the folder). Nothing is kept in the
 * title save areas on the system partition.
 *
 * Force-included with xbox_fileio.h + the lightning compat header; compiled
 * only into the Xbox vcxproj (the PC build does its own card setup in
 * pc_frontend.c).
 */
#include <stdio.h>
#include <string.h>
#include "psxcommon.h"     /* Config, SysPrintf */

#define MCD_SZ (128 * 1024)

extern char Mcd1Data[], Mcd2Data[];
extern unsigned char McdDisable[2], McdFlag[2];
extern void xbox_paths_memcard(int slot, char *out);   /* xbox_paths.c */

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

static void load_slot(int slot, char *data, char *cfg, size_t cfg_size)
{
	char path[160];
	FILE *f;
	int loaded = 0;

	xbox_paths_memcard(slot, path);
	f = fopen(path, "rb");                    /* -> xbox_fopen (Win32) */
	if (f) {
		if (fread(data, 1, MCD_SZ, f) == MCD_SZ)
			loaded = 1;
		fclose(f);
	}
	if (!loaded) {
		format_card(data);
		f = fopen(path, "wb");
		if (f) { fwrite(data, 1, MCD_SZ, f); fclose(f); }
	}

	McdDisable[slot - 1] = 0;                 /* card present */
	McdFlag[slot - 1] |= 8;                   /* "new card" until first read */
	strncpy(cfg, path, cfg_size - 1);
	cfg[cfg_size - 1] = 0;                    /* SaveMcd writes here */

	SysPrintf("[mcd] slot %d '%s' %s\n", slot, path, loaded ? "loaded" : "created");
}

void xbox_mcd_init(void)
{
	load_slot(1, Mcd1Data, Config.Mcd1, sizeof(Config.Mcd1));
	load_slot(2, Mcd2Data, Config.Mcd2, sizeof(Config.Mcd2));
}
