// Palette banks and launch-time snapshots (rev 17, docs/ppu.md "Palette banks"): eight banks, a write select ($0250: where PALETTE16 / PALETTE256 load) and a read
// select ($0252: what every launch reads), both live only with $0362 bit 3. A blit keeps the palette it was LAUNCHED with, whatever the program loads or selects before it
// retires (line blit, scaled blit, a queued row of tiles), so a program can change palette per row. Checks the port gating, the banks, the snapshot on each launch path
// and that stepping and batching stay state-identical.
#include "system.h"
#include <cstdio>
#include <vector>

using namespace ZeroPoint;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static const uint16_t PALA = 0x5000, PALB = 0x5400, PALC = 0x5800, MAP = 0x6000, SRC = 0x7000, BITS = 0x7800;
static void w16(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }

// three distinct palettes; entry 0, 16, 32.. are alpha 0
static uint16_t palEntry(int which, int i) {
    const int s = which * 53 + 11;
    const uint16_t c = static_cast<uint16_t>(((((i * 37) + s) & 31) << 11) | ((((i * 11) + 3 * s) & 31) << 6) | ((((i * 5) + 7 * s) & 31) << 1));
    return (i % 16 == 0) ? c : (c | 1);
}
static uint8_t tilePx(int id, int p) { return static_cast<uint8_t>((id * 7 + p * 3 + 1) | 1); }   // never index 0, 16..: every pixel opaque

static void run(System& sys, int cycles) { sys.runCycles(static_cast<uint32_t>(cycles)); }
static void runTo(System& sys, int scanline) {
    for (int g = 0; sys.getDisplay().getCurrentScanline() != scanline && g < 3 * static_cast<int>(System::CYCLES_PER_FRAME); g++) sys.step();
}
static uint16_t got(System& sys, int x, int y) {
    std::vector<Color32> row(256);
    sys.getDisplay().getScanline(y, row.data());
    return Display::color32To16(row[x]);
}

// a row in the middle of the rolling window right now (a non-queued blit to any other row is dropped), and the live colour of a pixel in it
static int liveRow(System& sys) {
    int first = 0;
    while (first < 256 && !sys.getDisplay().isRowWritable(first)) first++;
    return first + 6;
}
static uint16_t live(System& sys, int x, int y) { return Display::color32To16(sys.getDisplay().getPixel(x, y)); }

static void setup(System& sys) {
    sys.getDisplay().setRenderMode(RenderMode::RGBA16);
    PPU& ppu = sys.getPPU();
    for (int i = 0; i < 256; i++) { w16(ppu, PALA + 2 * i, palEntry(0, i)); w16(ppu, PALB + 2 * i, palEntry(1, i)); w16(ppu, PALC + 2 * i, palEntry(2, i)); }
    static const uint8_t mini[] = {0xFD, 0x64, 0xF1, 0x6A, 0xF7, 0x00};          // SETTILEBANK R25, SETTILE R26 mode 2, JMR (parked at 4)
    for (int id = 0; id < 8; id++) {
        ppu.loadMicrocode(mini, sizeof mini, 0);
        ppu.setRegister(25, 0); ppu.setRegister(26, static_cast<uint16_t>(id));
        ppu.setRegister(62, 4);
        ppu.setExecutionPointer(0);
        if (ppu.getState() != PPUState::Running) ppu.start();
        for (int i = 0; i < 12; i++) ppu.tick();
        for (int p = 0; p < 64; p++) ppu.writeMemory(0x0300 + p, tilePx(id, p));
    }
    // the loader: SETDP R2, PALETTE256, JMR (parked at 4); load16 is the same with PALETTE16
    static const uint8_t pal[] = {0xF2, 0x08, 0xF6, 0x00, 0xF7, 0x00};
    ppu.loadMicrocode(pal, sizeof pal, 0);
    ppu.setRegister(2, PALA); ppu.setRegister(62, 4);
    ppu.setExecutionPointer(0);
    for (int i = 0; i < 400; i++) ppu.tick();
}

// loads palette `which` (an address) into bank `bank` with the write select, through the PPU's own PALETTE256 and PALETTE16 (the same table's first 16 entries)
static void loadBank(System& sys, unsigned bank, uint16_t table) {
    PPU& ppu = sys.getPPU();
    ppu.writeMemory(0x0250, static_cast<uint8_t>(bank));
    static const uint8_t prog[] = {0xF2, 0x08, 0xF6, 0x00, 0xF2, 0x08, 0xF5, 0x00, 0xF7, 0x00};   // SETDP R2, PALETTE256, SETDP R2, PALETTE16, JMR
    ppu.loadMicrocode(prog, sizeof prog, 0);
    ppu.setRegister(2, table); ppu.setRegister(62, 8);
    ppu.setExecutionPointer(0);
    run(sys, 1500);
}

