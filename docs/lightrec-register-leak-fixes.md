# lightrec: two emitter register leaks → allocator exhaustion → silently corrupt code on x86-32

**Date:** 2026-07-02
**Component:** lightrec (GNU Lightning based PS1 dynarec used by PCSX-ReARMed)
**Affected files:** `emitter.c` (`rec_load_direct`, `rec_mtc0`)
**Upstream status:** both bugs verified still present in `pcercuei/lightrec` master as of 2026-07-02
(`rec_load_direct` still guards the early free with `c.i.rs != c.i.rt`; `rec_mtc0` still never frees
`tmp`/`tmp2`). PCSX-ReARMed vendors lightrec as the `deps/lightrec` submodule, so the correct
upstream target is **github.com/pcercuei/lightrec** (with a heads-up issue to notaz/pcsx_rearmed
and libretro/pcsx_rearmed if desired).

---

## Executive summary

lightrec's emitter leaks native (host) registers in two code paths: the register's `used` flag is
set by an allocation that is never paired with a `lightrec_free_reg()`. A leaked register stays
unavailable for the **remainder of the block being compiled**.

On 64-bit hosts this is invisible: the allocatable pool is large enough that a few leaked slots per
block never run it dry. On **x86-32 the entire allocatable pool is 4 registers**
(`NUM_REGS = JIT_V_NUM-1 = 2`, `NUM_TEMPS = JIT_R_NUM-1 = 2`; one V is reserved for
`LIGHTREC_REG_STATE`, one R for `LIGHTREC_REG_CYCLE`). Long GTE-heavy blocks that mix `LWC2` and
`MTC0` with ordinary loads/stores leak enough slots that the allocator **exhausts**.

Exhaustion is then silently fatal: all three allocators handle failure like this:

```c
if (!nreg) {
    /* No free register, no dirty register to free. */
    pr_err("No more registers! Abandon ship!\n");
    return 0;
}
```

`0` is **not** an error sentinel — it is a valid GNU Lightning register number that is typically
already holding a live value — and none of the emitter call sites check for failure. The block
compiles successfully **into wrong machine code** that clobbers/reads whichever value lives in
register 0 at that point. No crash, no diagnostic beyond a line on stderr; the game just computes
wrong values.

### Real-world impact (how this was found)

Ape Escape (SCUS-94423) runs its in-game sections at **8fps instead of 30** on any x86-32 lightrec
build (verified on original-Xbox-targeted MSVC builds and reproducible logic-wise anywhere the
32-bit backend is used). The game is a fixed-timestep catch-up engine: it derives its per-frame
logic-step count N from Timer1/GPUSTAT readings. One of its GTE-heavy blocks
(`0x80044774`, 128+ ops of `LWC2`/`SWC2`/`SH`) compiles with **35 allocation failures**; the
corrupted code inflates the game's elapsed-time computation, N saturates at ~7 instead of 2, and
the game genuinely executes ~4× the instructions per rendered frame → 8fps at correct pacing.

The moment of compilation is directly observable: the attract-mode demo runs at 52–60fps until the
block is compiled, and collapses to 6–7fps on the next frame-rate sample.

The same title runs correctly (30fps) with:
- the PCSX-ReARMed interpreter (`Config.Cpu = CPU_INTERPRETER`),
- lightrec's own C interpreter (`LIGHTREC_INTERPRETER=1` — same opcode lists, same optimizer
  output, same cycle model, no emitted code), and
