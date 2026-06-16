/*
 * libpcsxcore boot harness (host). Initializes the full PCSX system with HLE
 * BIOS, drops a tiny MIPS program into RAM, and runs it via psxCpu (Lightrec).
 * Used first to harvest the link surface (Sys and plugin stubs), then to prove the
 * full PCSX path executes PS1 code.
 */
#include <stdio.h>
#include <string.h>

#include "psxcommon.h"
#include "r3000a.h"

int main(void)
{
	u32 *ram;

	Config.HLE = 1;
	Config.Cpu = CPU_DYNAREC;
	Config.PsxType = PSX_TYPE_NTSC;
	Config.PsxRegion = PSX_REGION_US;
	Config.cycle_multiplier = 100;

	printf("psxInit...\n"); fflush(stdout);
	if (psxInit() != 0) { printf("FAIL: psxInit\n"); return 1; }

	printf("psxReset...\n"); fflush(stdout);
	psxReset();

	/* tiny MIPS program in RAM:
	 *   addiu $v0, $0, 42      ; $v0 = 42
	 *   sw    $v0, 0x100($0)   ; store to RAM[0x100]
	 *   beq   $0, $0, self     ; loop
	 *   nop
	 * (Lightrec keeps regs in its own state, so we verify via a RAM store.) */
	ram = (u32 *)psxRegs.ptrs.psxM;
	ram[0] = 0x2402002A;
	ram[1] = 0xAC020100;
	ram[2] = 0x1000FFFF;
	ram[3] = 0x00000000;
	ram[0x100 / 4] = 0;       /* sentinel */

	psxRegs.pc = 0x00000000;          /* KUSEG RAM start (matches direct test) */
	psxRegs.GPR.n.v0 = 0;
	psxRegs.stop = 0;

	/* Run the full execute loop; our EmuUpdate stub sets psxRegs.stop at the
	   first vblank, so this returns after ~one frame -- by which point the
	   program (first block) has set $v0. */
	printf("execute...\n"); fflush(stdout);
	psxCpu->Execute(&psxRegs);

	{
		u32 result = ((u32 *)psxRegs.ptrs.psxM)[0x100 / 4];
		printf("RAM[0x100] = %u (expected 42)\n", result);
		return result == 42 ? 0 : 1;
	}
}
