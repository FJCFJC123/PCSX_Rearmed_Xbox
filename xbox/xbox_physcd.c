/*
 * xbox_physcd.c - SPIKE (cd-loading branch): raw physical CD/DVD access on the
 * OG Xbox drive via ATAPI/SCSI pass-through, to evaluate booting real PS1 discs
 * straight from the console's disc drive.
 *
 * Gating unknowns this spike answers ON HARDWARE (xemu can't present a PS1 disc):
 *   1. Can we open \Device\Cdrom0 from RXDK?            -> xbox_physcd_open
 *   2. Does IOCTL_SCSI_PASS_THROUGH_DIRECT work at all? -> xbox_physcd_toc/read status
 *   3. Does READ TOC (0x43) return a track list?        -> xbox_physcd_ntrk
 *   4. Does READ CD (0xBE) return a raw 2352 sector?    -> xbox_physcd_sec0/xfer
 *
 * Every step records its NTSTATUS into a global so the GUI overlay can show
 * exactly where the chain breaks (NT_SUCCESS = top bit clear; 0xC.... = error).
 * Pure diagnostic: opens read-only, reads two sectors, closes. No writes.
 *
 * Kernel structs/prototypes are declared here because RXDK's public headers
 * (XAPI) don't expose the Nt / SCSI layer -- but the kernel exports them by
 * ordinal and the project already links Io / Nt calls (see xbox_paths.c,
 * xbox_fastmem.c).
 */
#include <xtl.h>
#include <string.h>

typedef LONG NTSTATUS;
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

/* Xbox object-manager structs (ANSI names, not UNICODE; OBJECT_ATTRIBUTES has no
 * Length/SecurityDescriptor fields like Win32 does). */
typedef struct { USHORT Length, MaximumLength; CHAR *Buffer; } OBJ_STRING;
typedef struct { HANDLE RootDirectory; OBJ_STRING *ObjectName; ULONG Attributes; } OBJ_ATTR;
typedef struct { ULONG Status; ULONG Information; } IO_STATUS_BLOCK;

NTSTATUS __stdcall NtCreateFile(HANDLE *, ACCESS_MASK, OBJ_ATTR *, IO_STATUS_BLOCK *,
                                LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG);
NTSTATUS __stdcall NtClose(HANDLE);
NTSTATUS __stdcall NtDeviceIoControlFile(HANDLE, HANDLE, void *, void *, IO_STATUS_BLOCK *,
                                         ULONG, void *, ULONG, void *, ULONG);

#define FILE_OPEN                      1
#define FILE_SYNCHRONOUS_IO_NONALERT   0x20
#define OBJ_CASE_INSENSITIVE           0x40
#define IOCTL_SCSI_PASS_THROUGH_DIRECT 0x4D014
#define SCSI_IOCTL_DATA_IN             1

/* SCSI_PASS_THROUGH_DIRECT (NT-derived; default alignment -> 44 bytes on x86) */
typedef struct {
	USHORT Length;
	UCHAR  ScsiStatus;
	UCHAR  PathId;
	UCHAR  TargetId;
	UCHAR  Lun;
	UCHAR  CdbLength;
	UCHAR  SenseInfoLength;
	UCHAR  DataIn;
	ULONG  DataTransferLength;
	ULONG  TimeOutValue;
	void  *DataBuffer;
	ULONG  SenseInfoOffset;
	UCHAR  Cdb[16];
} SPTD;

/* result breadcrumbs (read by the GUI overlay; 0xEE = step not reached) */
unsigned int xbox_physcd_open = 0xEE;   /* NtCreateFile(\Device\Cdrom0) NTSTATUS */
unsigned int xbox_physcd_toc  = 0xEE;   /* READ TOC ioctl NTSTATUS              */
unsigned int xbox_physcd_ntrk = 0;      /* (first track << 8) | last track      */
unsigned int xbox_physcd_read = 0xEE;   /* READ CD ioctl NTSTATUS               */
unsigned int xbox_physcd_xfer = 0;      /* bytes the READ CD reported            */
unsigned int xbox_physcd_sec0 = 0;      /* first dword of the raw sector         */
unsigned int xbox_physcd_scsi = 0;      /* (toc ScsiStatus << 8) | read ScsiStatus */