- any x86-64 lightrec build (RetroArch's PCSX-ReARMed core on PC).

That matrix pins the defect to the emitted machine code, and the leak instrumentation below pins
it to these two leaks.

---

## Bug 1 — `rec_load_direct`: LWC2 leaks its base-address register

`emitter.c`, imm≠0 path of `rec_load_direct`:

```c
if (load_delay || c.i.op == OP_LWC2)
    out_reg = REG_TEMP;
else if (c.i.rt)
    out_reg = c.i.rt;
...
rs = lightrec_alloc_reg_in(reg_cache, _jit, c.i.rs, 0);
rt = lightrec_alloc_reg_out(reg_cache, _jit, out_reg, flags);

if (...) {
    addr_reg = rs;
    imm = (s16)c.i.imm;
} else {
    jit_addi(rt, rs, (s16)c.i.imm);
    addr_reg = rt;
    imm = 0;

    if (c.i.rs != c.i.rt)                 /* <-- BUG */
        lightrec_free_reg(reg_cache, rs);
}
```

The guard `c.i.rs != c.i.rt` exists so that a normal load whose source and destination are the
*same guest GPR* doesn't free the register it is about to write. But when the opcode is **LWC2**
(or a load-delay-slot load), the actual output register is **`REG_TEMP`**, not `c.i.rt` —
`c.i.rt` is a **COP2 data register number** in that encoding, a different register file entirely.

So for any `LWC2 gteN, imm(rM)` where **N == M** and imm ≠ 0, the numeric comparison spuriously
matches and the free of `rs` is skipped. The base GPR's native register keeps `used = 1` for the
rest of the block.

This pattern is common in real GTE code, which loads consecutive vectors through the same base
register while the COP2 target register walks upward — the three leaking instructions caught live
in Ape Escape were:

| Encoding     | Instruction            | c.i.rs      | c.i.rt   |
|--------------|------------------------|-------------|----------|
| `0xc8a50004` | `LWC2 gte5, 4($a1)`    | 5 ($a1)     | 5 (gte5) |
| `0xc863000c` | `LWC2 gte3, 12($v1)`   | 3 ($v1)     | 3 (gte3) |
| `0xc9ad0004` | `LWC2 gte13, 4($t5)`   | 13 ($t5)    | 13 (gte13) |

(The sibling instruction `LWC2 gte4, 0($a1)` in the same block takes the imm==0 path and does not
leak, which is what made the leak look "random" until traced.)

Additionally, when the imm≠0 path is taken, the function epilogue

```c
lightrec_free_reg(reg_cache, addr_reg);   /* addr_reg == rt here */
lightrec_free_reg(reg_cache, rt);
```

frees `rt` twice and (without the early free) `rs` zero times — the double free is harmless, the
missing free is the leak.

### Fix

Compare against the register that is actually written:

```c
if (c.i.rs != out_reg)
    lightrec_free_reg(reg_cache, rs);
```

For normal loads `out_reg == c.i.rt`, so behavior is unchanged; for LWC2/load-delay
(`out_reg == REG_TEMP`, which can never equal a GPR index ≤ 31) `rs` is now always freed, which is
correct because `REG_TEMP` is written via `rt`, never via `rs`.

---

## Bug 2 — `rec_mtc0`: Status/Cause writes leak both scratch temporaries

`emitter.c`, `rec_mtc0`, for `c.r.rd == 12 || c.r.rd == 13` (Status/Cause):

```c
if (c.r.rd == 12 || c.r.rd == 13) {
    tmp = lightrec_alloc_reg_temp(reg_cache, _jit);
    jit_ldxi_i(tmp, LIGHTREC_REG_STATE, lightrec_offset(regs.cp0[13]));

    tmp2 = lightrec_alloc_reg_temp(reg_cache, _jit);
}
...                                        /* software-interrupt / IRQ-unmask checks */
lightrec_free_reg(reg_cache, rt);          /* rt IS freed */

if (c.r.rd == 12 || c.r.rd == 13) {
    to_end = jit_beqi(tmp, 0);
    ...
    jit_patch(to_end);
}                                          /* tmp, tmp2 NEVER freed */
```

`rt` is freed; `tmp` and `tmp2` are not, on any path. Every inlined `MTC0` to Status or Cause
(exception epilogues, `ExitCriticalSection`-style sequences — i.e. everywhere, constantly) leaks
**two** of the four x86-32 slots for the rest of its block.

When `rd == 12/13` *with* a delay slot the function ends in `lightrec_emit_eob()`, which papers
over the leak at end-of-block; when the op has the `no_ds` flag the block continues compiling with
the pool reduced by two.

### Fix

```c
    jit_patch(to_end);

    lightrec_free_reg(reg_cache, tmp);
    lightrec_free_reg(reg_cache, tmp2);
}
```

---

## Why 64-bit builds don't notice

The regcache pool is derived from GNU Lightning's per-arch register counts:

| Arch    | `JIT_V_NUM` | `JIT_R_NUM` | allocatable (`V-1 + R-1`) |
|---------|-------------|-------------|----------------------------|
| x86-32  | 3           | 3           | **4**                      |
| x86-64  | ~6+         | ~4          | ~8–9                       |

Leaked slots are reclaimed at end-of-block (`lightrec_regcache_reset`) and at branch/call
boundaries (`lightrec_free_regs`), so a leak only matters *within* one block's compilation. With
8–9 slots, a block needs to hoard several leaks before an allocation fails; with 4 slots a single
LWC2 leak (or one MTC0 = two leaks) followed by a store that needs
`rs + tmp + tmp2 + value + LUT-zero` simultaneously is already fatal.

This also explains why the bug class has survived upstream: the mainstream desktop builds
(RetroArch Windows/Linux x86-64) can run the exact same source over the same game without a single
allocation failure.

## Diagnostic note: the failure is silent in practice

"No more registers! Abandon ship!" goes to **stderr** and nothing marks the resulting block as
bad. Front-ends that capture stdout only (or discard console output entirely — every packaged
RetroArch/console build) will never surface it. Making the failure fatal-or-fallback (e.g. abort
the block's compilation and let it run via lightrec's interpreter, or at minimum propagate an
error) would be a worthwhile upstream hardening, since any *future* pressure bug turns into
silently-wrong code on 32-bit hosts. (Our port initially prototyped exactly that fallback to prove
causation, then removed it in favor of the real fixes below so that a slow game can never mask a
codegen defect.)

---

## Reproduction

- **Game:** Ape Escape (USA), SCUS-94423, x86-32 lightrec build, default settings.
- **Hands-free:** boot the disc and wait through the attract sequence (~75 s of emulated time,
  no input). The in-engine attract demo drops from ~30fps (correct) to 6–8fps the moment block
  `0x80044774` is compiled; stderr shows a burst of 35 × "No more registers! Abandon ship!".
- With both fixes applied: zero allocation failures over the same run, attract demo and gameplay
  hold a locked 30fps @ 60 VPS, and a per-op post-emit scan of the regcache (`used` flags between
  opcodes) reports zero leaked registers for the entire run. Before the fixes the same scan
  reported leaks on every `LWC2 gteN, imm(rN)` (N==M) and every inlined Status/Cause `MTC0`.

## How it was isolated (method, for the curious)

1. **CPU-core matrix** — PCSX interpreter: 30fps; `LIGHTREC_INTERPRETER=1` (lightrec's C
   interpreter over the same optimizer output and cycle model): 30fps; JIT: 8fps ⇒ defect is in
   emitted machine code only, not in cycle accounting, block analysis, or the integration glue.
2. **Instruction accounting** — a per-vblank instruction counter showed the game executes ~933K
   instr/frame (interpreter, 30fps) vs ~4.2M instr/frame (JIT, 8fps): the game *genuinely does
   more work* under the JIT, i.e. some computed value is wrong, rather than time being
   mischarged.
3. **Deterministic state-hash streams** — per-vblank hashes of GPR/CP0/CP2/RAM in JIT vs
   lightrec-interpreter runs diverge in GPR while cycle/PC still agree, confirming a wrong
   computed value.
4. **Exhaustion correlation** — logging the compiling block PC at each allocation failure showed
   all 35 failures belong to one GTE-heavy block, compiled at the exact vblank where the frame
   rate collapses.
5. **Leak detector** — scanning the regcache for stale `used` flags after every emitted opcode
   identified the two leaking emit paths and the exact instructions; an alloc/free trace around
   the leaking ops produced the unmatched-alloc proof.

---

## Patch (against pcercuei/lightrec master)

```diff
--- a/emitter.c
+++ b/emitter.c
@@ rec_load_direct @@
 	} else {
 		jit_addi(rt, rs, (s16)c.i.imm);
 		addr_reg = rt;
 		imm = 0;
 
-		if (c.i.rs != c.i.rt)
+		/* The output register is out_reg, not c.i.rt: for LWC2 (and
+		 * load-delay slots) out_reg is REG_TEMP and c.i.rt is a COP2
+		 * register number, so comparing against c.i.rt wrongly skipped
+		 * this free whenever the GPR and COP2 indices matched (e.g.
+		 * "lwc2 5, 4(a1)"), leaving rs marked used for the rest of the
+		 * block. */
+		if (c.i.rs != out_reg)
 			lightrec_free_reg(reg_cache, rs);
 	}
@@ rec_mtc0 @@
 		jit_stxi_i(offsetof(struct lightrec_state, target_cycle), LIGHTREC_REG_STATE, tmp2);
 		jit_stxi_i(offsetof(struct lightrec_state, current_cycle), LIGHTREC_REG_STATE, tmp2);
 
 
 		jit_patch(to_end);
+
+		lightrec_free_reg(reg_cache, tmp);
+		lightrec_free_reg(reg_cache, tmp2);
 	}
```

(Exact context lines may differ slightly between lightrec master and the copy vendored in
PCSX-ReARMed's `deps/lightrec`; the two hunks above are the entirety of the change.)
