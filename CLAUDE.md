# ZeroPoint Fantasy Console Emulator

Fantasy console with custom PPU (graphics), APU (audio), and DEF88186 CPU.

## Status: emulator + Boot ROM done (retail and dev images); only ZPdevtools work and release engineering remain

**All new revisions must be backwards compatible with revision 19** (`System::CORE_REVISION`; v1.0.0 froze it). Before 1.0.0 the compat rule was broken on purpose three times: rev 13 (raster, broke everything before it), rev 17 (blits keep the palette bank + translucency they were *launched* with, palette banks, divide, affine/fill/line-triangle engines) and rev 19 (the reset button is an NMI, below); rev 14 cartridge save RAM, 15 the opt-in math port, 16 the opt-in scaled blit and 18 the cartridge audio ROM were additive. ROMs, movies and goldens that run on rev 19 must keep running identically.
Don't change emulation behavior; if a change truly can't avoid it, ask first. Run `tools/run_tests.sh` (all suites, ~7 min).

**Minimum requirements** (host running the emulator): 2 cores, PassMark single-thread rating of 1500.

## Architecture

### Display
- **256×256** pixels, RGBA16 (5-5-5-1) / RGBA32 (8-8-8-8)
- **Raster** (rev 13): 261 lines × **4343 cycles** = 1,133,523 = exactly 1/60 s (= `TIMER_VBLANK_PERIOD`), a pixel is ~12.8 cycles
  (pixel = `floor(cycle*340/4343)`), H-blank starts at cycle 3271. Before rev 13 a line was 340 cycles and a frame 1.3 ms.
- **Rolling Buffer**: 8 banks × 1 KiB, rotates each H-Blank. `windowStart` and
  the local scanline Y (0-255) live in an ever-growing absolute row space
  (`frameRowOffset`, bumped once per frame at the vblank-tail transition,
  *before* the raster wraps to scanline 0) rather than being reset every
  frame — a hard per-frame reset used to erase the same one-band write
  lookahead every other row gets, which made scanline 0 unreliable for
  time-critical vblank-tail writes. See `docs/display.md`.
- **Framebuffer**: $E000-$FFFF in PPU memory
- **Backends**: SDL2, Qt, Vulkan (native GPU acceleration)

### PPU (Picture Processing Unit)
- **68.011355 MHz** (master/1), 1 instruction/cycle
- **64 × 16-bit registers** (R0-R63): R59 (VBlank INT), R60 (HBlank INT), R61 (SP), R62 (PC), R63 (DP)
- **64 KiB memory**, 15 basic + 16 extended opcodes
- **Tiles**: 8×8 pixels, 256 per bank × 4 banks (1024 total, `SETTILEBANK`), 4 modes (16/32-bit, 4/8bpp)
- **Palettes**: 16-color (16-bit) / 256-color (32-bit)
- **TILEDRAW**: dispatches onto one of 8 concurrent background blit channels
  (async, ~8-cycle issue cost) when one is free and waits when all are busy; blits retire in issue order,
  so program order is z-order — see `docs/ppu.md`
  Per-blit attributes in VOC `$00FC` bits 2-5 (transparent/hflip/vflip/row clip, pushed with `$00FD` bit 4), signed x clips at the left edge, 8bpp
  tiles use the real 256-entry palette in either render mode — see `docs/ppu.md` "Tile attributes"
- **Tile-row queue** (write-ahead, port `$0350-$0366`): queues whole tilemap rows (128 cells) ahead of the beam; the hardware holds each until
  its rows are safe to write and retires queued blits only after overlapping ones. Rows are absolute (frame field `$035E`); a too-late row sets a
  sticky bit instead of tearing. `$0362` bit 0 makes `$C000-$FFFF` open bus. `docs/ppu.md`, tests `bin/test_row_queue`, `bin/test_layers`, `bin/fuzz_queue <seed0> <seed1>` (stepped vs batched, random programs + launches).
  Blits and the queue run on PPU time (`clk`, absolute cycles; `evAt` = cycle of the next event, `runEvents`): `tickMany` only advances them when an event falls
  inside a stretch, so an instruction always sees them as they are on its own cycle with nothing to settle first. A cell held on its rows (`tqHeld`) is
  released when the display moves (`revalidateHold`, each call) or on a render-mode change (`releaseHold()`: call it from any new path that changes the window).
  Tests: `bin/test_queue_timing` (exact dispatch/retire cycles, incl. the tie where a blit would finish with an older overlapping one), `bin/fuzz_queue`.
