# GUI Settings Map — pcsx-rearmed config + Xbox port status

Maps every standard pcsx-rearmed setting to a GUI control type, its menu group, and
**whether our Xbox port actually honors it** (so we don't build UI for dead knobs).

Status key:
- **OK** — wired and functional on our build
- **STUB** — present in config but not honored (no-op / forced value)
- **PART** — partially wired
- **N/A** — plugin-specific to gpu_unai; our DX8 renderer has its own equivalent
- **CHK** — needs a runtime check to confirm

---

## System
| Setting | Control | Status | Notes |
|---|---|---|---|
| `Cpu` (Dynarec/Interpreter) | dropdown | **OK** | both compiled; Interpreter is the per-game lever for Ape-type timing |
| `PsxType` (NTSC/PAL) | dropdown | **OK** | set at boot, core honors |
| `PsxRegion` (US/JP/EU) | dropdown | **OK** | |
| `PsxAuto` (auto region) | toggle | **CHK** | set, but we force NTSC/US at boot |
| `HLE` (HLE vs real BIOS) | toggle | **OK** | real SCPH BIOS for games; HLE path exists |
| `SlowBoot` (0/1/2) | dropdown | **OK** | |

## Video / GPU
| Setting | Control | Status | Notes |
|---|---|---|---|
| Scaling / filtering / dithering / lighting | — | **N/A** | gpu_unai-only; **our DX8 renderer is separate** — these become *our* settings to define |
| Frameskip | slider | **STUB** | forced off everywhere (`gpu.frameskip.active=0; frame_ready=1`) |
| 24bpp MDEC FMV | — | **STUB** | vout returns early on `RGB24` ("24bpp FMV not handled yet") — FMV decodes but isn't shown |
| `Mdec` (FMV decode) | toggle | **PART** | decode runs; 16bpp shows, 24bpp display stubbed |

## Audio (`spu_config.*`)
| Setting | Control | Status | Notes |
|---|---|---|---|
| `iVolume` | slider | **OK** | real dfsound |
| `iUseReverb` | toggle | **OK** | |
| `iUseInterpolation` (0–3) | dropdown | **OK** | none/simple/gaussian/cubic |
| `iXAPitch` | toggle | **OK** | |
| `iTempo` | toggle | **OK** | |
| `iUseThread` | toggle | **STUB** | forced 0 (synchronous SPU on the emu thread) |
| `Xa` (XA-ADPCM audio) | toggle | **OK** | `SPU_playADPCMchannel` wired |
| `Cdda` (CD-DA audio) | toggle | **OK** | `SPU_playCDDAchannel` wired |

## CD / Media
| Setting | Control | Status | Notes |
|---|---|---|---|
| `TurboCD` | toggle | **CHK** | core cdrom.c reads it; likely OK |
| `CHD_Precache` | toggle | **OK*** | works for CHD images; our discs are .bin/.cue so usually N/A |
| Compressed disc (.Z / gz) | — | **STUB** | `gz*`/`inflate*` stubbed in pcsx_stubs.c |

## Memory Cards
| Setting | Control | Status | Notes |
|---|---|---|---|
| `Mcd1` (slot 1) | path/toggle | **PART** | `xbox_mcd.c` wires slot 1 to a card file (present); per-game wiring |
| `Mcd2` (slot 2) | path/toggle | **STUB** | forced unplugged (`McdDisable[1]=1`) |

## Timing & Compatibility (advanced)
| Setting | Control | Status | Notes |
|---|---|---|---|
| `cycle_multiplier` (100=1.0×) | slider | **OK** | we force 100 at boot; core default is **175** (deliberate divergence) |
| `cycle_multiplier_override` | — | **STUB** | per-game DB not applied (we don't compile database.c) |
| `gpu_timing_override` | — | **STUB** | same (DB not applied) |
| `GpuListWalking` (auto/off/on) | dropdown | **OK** | set by our `Apply_Hacks_Cdrom` |
| `gpu_slow_list_walking` (hack) | toggle | **OK** | per-game slow-list (Crash Bash et al) replicated |
| `FractionalFramerate` (49.75/59.81) | toggle | **CHK** | psxcounters reads it; should work |
| `AlternativeFlip` | toggle | **CHK** | |
| `icache_emulation` | toggle | **CHK** | lightrec-dependent |
| `DisableStalls` (GTE stalls) | toggle | **CHK** | lightrec has limited GTE stall support |
| `PreciseExceptions` | toggle | **CHK** | lightrec-dependent |
| **All other `Config.hacks.*`** | — | **STUB** | only `gpu_slow_list_walking` + `dualshock_init_analog` are wired |

## Input
| Setting | Control | Status | Notes |
|---|---|---|---|
| `dualshock_init_analog` | toggle | **OK** | analog-from-boot (Ape needs it) |
| Pad mapping | remap UI | **OK** | `xbox_input.c` (fixed mapping now; remap UI is new work) |
| Multitap | toggle | **STUB** | single pad only |

## Xbox-specific additions (new — our settings)
| Setting | Control | Notes |
|---|---|---|
| Memory mode (64MB / 128MB) | dropdown | drives texture/paletted pool sizing |
| Master clock (wall-clock limiter on/off) | toggle | the timing we locked in |
| Per-game CPU (Dynarec / Interpreter) | dropdown | Interpreter for timing-sensitive titles |
| Paletted texture cache (on/off) | toggle | + the diag overlay (FPS/PMS/MIS corner) |
| Overscan / display nudge | sliders | |
| Diag overlay | toggle | |

---

## Headline takeaways for the GUI
1. **Most "video" settings are ours to define** — the core has almost no GPU config; gpu_unai's knobs don't apply to the DX8 renderer.
2. **The per-game DB is not wired** (no database.c) — so `cycle_multiplier_override`, `gpu_timing_override`, and most `hacks` are dead. If we want per-game compat, that's a deliberate "wire the DB" task.
3. **Frameskip, multitap, slot-2 card, 24bpp FMV, async SPU, compressed discs** are stubbed/forced — either hide them or implement before exposing.
4. The **CPU dropdown is the most valuable functional toggle** we already have (Dynarec vs Interpreter per game).