int main() {
    System sys;
    setup(sys);
    PPU& ppu = sys.getPPU();

    std::printf("== the select ports are plain memory with $0362 bit 3 off: everything reads bank 0\n");
    loadBank(sys, 1, PALB);                                  // with the bit off the write select reads as 0: this load lands in bank 0, over palette A
    ppu.writeMemory(0x0250, 0);
    w16(ppu, 0x0252, 1);
    for (int i = 0; i < 6; i++) ppu.writeMemory(SRC + i, 0x11);
    int y = liveRow(sys);
    w16(ppu, 0x0340, SRC); w16(ppu, 0x0342, 4); w16(ppu, 0x0344, static_cast<uint16_t>(y)); w16(ppu, 0x0346, 6); ppu.writeMemory(0x0348, 1);
    run(sys, 40);
    check(live(sys, 4, y) == palEntry(1, 1), "off: the write select was ignored (palette B went to bank 0) and the read select too");
    check(ppu.readMemory(0x0252) == 1, "off: the select ports still read back what was written (plain memory)");

    std::printf("== on: the banks\n");
    ppu.writeMemory(0x0362, 0x08);
    loadBank(sys, 0, PALA); loadBank(sys, 1, PALB); loadBank(sys, 2, PALC);
    for (unsigned b = 0; b < 3; b++) {
        w16(ppu, 0x0252, static_cast<uint16_t>(b));
        y = liveRow(sys) + static_cast<int>(b);
        w16(ppu, 0x0340, SRC); w16(ppu, 0x0342, 4); w16(ppu, 0x0344, static_cast<uint16_t>(y)); w16(ppu, 0x0346, 6); ppu.writeMemory(0x0348, 1);
        run(sys, 40);
        char what[80];
        std::snprintf(what, sizeof what, "a line launched with the read select %u draws bank %u's colour 1", b, b);
        check(live(sys, 4, y) == palEntry(static_cast<int>(b), 1), what);
    }
    w16(ppu, 0x0252, 9);
    y = liveRow(sys) + 4;
    w16(ppu, 0x0340, SRC); w16(ppu, 0x0342, 4); w16(ppu, 0x0344, static_cast<uint16_t>(y)); w16(ppu, 0x0346, 6); ppu.writeMemory(0x0348, 1);
    run(sys, 40);
    check(live(sys, 4, y) == palEntry(1, 1), "a select past the last bank wraps (9 -> bank 1)");

    std::printf("== a line blit keeps the palette it was launched with\n");
    for (int i = 0; i < 1500; i++) ppu.writeMemory(BITS + i, 0x22);                    // colour 2, 3000 pixels: a long blit
    w16(ppu, 0x0252, 1);
    y = liveRow(sys);
    w16(ppu, 0x0340, BITS); w16(ppu, 0x0342, 0); w16(ppu, 0x0344, static_cast<uint16_t>(y)); w16(ppu, 0x0346, 3000); ppu.writeMemory(0x0348, 1);
    w16(ppu, 0x0252, 2);                                                               // changing the select after the launch changes nothing for it
    w16(ppu, 0x0340, BITS); w16(ppu, 0x0342, 0); w16(ppu, 0x0344, static_cast<uint16_t>(y + 1)); w16(ppu, 0x0346, 3000); ppu.writeMemory(0x0348, 1);
    loadBank(sys, 1, PALC);                                                            // bank 1 is overwritten while both blits are in flight
    check((ppu.readMemory(0x034A) & 0x0F) == 0x03, "(both blits were still running during the load)");
    run(sys, 3200);
    check(live(sys, 5, y) == palEntry(1, 2), "the first row (read select 1 at launch, bank 1 overwritten before it retired): the old bank-1 colour");
    check(live(sys, 5, y + 1) == palEntry(2, 2), "the second row (read select 2 at launch): bank 2's colour");
    w16(ppu, 0x0252, 1);
    y = liveRow(sys) + 3;
    w16(ppu, 0x0340, SRC); w16(ppu, 0x0342, 4); w16(ppu, 0x0344, static_cast<uint16_t>(y)); w16(ppu, 0x0346, 6); ppu.writeMemory(0x0348, 1);
    run(sys, 40);
    check(live(sys, 4, y) == palEntry(2, 1), "a launch after the load sees the new bank 1 (= palette C)");

    std::printf("== a scaled blit too\n");
    loadBank(sys, 1, PALB);
    ppu.writeMemory(0x0362, 0x08 | 0x04);
    for (int i = 0; i < 8 * 4; i++) ppu.writeMemory(BITS + i, 0x11);
    w16(ppu, 0x0252, 1);
    y = liveRow(sys);
    w16(ppu, 0x0230, BITS); w16(ppu, 0x0232, 4); w16(ppu, 0x0234, 0); w16(ppu, 0x0236, 0); w16(ppu, 0x0238, 0x100); w16(ppu, 0x023A, 0x100);
    w16(ppu, 0x023C, 100); w16(ppu, 0x023E, static_cast<uint16_t>(y)); w16(ppu, 0x0240, 40); w16(ppu, 0x0242, 4); w16(ppu, 0x0244, 0); w16(ppu, 0x0246, 256); ppu.writeMemory(0x0248, 1);
    loadBank(sys, 1, PALC);
    run(sys, 400);
    check(live(sys, 100, y) == palEntry(1, 1) && live(sys, 139, y + 3) == palEntry(1, 1), "the rectangle is drawn with the launch-time bank 1, not the bank 1 loaded while it was queued");

    std::printf("== a queued row: each launch keeps its own bank, even when held for rows that are not writable yet\n");
    loadBank(sys, 1, PALB);
    loadBank(sys, 2, PALC);
    for (int c = 0; c < 4; c++) { w16(ppu, MAP + 4 * c, static_cast<uint16_t>(0xAB00 | (c + 1))); w16(ppu, MAP + 4 * c + 2, 0x1000); }
    runTo(sys, 20);
    auto launchRow = [&](unsigned bank, int y) {
        w16(ppu, 0x0252, static_cast<uint16_t>(bank));
        w16(ppu, 0x0350, MAP); w16(ppu, 0x0352, 4); w16(ppu, 0x0354, 16); w16(ppu, 0x0356, static_cast<uint16_t>(y)); w16(ppu, 0x0358, 0); w16(ppu, 0x035A, 0);
        w16(ppu, 0x035C, 0x20); w16(ppu, 0x035E, static_cast<uint16_t>(ppu.readMemory(0x0366) | (ppu.readMemory(0x0367) << 8))); w16(ppu, 0x0360, 1);
    };
    launchRow(1, 120); launchRow(2, 136); launchRow(0, 152);
    check(ppu.readMemory(0x0360) == 12, "twelve cells wait for their rows");
    loadBank(sys, 1, PALC); loadBank(sys, 2, PALA);                                       // both overwritten while the cells wait
    runTo(sys, 190);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0, "all dispatched, none late");
    int bad[3] = {0, 0, 0};
    const int which[3] = {1, 2, 0};
    for (int r = 0; r < 3; r++) for (int ty = 0; ty < 8; ty++) for (int x = 0; x < 32; x++) {
        const int cellId = x / 8 + 1;
        if (got(sys, 16 + x, 120 + 16 * r + ty) != palEntry(which[r], tilePx(cellId, ty * 8 + x % 8))) bad[r]++;
    }
    check(bad[0] == 0, "row at 120: bank 1 as launched (palette B)");
    check(bad[1] == 0, "row at 136: bank 2 as launched (palette C)");
    check(bad[2] == 0, "row at 152: bank 0 as launched (palette A)");

    std::printf("== batched stepping stays state-identical with banks in flight\n");
    {
        System a, b;
        setup(a); setup(b);
        for (System* s : {&a, &b}) {
            s->getPPU().writeMemory(0x0362, 0x08);
            loadBank(*s, 1, PALB);
            for (int i = 0; i < 1500; i++) s->getPPU().writeMemory(BITS + i, 0x22);
            w16(s->getPPU(), 0x0252, 1);
            w16(s->getPPU(), 0x0340, BITS); w16(s->getPPU(), 0x0342, 0); w16(s->getPPU(), 0x0344, 40); w16(s->getPPU(), 0x0346, 3000); s->getPPU().writeMemory(0x0348, 1);
            loadBank(*s, 1, PALC);
        }
        for (int i = 0; i < 4000; i++) a.step();
        b.runCycles(4000);
        check(a.getPPU().stateHash() == b.getPPU().stateHash() && a.machineHash() == b.machineHash(), "stepped and batched runs hash the same");
    }

    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