static HANDLE open_dvd(void)
{
	HANDLE h = NULL;
	char name[] = "\\Device\\Cdrom0";
	OBJ_STRING os; OBJ_ATTR oa; IO_STATUS_BLOCK iosb; NTSTATUS s;
	os.Buffer = name; os.Length = (USHORT)(sizeof(name) - 1); os.MaximumLength = sizeof(name);
	oa.RootDirectory = NULL; oa.ObjectName = &os; oa.Attributes = OBJ_CASE_INSENSITIVE;
	s = NtCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL,
	                 0, FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT);
	xbox_physcd_open = (unsigned)s;
	return NT_SUCCESS(s) ? h : NULL;
}

static NTSTATUS scsi_in(HANDLE h, const UCHAR *cdb, int cdblen, void *buf, int buflen,
                        UCHAR *scsi_status, ULONG *xferred)
{
	SPTD p; IO_STATUS_BLOCK iosb; NTSTATUS s; int i;
	memset(&p, 0, sizeof(p));
	p.Length = sizeof(SPTD);
	p.CdbLength = (UCHAR)cdblen;
	p.DataIn = SCSI_IOCTL_DATA_IN;
	p.DataTransferLength = (ULONG)buflen;
	p.TimeOutValue = 10;
	p.DataBuffer = buf;
	for (i = 0; i < cdblen && i < 16; i++) p.Cdb[i] = cdb[i];
	s = NtDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
	                          IOCTL_SCSI_PASS_THROUGH_DIRECT,
	                          &p, sizeof(p), &p, sizeof(p));
	if (scsi_status) *scsi_status = p.ScsiStatus;
	if (xferred)     *xferred = p.DataTransferLength;
	return s;
}

/* Run once. Safe on a console with no disc (open ok, TOC/read just error out). */
void xbox_physcd_run(void)
{
	static unsigned char buf[2352];
	UCHAR cdb[12], ss_toc = 0, ss_rd = 0;
	HANDLE h;
	NTSTATUS s;
	ULONG xfer = 0;

	h = open_dvd();
	if (!h) return;

	/* READ TOC (0x43): format=TOC, MSF=0, alloc length 804 bytes */
	memset(buf, 0, sizeof(buf));
	memset(cdb, 0, sizeof(cdb));
	cdb[0] = 0x43; cdb[6] = 0x00; cdb[7] = 0x03; cdb[8] = 0x24;
	s = scsi_in(h, cdb, 10, buf, 804, &ss_toc, &xfer);
	xbox_physcd_toc = (unsigned)s;
	if (NT_SUCCESS(s))
		xbox_physcd_ntrk = ((unsigned)buf[2] << 8) | buf[3];   /* first | last track */

	/* READ CD (0xBE): LBA 16 (the ISO9660 PVD), 1 sector, raw 2352
	 * (flags 0xF8 = sync + all headers + user data + EDC/ECC). */
	memset(buf, 0, sizeof(buf));
	memset(cdb, 0, sizeof(cdb));
	cdb[0] = 0xBE; cdb[5] = 16; cdb[8] = 1; cdb[9] = 0xF8;
	s = scsi_in(h, cdb, 12, buf, 2352, &ss_rd, &xfer);
	xbox_physcd_read = (unsigned)s;
	xbox_physcd_xfer = (unsigned)xfer;
	xbox_physcd_sec0 = *(unsigned int *)&buf[0];

	xbox_physcd_scsi = ((unsigned)ss_toc << 8) | ss_rd;
	NtClose(h);
}
