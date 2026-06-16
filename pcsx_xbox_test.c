/*
 * Xbox PCSX boot test: brings up the full libpcsxcore + Lightrec stack with
 * HLE BIOS, drops a tiny MIPS program into RAM that stores 42 to RAM[0x100],
 * and runs it through psxCpu->Execute. Returns 1 if the store landed (i.e. the
 * full PCSX path recompiled + executed PS1 code on the console).
 */
#include <stdlib.h>
#include <string.h>

#include "psxcommon.h"
#include "r3000a.h"

int run_pcsx_boot_test(void)
{
	u32 *ram;

	Config.HLE = 1;
	Config.Cpu = CPU_DYNAREC;
	Config.PsxType = PSX_TYPE_NTSC;
	Config.PsxRegion = PSX_REGION_US;
	Config.cycle_multiplier = 100;

	if (psxInit() != 0)
		return 0;
	psxReset();

	/* addiu $v0,$0,42 ; sw $v0,0x100($0) ; beq self ; nop */
	ram = (u32 *)psxRegs.ptrs.psxM;
	ram[0] = 0x2402002A;
	ram[1] = 0xAC020100;
	ram[2] = 0x1000FFFF;
	ram[3] = 0x00000000;
	ram[0x100 / 4] = 0;

	psxRegs.pc = 0x00000000;
	psxRegs.stop = 0;

	/* EmuUpdate stub sets psxRegs.stop at the first vblank, so this returns. */
	psxCpu->Execute(&psxRegs);

	return ((u32 *)psxRegs.ptrs.psxM)[0x100 / 4] == 42;
}