- **PPU math port** (rev 15, `$0220-$022F`, opt-in with `$0362` bit 1; off = plain memory): write A, B, ANGLE; read the 32-bit product (low word, signed and unsigned high words) and sin/cos (Q1.15, the Boot ROM's `COP #$F0/$F1` function). Combinational, no state besides the bit. `docs/ppu.md` "Math port", test `bin/test_ppu_math`.
- **PPU scaled blit** (rev 16, `$0230-$024B`, opt-in with `$0362` bit 2; off = plain memory): a 4bpp palette16 bitmap stretched / flipped into a rectangle in one launch (8.8 steps, wraps at 256 texels, row clip like the tile blitter, 8 + 1 cycle a pixel written, shares the line blitter's 4 channels). `docs/ppu.md` "Scaled blit", test `bin/test_scale_blit`.
- **PPU rev 17 accelerators** (`$0362` bit 3 = ports live; `docs/ppu.md` "Palette banks", "Divide", "Draw engines"; code `src/ppu_draw.cpp`): 8 palette banks (`$0250` PALW load target, `$0252` PALR every launch reads), each blit holds its launch-time bank (refcounted copy-on-write `PalSnap`) so per-row palette is "select, launch, select"; math-port divide `$0254-$0264` (bit 1); affine blit `$0270` (rotation, 4/8bpp + 16/32-bit direct texels, wrap/clamp), fill `$02A0` (solid/gradient), line + flat triangle `$02C0` (top-left rule) on the line blitter's 4 shared channels. GO = 2 instead of 1 **queues** a launch in the tile-row queue ring (held until its rows are writable, in order with tile rows, frame word `$035E`, late/overflow bits): how the CPU or a 3D microcode draws a rolling-window frame. Tests `bin/test_palette_banks`, `bin/test_draw17`, `bin/test_draw_queue` (mutation-checked). Mode 7 demo (spinning plane + perspective floor, PNG texture via png2zp): `ZPdevtools/examples/mode7`, `docs/sdk/mode7.md`, `tests/mode7/run.sh`; the floor is PPU microcode (`ucode/floor/gen_floor.py`), one launch per scanline, CPU ~4% busy; the same from the CPU does not fit (25 fps), rows grouped by scale do (60 fps).
- **Layers + sprites microcode** (`ZPdevtools/ucode/layers`, `docs/ppu/layers.md`): two scrolling 64x64 BG layers, per-band sprite lists (3 priorities: behind BG0 / between / above; `docs/ppu/layers.md`) and
  one standstill window layer above all (textbox/HUD spans; solid ones cull the BG under them), per-layer raster modes (per-scanline X scroll or per-column Y displacement from a table in the frame block) and a per-band palette bank (`docs/ppu/layers.md` "Palette banks") on that queue; `bin/test_layers <layers.bin>` checks whole frames against a reference and that no band goes late, even saturated.
  Demo cart: `ZPdevtools/ucode/layers/demo/build_demo.py` -> `build/demo.zpb`, run with `zeropoint_sdl` (or `dump_splash none <cart> ...` headless).
  C library for the console side: `ZPdevtools/include/zeropoint/zp_layers.h` (`docs/sdk/README.md`), example = the game template `ZPdevtools/game-template` (art as PNGs through `scripts/png2zp.py`, `docs/tools/png2zp.md`; `examples/layers-game/` builds it), tests `tests/cc/t16-t19`, `tests/layers/run.sh`, `scripts/test_png2zp.py`.

- **Text terminal** (`ZPdevtools/include/zeropoint/zp_text.h`, `docs/sdk/text.md`, `examples/terminal/`, `scripts/mkfont.py`): CPU-side grid on the layers window layer, per-cell fg+bg, cursor, ANSI escapes, scrollback; colour = font baked per pair (glyphs x pairs tiles, tiles can't be made after `RUN`); VWF = glyph records of the layers microcode text stream at proportional x (`zpt_label_*`, widths from mkfont), 48 per 8-px row, opt-in `ZPL_TEXT` (`docs/ppu/layers.md` "Text"). Tests `tests/cc/t20_text.c`, `tests/terminal/run.sh`, `scripts/test_mkfont.py`.
- **Boot ROM splash logo**: the ZEROPOINT plaque is drawn by the line blitter, one run per scanline, odd rows sliding in
  from the right and even from the left (slide-out at handoff). A display frame is 1/60 s (rev 13; the animation divisors
  `SLIDE_DIV`/`FADE_DIV` in `ZPbootROM/ppu/code/gen_mosaic.py` count frames). Interrupts nest at any instruction boundary and share `DP`, so each
  splash handler saves/restores it; the hblank handler must finish within a scanline (4343 cycles). Check with `bin/dump_splash` + `tools/test_splash.sh`.
  `zeropoint_sdl --speed` prints console speed (% of real time) each second; use `perf stat` instruction counts to A/B, wall time is noisy.

### APU (Audio Processing Unit)
- **4.250710 MHz** (master/16, CPI 2, ~2.1 MIPS), 8-bit RISC. **Fast mode** (CPU writes `APUCLK` $D8001A bit 0; reset clears it):
  master/8 = 8.5 MHz, ~4.25 MIPS, paid for with bus contention (bank $A0 window accesses +1 CPU cycle, DMA to/from it
  half rate). Test `bin/test_apu_clock`.
- **57 instruction mnemonics** (plus the `HLT` assembler shorthand) decoded from a 5-bit opcode field (30 of the 32
  encodable opcode values are dispatched in `APU::executeInstruction`; many
  opcodes further sub-decode into 2-4 mnemonics off the operand bits — e.g.
  opcode 0x09 covers LDA/STA/STA$. The remaining 2 opcode values (0x1C, 0x1F)
  halt on execution — 0x1C is also where the `HLT` assembler shorthand
  encodes to.)
- **2 general-purpose 8-bit registers (X=R0, Y=R1)**: every register operand
  is a single bit. R2-R127 are debug-only scratch slots (the 7-bit ALU result
  field can name them, `apuasm` accepts them with a loud warning); nothing can
  read them back, so they aren't registers.
  Every memory/jump operand is a compile-time literal baked in at assemble
  time (no register-indexed addressing) *except* `STRX`/`STAX`/`JMX`/`JSX`
  (opcodes 0x1D/0x1E, added for the ZPbootROM APU internal BIOS work), which
  read a runtime X/Y value as the offset or full jump target — the only way
  to do a data-driven memory sweep or a computed jump without resorting to
  self-modifying code.
- **Special registers**: PC (16-bit), SP (16-bit hardware stack), RP, DP, DB, BF, FLAGS (4-bit: Z/G/L/C)
- **64 KiB + 448 KiB banked AROM**
- **Instructions**: NOP, JMP, JNZ/JZ, SRP/SDP/SDB, NOR, AND, ADD, SUB, STA/STR, LDA/SCR, flags (SFR/CF/SF/STF), ZOR/ZOA, LST/LFN/BRT/BRP, ADC, SBC, BEQ/BNE, BLT/BGT, JMS/JSR/JDP/JDPS, INC/DEC, BSP/RET/PUX/PUY/POX/POY/PUDP/PODP, MOV/EXC, CME/CMN/CMG/CML, CRB, XOR, STRX/STAX, JMX/JSX
  (JMS/JSR/JDP/JDPS all share opcode 0x15, dispatched off two bits: useDP
  selects a rp:offset vs dp:db target, doCall selects a plain goto vs a
  return-address-pushing call — all four are real, assemblable mnemonics,
  not an earlier draft)
- **MMP**: 16 channels with pan (pitch/volume/pan per-channel), **SST**: Sample storage with looping
- **Stream port** (MMP `$0070-$007F`): stereo 8-bit PCM ring in APU RAM, CPU/DMA-fed, cubic-resampled by PITCH,
  mixed over the channels; how a whole song plays. `ZPdevtools/docs/apu/mmp.md`; `examples/stream-player/`,
  `tools/build_stream_rom.py` (WAV -> ROM), tests `bin/test_stream`, `tools/test_stream_rom.py`.
- **ADPCM player** (lives in ZPdevtools: `docs/apu/adpcm.md`, `scripts/build_adpcm_rom.py`, `scripts/test_adpcm*.py`): stereo IMA
  4-bit decoded on the APU in fast mode (77.5 instr/frame, 44.1 kHz stereo ~80% of fast mode), looping, into the stream port.
  This repo keeps the harness it tests through: `bin/test_adpcm_apu`, plus `bin/zpb_wav` (`--verify` = strict HLE signature check).
- **COP calls from C/asm**: `ZPdevtools/lib/zp_cop.asm` + `include/zeropoint/zp_cop.h` (`zp_cop3`/`zp_cop32` for any
  `COP #imm`, typed Boot ROM wrappers); test `bin/test_zp_cop`. See `ZPdevtools/docs/sdk/README.md`.
- **HLE Boot ROM**: with no `--boot`, `System` boots natively: verifies the signature (strict: unsigned/bad ROMs halt;
  `setVerifySignatures(false)`, `zeropoint_sdl --no-verify`, `ZEROPOINT_NO_VERIFY=1`), jumps to the entry, and answers
  `COP #$F0-$FF` (math, `$F7` PPU load, `$FF` chunk verify) itself at the real ROM's cycle cost. `--boot` = real ROM, HLE off.
  `docs/boot-hle.md`; tests `bin/test_boot_trig --hle`, `tools/test_hle_cop.sh`.
- **BLAKE2s engine** (`$D80060-$D8009F`, `docs/blake2s-engine.md`, test `bin/test_blake2s_engine`): hardware cartridge hash; the real Boot ROM
  verifies **trailer v2** (`zpbuild --codesize N --trailer 2`) through it, so a whole ROM verifies at boot with no per-chunk `COP #$FF`.
- **Determinism** is a requirement: same ROM + input = same state/audio/video on any host/thread count. No hidden state
  (no function-level `static`s, no process-wide "current system", no `float` in the core, init every member). Check with
  `bin/test_determinism <bootrom|none> <rom> <secs>`, `bin/fuzz_determinism <dir> [seed] [n]` (random guests/event schedules,
  also under clang ASan/UBSan and TSan builds; `--golden-check tools/determinism_golden.txt` is the cross-host digest check),
  and `tools/determinism_audit.py`; see `docs/determinism.md` and `docs/determinism-proof.md`.
- **Dev unit + debug serial UART** (rev 11): host-only latch (`System::setDevUnit`, `zeropoint_sdl --dev-unit`; guest reads it as `$D80048`
  bit 1, can't write it) makes `$D8003C-$D8003E` a 115200-baud UART (TX to a sink, `--serial-out/-in/-tcp`; RX recorded in movies) and
  makes signature checks always pass (HLE and the **dev** Boot ROM `ZPbootROM/build/bootrom_dev.bin`; the retail `bootrom.bin` never reads the latch). On a retail unit the port exists but nothing reads it. On a retail unit it is silent; only rev 13 movies replay
  (`MIN_COMPATIBLE_REVISION == CORE_REVISION`). `docs/debug-protocol.md`; tests `bin/test_serial`, `tools/test_serial.sh`, `bin/test_qt_serial`. Qt: same flags + Console menu (Dev Unit, Serial Console).
- **NMI reset** (rev 19, header flags bit 2, `docs/zpb-format.md` "NMI reset"): the reset button resets the chips (RAM kept) and raises an NMI into the cartridge's `$00:FFFA` handler instead of running the Boot ROM; the handler ends in `COP #$F8` (enter the cartridge: HLE `System::enterCartridge`, real Boot ROM `svc_enter`, same 94 cycles). zplink adds a default handler segment at `$FFD0` (`--no-vectors` to skip), zpbuild sets the flag when the NMI vector is non-empty (`--no-nmi-reset`). A cartridge without the flag keeps the old reset. Test `tools/test_soft_reset.sh`.
- **Boot ROM exception entries** (rev 12): both Boot ROMs have a fixed table at `$E0:0044` (ABORT/NMI/IRQ/BRK/COP, reached by a cartridge's own
  vector stubs: the CPU still reads every vector from the cartridge). Retail locks; the dev image asks the host for a handler image over the UART
  (`--exception-handler FILE`). A dev unit with the dev Boot ROM also raises ABORT for ROM writes / unmapped accesses (latch `$D8004C`). `docs/exceptions.md`;
  `tools/test_exception.sh`.
- **Cartridge save RAM** (rev 14): header flags bits 4-7 = size code (`512 << n` bytes, `zpbuild --save-size 8K`), banks `$C0-$C7`, blank = `$FF`, kept across resets,
  gone with a yank; `System::saveData/setSave/saveDirty`, host `.sav` via `SaveFile` (SDL/Qt, `--save/--no-save`); movies embed the starting save and never touch the file;
  dev Boot ROM + dev unit + all four shoulder inputs = wipe. `docs/cart-save.md`; tests `bin/test_cart_save`, `test_game_save`, `test_save_wipe`, `fuzz_determinism <dir> --save`.
- **Cartridge slot + movies**: `System::insertCartridge` (Stop 'n' Swop: replaces it in one instant, no reset/verify),
  `ejectCartridge` (yank: banks `$00-$7F`/`$E2` read `CA FE CA FE...`, not `$FF`), `softReset`, `hardReset` (power cycle,
  state-identical to a fresh System). `.zpm` movies (`include/movie.h`, `bin/zp_movie`, `zeropoint_sdl --record/--play`,
  Qt Console menu) record both controllers + those four actions at exact master cycles, pin ROM/boot ROM/APU BIOS by
  SHA-256, and embed `System::machineHash()` checkpoints (host-independent: not the audio buffer or latched frame).
  Bump `System::CORE_REVISION` when emulation changes. `docs/movies.md`; tests `test_cart_slot`, `test_movie`,
  `test_movie_cli.sh`, `test_qt_movie` (offscreen).
- **C compilers** (`zpcc`, `def88186cc`; 16-bit `int`, 32-bit `long` via `ZPdevtools/lib/zp_long.asm`): regression suite
  `ZPdevtools/tests/cc/run.sh` runs C in the emulator through `bin/zp_run_c` (`ZP_TRACE=1` traces a hang); runtime test
  `bin/test_zp_long`. Both compilers: pointers are 16-bit offsets into bank $80 (`LDA/STA $800000,X`), same struct layout; globals are ROM
  (zpcc reads them by name, refuses their address as a pointer and writes); string-literal pointers, struct values refused;
  frames over 255 bytes are an error (`n,S` is a one-byte operand; `cpuasm` now rejects out-of-range operands, and `>label` forces long).
- **Sequencer / boot jingle**: ZPA score engine in the APU BIOS (`ZPbootROM/apu/internalBIOS/engine.uas`);
  `System` plays it through a native HLE BIOS (`src/apu_hle.cpp`) unless `--apu-bios` loads the real
  image. Tests: `bin/test_zpa_engine`, `bin/test_boot_jingle`; spec `ZPdevtools/docs/apu/zpa.md`.

### DEF88186 CPU
- **17.002839 MHz** (master/4), Hybrid 65C816/8086, 256 opcodes
- **24-bit address bus** (16 MB), little-endian
- **Registers**: A, X, Y, SP, D, PC, PB, DB, P
- Controls all system resources

### DMA Controller
- **34.005678 MHz** (master/2), 16 channels (max 2 concurrent)
- 4 modes: DataCopy, ConstCopy, RepeatTransfer, ConstRepeat

### System Clock
- **Master**: 68.011355 MHz (16-cycle pattern). Derived from the standard NTSC
  colorburst crystal, 3.579545 MHz, x19 — the same style of small-integer
  colorburst multiplier real 16-bit hardware used (SNES's video crystal is
  colorburst x6, Genesis's master is colorburst x15); x19 lands closest to
  this system's target speed, with the difference from a round number
  chalked up to this design's more aggressive cooling. The `% 16` scheduling
  pattern in `System::tickComponents()` (`src/system.cpp`) is index-based,
  not derived from dividing the Hz value, so it doesn't require the master
  clock to be evenly divisible by 16 the way the old 2^26 Hz figure was.
- **Frequencies**: PPU/Display (68.011355 MHz, master/1), DMA (34.005678 MHz, master/2), CPU (17.002839 MHz, master/4), APU (4.250710 MHz, master/16)

### Platform Support
- **Linux**: x86_64, ARM64/aarch64
- **Windows**: x64, ARM64 (MSVC, MinGW-w64)
- **macOS**: ARM64/Apple Silicon (native), x86_64/Intel (CI cross-compiles
  via Rosetta Homebrew on an Apple Silicon runner — no dev machine to
  verify locally; see `.github/workflows/build.yml`)
- **JIT** (batched executor): x86-64, ARM64 (use `--jit` flag; ARM64 under QEMU: see Known Issues)

## Memory Maps

### PPU Memory-Mapped I/O
- **$00F0-$00FF**: VOC control registers
- **$0100-$010B**: Pixel drawing
- **$0200-$0203**: Tile drawing (X/Y position); **$0204-$0207**: row-clip window `[$0204,$0206)` (used when `$00FC` bit 5 is set)
- **$0300-$033F**: Tile definition buffer
- **$0340-$034F**: Line-blit port (src/x/y/count, `$0348` launches, `$034A` status): async 4bpp runs at any signed x,
  alpha-0 palette entries transparent, 4 channels — see `docs/ppu.md`, test `bin/test_line_blit`
- **$E000-$FFFF**: Framebuffer (8 KiB rolling)

### VOC Registers ($00F0-$00FF)
- **$00F0**: Render mode (CRHVPLIW bits)
- **$00F1-$00F2**: Palette address
- **$00F3-$00FA**: Bank order
- **$00FB**: Auto-roll toggle
- **$00FC-$00FF**: Tile translucency

### CPU Memory Map (24-bit)
- **$00-$7F**: ROM (8 MB)
- **$80-$9F**: RAM (2 MB)
- **$A0**: APU Window (64 KB)
- **$B0**: PPU Window (64 KB)
- **$BE-$BF**: Shadow Work RAM (128 KB)
- **$C0-$C7**: cartridge battery SRAM (512 KB window, mirrored; only mapped if the header asks, `docs/cart-save.md`)
- **$D8**: I/O Registers (96 bytes, $D80000-$D8005F)
- **$E0**: Boot ROM (64 KB) — read-only, mapped by `System` at construction
  time via `CPU::loadBootROM()`. Hardware reset lands the CPU here (instead
  of bank $00) whenever a boot ROM is loaded; a 35-byte default stub
  (`src/default_boot_rom.cpp`, source at `examples/boot-rom/boot.asm`) reads
  the cartridge entry point from `$D80049-$D8004B` and hands off control to
  it. `$E1`: reserved for Boot ROM growth — `CPU::loadROM`'s bank-span math
  maps a >64 KB Boot ROM across `$E0-$E1` as one region (see the ZPbootROM
  PPU-splash boot wiring, which DMA-copies a PPU program from `$E0` into the
  PPU window during boot). `$E2`: signed-ROM metadata (read-only, mapped only
  when a zpbuild-signed v2 ROM is loaded) — raw 64-byte ZPB header + "ZPSG"
  trailer, via `CPU::loadSignedROMMetadata()`; see `docs/zpb-format.md`. Kept
  one bank clear of `$E0` deliberately: this used to be `$E1`, but a Boot ROM
  spanning `$E0-$E1` and `loadSignedROMMetadata`'s stale-region cleanup (which
  matched by bank-range overlap) would otherwise collide and delete the whole
  Boot ROM region on the first reset. `$E3-$FF` remain unmapped/reserved.
  Signature verification of that trailer (RSA-2048/SHA-256, v1/v2/v3
  trailers, v3's per-chunk data verification hardware-gated behind
  `COP #$FF`) is fully implemented in the separate `ZPbootROM` project
  (`ZPbootROM/def88186/rsa.def`, `main.def`) — see `docs/zpb-format.md` for
  the on-disk/wire format and the hardware-enforcement details. `main.def`'s
  `main:` routine (reached from `init.def` once hardware init finishes) is
  the boot ROM's entire security boundary: it runs `rsa_verify`, checks
  `RSA_VALID`, and `hlt`s outright rather than jumping to the cartridge
  entry point on any failure (invalid signature, or an unsigned ROM, since
  the header/trailer bytes it reads won't coincidentally verify). Only the separate
  **dev** image (`bootrom_dev.bin`) skips the check, on a dev unit (`$D80048` bit 1, a
  latch only the host can set); the retail `bootrom.bin` has no such code. This is
  opt-in, not automatic: it only applies when `ZPbootROM` is loaded via
  `System::loadBootROM()`/`--boot` in place of the default stub. ZeroPoint's
  own bundled 35-byte default stub (below) does **not** verify anything —
  it's a minimal trampoline for standalone/dev use, and trusts whatever
  entry point `System::loadROM()` records. Side effects a
  cartridge's crt0 should expect: `$80:0000-$80:0003` (start of Work RAM) is
  used as JMP-long trampoline scratch and isn't zeroed at entry, and A/N/Z
  hold the entry point's bank byte rather than the all-zero reset state a
  no-boot-ROM cartridge would see (SP/X/Y/D/I are untouched).

### I/O Registers (Bank $D8)
- **$D80000-$D8000F**: PPU Control
- **$D80010-$D8001F**: APU Control
- **$D80020-$D8002F**: DMA Control
- **$D80030-$D8003F**: Player Ports: P1 controller `$D80030-$D80032` (dir/ctrl/buttons, plugged in by default),
  P2 controller `$D80038-$D8003A` (same layout, unplugged until a frontend/movie plugs it in), debug serial
  `$D8003C-$D8003E` (debug serial: queues on a retail unit, a UART on a dev unit — `docs/debug-protocol.md`)
- **$D80040-$D80047**: Display Status
- **$D80048-$D8004F**: System Control — offset 0: DEV_MODE flag byte (bit 0, guest-writable) + dev-unit latch (bit 1, read-only); offsets
  1-3: cartridge entry point (low/mid/bank byte, read-only), written by
  `System::loadROM()` and read by the Boot ROM stub. The other registers
  described in early planning docs were never built.
- **$D80050-$D80057**: Timer Control
- **$D80058-$D8005F**: Interrupt Controller

### Timer System ($D80050-$D80052)
8 independent hardware timers with IRQ support (bit pattern: `0bVHSQETAR`):
- **V (0x80)**: V-blank timer (~16.67ms, 60Hz)
- **H (0x40)**: H-blank timer (~244μs, master/4096: not one scanline, which is 63.9μs)
- **S (0x20)**: 1 second timer
- **Q (0x10)**: 1/4 second timer (250ms)
- **E (0x08)**: 1/8 second timer (125ms)
- **T (0x04)**: 1/1024 second timer (~977μs)
- **A (0x02)**: 16777/16777216 second timer (~1ms)
- **R (0x01)**: 60 V-blank timer (~1 second)

**Registers**:
- **$D80050** (TIMER_CONTROL): Enable/disable timers (write bit=1 to enable)
- **$D80051** (TIMER_STATUS): Timer status flags (read), write 1 to clear
- **$D80052** (TIMER_INT_ENABLE): Enable IRQ per timer (write bit=1 to enable interrupt)

**Usage**: Enable timer in CONTROL, enable interrupt in INT_ENABLE. When timer expires, status flag is set and CPU IRQ is triggered (if interrupt enabled). Clear status flags by writing 1s to STATUS register.

### Interrupt Controller ($D80058-$D80059)
All IRQ sources share the CPU's single maskable line. The controller latches which source fired so the ISR can discriminate them, and provides a top-level per-source mask (in addition to each peripheral's own enable).

**Sources** (bit): `V (0x01)` V-blank, `H (0x02)` H-blank, `T (0x04)` any Timer (read TIMER_STATUS for which), `D (0x08)` DMA-complete (reserved).

**Registers**:
- **$D80058** (IRQ_STATUS): Read = latched pending sources. Write 1 to a bit to acknowledge/clear it. Clearing all TIMER_STATUS bits also clears the aggregate Timer bit.
- **$D80059** (IRQ_ENABLE): Top-level per-source mask (default 0xFF = transparent). A source must be enabled here *and* at its peripheral to assert the CPU line; pending bits are recorded regardless.

**Usage**: In the ISR, read IRQ_STATUS to find the source, dispatch, then write it back to acknowledge before RTI.

## PPU Instructions

### Basic (0x0-0xD)
DEFCALL, MOVXP/NOP, SWAPREG, CLR, CMP, CLRF, JMZ/JMG, JNZ/JNG/JML, INC, DEC, ADD, SUB, MUL, INTDIV

### Preset E (0xE)
TARREG, SETBYTE, BUILD, CPREG

### Preset F (0xF)
SETPOS, SETTILE, SETDP, MOVDP, SETRENDMOD, PALETTE16, PALETTE256, JMR, MOV, SETREGBANK, CLRTILE, CLRPALETTE, TILEDRAW, SETTILEBANK, CALL, GBLS

### Assembly Shorthands
```asm
JMR loop        ; Jump to label
PUSH/POP R5     ; Stack operations
JSR/RET         ; Subroutine call/return
HLT             ; Infinite loop
```

**⚠️ Shorthands use target registers 0-1. Use 2-3 for manual operations.**

## Building

### Quick Start

**Build Everything (Emulator + Dev Tools):**
```bash
./build-all.sh              # Builds emulator AND all dev tools
```

**Build Emulator Only:**
```bash
./build-linux.sh            # Linux (x86_64 & ARM64)
build-windows.bat           # Windows (x64 & ARM64)
```

**Build Dev Tools Only:**
```bash
cd ../ZPdevtools
make                        # Native build (Linux)
scripts\build-dos.bat       # MS-DOS build (Turbo C/MS C)
```

### Manual Build

**All Platforms**:
```bash
mkdir build && cd build
cmake ..
cmake --build . -j
```

**Dependencies**:
- **Linux** (Debian/Ubuntu): `sudo apt install libsdl2-dev qt6-base-dev cmake build-essential`
- **Linux** (Fedora): `sudo dnf install SDL2-devel qt6-qtbase-devel cmake gcc-c++`
- **Linux** (Arch): `sudo pacman -S sdl2 qt6-base cmake base-devel`
- **Windows**: Install [vcpkg](https://vcpkg.io), then `vcpkg install sdl2:x64-windows` (Qt6 is easier via [jurplel/install-qt-action](https://github.com/jurplel/install-qt-action) in CI, or the official Qt online installer locally — vcpkg's port is named `qtbase`, not `qt6`/`qt6-base`)
- **macOS**: `brew install sdl2 qt vulkan-headers vulkan-loader molten-vk cmake`

**Executables**: `bin/run_demo`, `bin/test_*`, `bin/zeropoint_sdl`, `bin/zeropoint_qt`, `bin/debugger`

### Platform Support

- **Linux**: x86_64, ARM64/aarch64
- **Windows**: x64, ARM64 (MSVC, MinGW-w64)
- **macOS**: ARM64/Apple Silicon (native), x86_64/Intel (CI cross-compiles
  via Rosetta Homebrew on an Apple Silicon runner — no dev machine to
  verify locally; see `.github/workflows/build.yml`)
- **JIT** (batched executor): x86-64, ARM64 (use `--jit` flag; ARM64 under QEMU: see Known Issues)

## ZPdevtools

**MS-DOS 4.01+ Compatible**: All dev tools can run on 1990's workstations (80286, 2 MB RAM, 100 MB HDD)

### C Compiler (def88186cc)
Flex/Bison compiler for a **subset** of C89 (DOS-hostable): anything outside it is refused (error, non-zero exit, no output),
anything accepted is tested against gcc. Accepted/refused list: `ZPdevtools/c_compiler/README.md` "What the compiler accepts
today". Arrays, pointers (16-bit offsets into bank $80, `LDA $800000,X`), structs/unions work; refused: float/double,
string literals as pointers, struct values, globals, static/const/typedef, function pointers.
Sources are strict C89 (`ZPdevtools/tests/c89/check.sh`). Tests: `tests/cc/run.sh dos`, `fuzz_ops.py`, `pp_tests.py`,
`fuzz_mem.py`, `reject_tests.py`, `examples_check.sh`, `zpcc_reject_tests.py`, `tests/asm/check.sh` (`FUZZ_CC=zpcc` fuzzes zpcc). Use `zpcc` for full C.

```bash
cd ZPdevtools/c_compiler && make
./def88186cc input.c -o output.asm && ../cpuasm output.asm output.bin
```

### Assemblers
- **ppuasm**: PPU microcode
- **apuasm**: APU programs
- **cpuasm**: DEF88186 assembly (with `.include`) ; `--syntax intel|att|clean` / `.syntax` = other spellings of the same instructions (front end to native, same bytes), `ZPdevtools/docs/cpu/dialects.md`, `tests/dialect/check.py`

### Linker + signer
```bash
zplink -o game.elf --cpu main.bin@0x8000 --ppu gfx.bin@0x100000 --apu audio.bin@0x200000 --entry 0x8000
zpbuild game.elf -o game.zpb --title "My Game" --dev ZP
```
Creates a signed `.zpb` (dev key) the emulator loads. `ZPdevtools/docs/tools/`

### Development Tools
```bash
cd ZPdevtools && make
```
**Disassemblers**: cpudisasm, ppudisasm, apudisasm
**Analyzers**: rominspect, hexview

### MS-DOS Build
```bash
cd ZPdevtools
make -f Makefile.dos          # Turbo C
nmake /f Makefile.dos COMPILER=MSC  # Microsoft C
```
See `ZPdevtools/docs/dos/README.md` for details

### Examples
- PPU: `ZPdevtools/examples/ppu/*.asm`
- APU: `ZPdevtools/examples/apu/*.asm`
- CPU: `ZPdevtools/examples/cpu/*.asm`

## Documentation

- **PPU**: `docs/ppu.md`, `ZPdevtools/docs/ppu/`
- **APU**: `ZPdevtools/docs/apu/`
- **CPU**: `ZPdevtools/docs/cpu/`
- **Instruction Implementation**: `docs/INSTRUCTION_IMPLEMENTATION_GUIDE.md` - Complete guide for implementing CPU/PPU/APU instructions

## Status

### Complete ✅
- DEF88186 CPU (256 opcodes), APU (57 mnemonics), PPU (35 opcodes: 15 basic + 16 extended Preset F + 4 extended Preset E)
- **Clean Instruction Dispatch System** (table-driven, easy to modify/implement)
- Display system with rolling framebuffer, NTSC timing
- Tile system (4 modes), palettes (16/256 colors), translucency
- VOC (16 control registers)
- DMA controller (4 modes, 16 channels)
- **Hardware Timers** (8 independent timers with IRQ support: V-blank, H-blank, 1s, 1/4s, 1/8s, 1/1024s, ~1ms, 60-frame)
- **C compiler**: strict-C89 source, documented C89 subset (refuses the rest), assemblers (ppuasm/apuasm/cpuasm), ROM builder
- **C89 Porting** (Turbo C 2.0 / MS-DOS 4.01+ compatible)
- Memory mapping (24-bit), I/O registers (Bank $D8)
- System integration, interrupt routing (V-Blank/H-Blank/Timers)
- Development tools (5 disassemblers/analyzers)
- MMP audio (16 channels with pan, SDL output)
- **PPU instruction timing model**: multi-cycle cost per instruction (branches, MUL/DIV, palette loads, the TILEDRAW blitter). Costs are tunable constants at the top of `src/ppu.cpp`; `PPU::tick()` stalls for `cost-1` cycles after issuing.
- **PPU batched executor** (`PPU::runBatch`): fast interpreter path that runs whole instructions and collapses stalls (1.2x-4x faster than per-cycle ticking, provably state-identical). The `--jit` flag drives this. NOTE: the "JIT" is this batched executor, **not** a native compiler — the `emit*` codegen only ever wrapped `tick()` in a native loop; real per-opcode codegen was scoped and deliberately not built.
- **PPU tile banking + concurrent TILEDRAW blitter**: 4 tile banks × 256 tiles (`SETTILEBANK`), and TILEDRAW dispatches onto one of 8 async blit channels that complete in the background over ~264/392 cycles (opaque/blended) instead of stalling the issuing instruction — waits when all channels are busy (blits retire in issue order). Exercised by `ZPbootROM`'s full-width tile-mosaic splash screen. See `docs/ppu.md`.
- **Vulkan Renderer** (28% faster than SDL, native GPU acceleration, cross-platform)
- **Boot ROM infrastructure**: bank $E0 mapped read-only, `CPU::loadBootROM()`/`hasBootROM()`, hardware reset lands in the Boot ROM when one is loaded. Default stub hands off to the cartridge entry point via a Work-RAM JMP-long trampoline (this CPU's indirect-jump modes always source their pointer from bank $00, which is cartridge ROM).
- **Boot ROM math services**: `COP #$F0-#$F6` = SIN/COS/SINCOS/ATAN2/ATAN/SQRT/HYPOT in the real ZPbootROM
  (needs `--boot`; the default stub leaves those signatures to the cartridge). 16-bit binary angles,
  Q1.15. Test: `bin/test_boot_trig`; see `docs/boot-math-services.md`.
- **Batched master clock**: `System::runCycles`/`stepFrame` apply quiet cycles (only PPU ticks + pixel counter) in
  bulk and run event cycles through `step()`; state-identical, checked by `bin/test_batched`. ~1.9-3x so far (busy PPU ~1x real time); see
  `docs/batched-clock.md` for the profile and what a 3x target still needs (PPU JIT).
- **Cartridge audio ROM** (rev 18, header flags bit 1, `docs/zpb-format.md` "Audio ROM"): n x 12 KiB windows at the end of the ROM data become AROM banks (kept through APU resets); the mixer reads samples from `$9000-$FFFF` with the bank latched at channel start; APU bank register `$0080` (only with an audio ROM). ZPA: `NOTEB` ($0A) notes pick a bank, and a score with entry `$D000` streams from the audio ROM and loops with `LOOP` ($16, window + address). Compatible with rev 17 (no audio ROM = identical, `$0A` = END). Tests `bin/test_apu_arom`, `ZPdevtools/scripts/test_zpa_engine.py`.
- **APU is NOT reset at handoff** (known flaw, left on purpose): it holds the BIOS engine's leftovers (real APU BIOS vs HLE differ), so a
  cartridge must `APUCTRL=$03` (reset+halt), upload, set PC, `$04` (resume) before its own APU program — `docs/boot-handoff.md`
- **Boot ROM PPU handoff**: after a good signature the splash fades to black and the PPU is reset (idle, black);
  the cartridge loads its own PPU program with `COP #$F7`. Test: `ZPbootROM/tests/handoff/run_test.sh`
  (`bin/test_boot_handoff`); see `docs/boot-handoff.md`.
- **Boot ROM signature verification** (in the separate `ZPbootROM` project, opt-in via `--boot`): RSA-2048/SHA-256 verification of zpbuild-signed v1/v2/v3 ROM trailers, halting instead of booting on any failure. v3's chunked-data-manifest defers bulk-data hashing to load time — a chunk reads as poison (`0xDE`/`0xAF`) until verified via a hardware-gated `COP #$FF` call into the Boot ROM, closed against both the DMA-read and direct-jump ROP-style bypasses that would otherwise let a cartridge fake or dodge the check. See `docs/zpb-format.md`.
- **Basic CLI debugger** (`bin/debugger`, `tools/debugger.cpp`): headless REPL over `System` (no SDL/Qt/Vulkan). CPU/PPU/APU register inspection, single-instruction stepping (advances the whole master clock until one CPU instruction retires, so PPU/APU/DMA/Display stay in sync), CPU-PC breakpoints, `continue` (Ctrl-C to break back to the prompt), and raw memory read/write for all three address spaces. Annotates the opcode at PC with its mnemonic via a table pulled from the generated `src/cpu_instructions.cpp` comments (authoritative, unlike ZPdevtools' own `cpudisasm.c` table, which only covers ~80/256 opcodes) — it decodes only the single opcode at PC, not a multi-instruction listing, since several addressing modes are 8/16-bit depending on the live M/X flags.

### In Progress ⏳
- System integration (CPU ↔ PPU ↔ APU communication)

### Planned 🔲
- (Hardware scrolling exists as layers microcode and window scaling is done: both were stale entries.)
- **JIT for additional architectures**: ARMv8/7/6 (Switch/Vita/3DS), PPC32 (Wii/U), PPC64 (Xbox 360/PS3)

### Known Issues ⚠️
- **ARM64 JIT under QEMU**: The ARM64 JIT works on real ARM64 hardware but crashes under QEMU emulation due to instruction cache flush interactions. Use interpreter mode when testing with Docker/QEMU.

## File Structure

```
ZeroPoint/          - Emulator core
├── include/        - Headers (display, ppu, apu, cpu, dma, rom, window, vulkan_window, ppu_jit, interrupt_controller)
│   ├── cpu_instructions.h - Instruction dispatch header (PPU/APU dispatch live in ppu.cpp/apu.cpp)
├── src/            - Implementation (including vulkan_window.cpp)
│   ├── cpu_instructions.cpp - Instruction handlers
├── qt/             - Qt frontend
├── tools/          - Test/demo runners (test_jit, run_demo_vulkan, etc.)
├── shaders/        - Vulkan GLSL shaders (compiled to SPIR-V)
└── docs/           - Documentation
    └── INSTRUCTION_IMPLEMENTATION_GUIDE.md - How to implement instructions

ZPdevtools/         - Development tools
├── c_compiler/     - def88186cc compiler
├── *asm.c          - Assemblers (ppu/apu/cpu)
├── zplink.c, zpbuild.c - Linker (ELF) and signer (.zpb)
├── examples/       - Example programs
└── docs/           - Complete documentation
```

## Credits

Built with [Claude Code](https://claude.com/claude-code)

Co-Authored-By: Claude <noreply@anthropic.com>
- Use interpreter for most tests.