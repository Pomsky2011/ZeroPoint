// Queued launches of the line-channel engines (rev 17, docs/ppu.md "Queued draws"): with $0362 bit 3 on, a write of 2 (instead of 1) to an engine's GO word puts the launch in the
// tile-row queue's ring. It is held until its last row is writable, keeps program order with queued tile rows, takes a line channel only when it runs, targets the frame the
// $035E word names, and sets the sticky late bit if a row has left the window by then. Checked on a real raster: every engine, the order, the frame field, the late and overflow
// bits, a draw waiting for a busy channel, and that stepping and batching stay state-identical with draws in the queue.
#include "system.h"
#include <cstdio>
#include <vector>

using namespace ZeroPoint;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static const uint16_t PAL = 0x5000, MAP = 0x6000, SRC = 0x7000, TEX = 0x7400;
static void w16(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }
static uint16_t r16(const PPU& ppu, uint16_t addr) { return static_cast<uint16_t>(ppu.readMemory(addr) | (ppu.readMemory(addr + 1) << 8)); }

static uint16_t palEntry(int i) {
    const uint16_t c = static_cast<uint16_t>((((i * 37) & 31) << 11) | (((i * 11) & 31) << 6) | (((i * 5) & 31) << 1));
    return (i % 16 == 0) ? c : (c | 1);
}
static uint8_t tilePx(int id, int p) { return static_cast<uint8_t>((id * 7 + p * 3 + 1) | 1); }

static void setup(System& sys) {
    sys.getDisplay().setRenderMode(RenderMode::RGBA16);
    PPU& ppu = sys.getPPU();
    for (int i = 0; i < 256; i++) w16(ppu, PAL + 2 * i, palEntry(i));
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
    static const uint8_t pal[] = {0xF2, 0x08, 0xF6, 0x00, 0xF7, 0x00};          // SETDP R2, PALETTE256, JMR (parked at 4)
    ppu.loadMicrocode(pal, sizeof pal, 0);
    ppu.setRegister(2, PAL); ppu.setRegister(62, 4);
    ppu.setExecutionPointer(0);
    for (int i = 0; i < 400; i++) ppu.tick();
    ppu.writeMemory(0x0362, 0x08 | 0x04);   // the rev 17 ports and the scaled blit
}

static void runTo(System& sys, int scanline) {
    for (int g = 0; sys.getDisplay().getCurrentScanline() != scanline && g < 3 * static_cast<int>(System::CYCLES_PER_FRAME); g++) sys.step();
}
static uint16_t got(System& sys, int x, int y) {
    std::vector<Color32> row(256);
    sys.getDisplay().getScanline(y, row.data());
    return Display::color32To16(row[x]);
}
static uint16_t color16(uint32_t c) { return Display::color32To16(c); }

static void fill(PPU& ppu, int x, int y, int w, int h, uint32_t c, uint8_t go = 2) {
    w16(ppu, 0x02A0, static_cast<uint16_t>(x)); w16(ppu, 0x02A2, static_cast<uint16_t>(y)); w16(ppu, 0x02A4, static_cast<uint16_t>(w)); w16(ppu, 0x02A6, static_cast<uint16_t>(h));
    w16(ppu, 0x02A8, c & 0xFFFF); w16(ppu, 0x02AA, c >> 16); w16(ppu, 0x02AC, 0); w16(ppu, 0x02AE, 0);
    w16(ppu, 0x02B0, 0); w16(ppu, 0x02B2, 0x8000); w16(ppu, 0x02B4, 0x7FFF);
    w16(ppu, 0x035E, r16(ppu, 0x0366));
    ppu.writeMemory(0x02B6, go);
}
static void tileRow(PPU& ppu, int y, int id, uint16_t map) {   // each row its own map: the cells are read when they are dispatched, not when launched
    for (int c = 0; c < 4; c++) { w16(ppu, map + 4 * c, static_cast<uint16_t>(0xAB00 | id)); w16(ppu, map + 4 * c + 2, 0x1000); }
    w16(ppu, 0x0350, map); w16(ppu, 0x0352, 4); w16(ppu, 0x0354, 40); w16(ppu, 0x0356, static_cast<uint16_t>(y)); w16(ppu, 0x0358, 0); w16(ppu, 0x035A, 0);
    w16(ppu, 0x035C, 0x20); w16(ppu, 0x035E, r16(ppu, 0x0366)); w16(ppu, 0x0360, 1);
}

int main() {
    System sys;
    setup(sys);
    PPU& ppu = sys.getPPU();

    std::printf("== a queued fill waits for its rows, then draws exactly where an immediate one would\n");
    runTo(sys, 20);
    fill(ppu, 30, 100, 40, 8, 0xFF0000FF);
    check(ppu.readMemory(0x0360) == 1, "one entry pending after the launch (the queue's pending count)");
    check(ppu.readMemory(0x029C) == 0, "it holds no channel yet");
    runTo(sys, 60);
    check(ppu.readMemory(0x0360) == 1, "still held at scanline 60: row 107 is not writable yet");
    runTo(sys, 130);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0, "dispatched once the window reached it, not late");
    {
        int bad = 0;
        for (int y = 99; y < 109; y++) for (int x = 28; x < 72; x++) {
            const bool in = y >= 100 && y < 108 && x >= 30 && x < 70;
            if (got(sys, x, y) != (in ? color16(0xFF0000FF) : got(sys, 5, y))) bad++;
        }
        check(bad == 0, "exactly the 40 x 8 rectangle is drawn, at the right rows");
    }

    std::printf("== every engine queued\n");
    runTo(sys, 2);
    w16(ppu, 0x035E, r16(ppu, 0x0366));
    // scaled blit: a 2x1 bitmap of colour indices 1,2 blown up to 8 x 2 at (10, 140)
    ppu.writeMemory(SRC, 0x12);
    { const uint16_t v[12] = {SRC, 1, 0, 0, 0x0040, 0x0000, 10, 140, 8, 2, 0x8000, 0x7FFF}; for (int i = 0; i < 12; i++) w16(ppu, 0x0230 + 2 * i, v[i]); ppu.writeMemory(0x0248, 2); }
    // line blit: 3 pixels of index 1, 2, 1 at (20, 150)
    ppu.writeMemory(SRC + 8, 0x12); ppu.writeMemory(SRC + 9, 0x10);
    { w16(ppu, 0x0340, SRC + 8); w16(ppu, 0x0342, 20); w16(ppu, 0x0344, 150); w16(ppu, 0x0346, 3); w16(ppu, 0x035E, r16(ppu, 0x0366)); ppu.writeMemory(0x0348, 2); }
    // affine: 4 x 2 texture of 8bpp indices at (60, 160), unit steps
    for (int i = 0; i < 8; i++) ppu.writeMemory(TEX + i, static_cast<uint8_t>(0x21 + i));
    {
        const uint16_t v[21] = {TEX, 4, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 60, 160, 4, 2, static_cast<uint16_t>(2 | (1 << 4) | (1 << 9)), 0x8000, 0x7FFF};
        // (DUDX = 1.0 = $00010000 etc.: words are low, high)
        uint16_t w[21]; for (int i = 0; i < 21; i++) w[i] = v[i];
        w[2] = 0; w[3] = 0; w[4] = 0; w[5] = 0; w[6] = 0; w[7] = 1; w[8] = 0; w[9] = 0; w[10] = 0; w[11] = 0; w[12] = 0; w[13] = 1;
        for (int i = 0; i < 21; i++) w16(ppu, 0x0270 + 2 * i, w[i]);
        w16(ppu, 0x035E, r16(ppu, 0x0366)); ppu.writeMemory(0x029A, 2);
    }
    // a triangle: (100, 170) (112, 170) (100, 182): 12 rows, inside the 16-row window (a queued draw taller than the window cannot be held until all its rows are writable)
    {
        const uint16_t v[11] = {1, 100, 170, 112, 170, 100, 182, 0x00FF, 0xFF00, 0x8000, 0x7FFF};   // colour $FF00_00FF? low word $00FF, high word $FF00 -> $FF0000FF
        for (int i = 0; i < 11; i++) w16(ppu, 0x02C0 + 2 * i, v[i]);
        w16(ppu, 0x035E, r16(ppu, 0x0366)); ppu.writeMemory(0x02D6, 2);
    }
    // a line: (130, 200) to (150, 200)
    {
        const uint16_t v[11] = {0, 130, 200, 150, 200, 0, 0, 0xFFFF, 0x00FF, 0x8000, 0x7FFF};   // colour $00FFFFFF
        for (int i = 0; i < 11; i++) w16(ppu, 0x02C0 + 2 * i, v[i]);
        w16(ppu, 0x035E, r16(ppu, 0x0366)); ppu.writeMemory(0x02D6, 2);
    }
    check(ppu.readMemory(0x0360) == 5, "five entries pending (scaled blit, line blit, affine, triangle, line)");
    runTo(sys, 230);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0, "all five dispatched, none late");
    {
        const uint16_t c1 = Display::color32To16(0), c2 = c1; (void)c1; (void)c2;
        // palette indices through the 16-entry palette are the grayscale ones loaded at reset; only compare against what the immediate path would have drawn: nonzero and in the right places
        const uint16_t bg = got(sys, 5, 140);
        check(got(sys, 10, 140) != bg && got(sys, 17, 141) != bg && got(sys, 9, 140) == bg && got(sys, 18, 140) == bg, "scaled: 8 x 2 pixels at (10, 140)");
        check(got(sys, 20, 150) != bg && got(sys, 22, 150) != bg && got(sys, 23, 150) == bg && got(sys, 19, 150) == bg, "line blit: 3 pixels at (20, 150)");
        check(got(sys, 60, 160) == palEntry(0x21) && got(sys, 63, 161) == palEntry(0x28) && got(sys, 64, 160) == bg, "affine: the 4 x 2 texture at (60, 160), texel by texel");
        check(got(sys, 101, 171) == color16(0xFF0000FF) && got(sys, 99, 171) == bg && got(sys, 111, 181) == bg, "triangle: inside drawn, outside not");
        check(got(sys, 130, 200) == color16(0x00FFFFFF) && got(sys, 150, 200) == color16(0x00FFFFFF) && got(sys, 151, 200) == bg, "line: both ends drawn, one pixel past not");
    }

    std::printf("== program order with queued tile rows (queue order is z-order)\n");
    runTo(sys, 2);
    tileRow(ppu, 60, 1, MAP);                                   // a tile row at y 60..67
    fill(ppu, 44, 62, 10, 4, 0x00FF00FF);                  // over it, in the middle
    tileRow(ppu, 64, 2, MAP + 0x40);                                   // another over the fill's lower half: rows 64..71
    runTo(sys, 100);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0, "everything dispatched, none late");
    check(got(sys, 40, 61) == palEntry(tilePx(1, 1 * 8 + 0)) && got(sys, 46, 62) == color16(0x00FF00FF) && got(sys, 46, 63) == color16(0x00FF00FF),
          "the fill is over the first tile row (its rows 62-63)");
    check(got(sys, 46, 64) == palEntry(tilePx(2, 0 * 8 + 6)) , "and the second tile row, queued after it, is over the fill (rows 64-65)");

    std::printf("== late, frame field, overflow\n");
    runTo(sys, 100);
    w16(ppu, 0x0364, 0);
    fill(ppu, 0, 20, 8, 4, 0xFFFFFFFF);                    // rows 20..23 of this frame, which the beam passed long ago
    runTo(sys, 120);
    check((ppu.readMemory(0x0364) & 1) != 0, "a queued fill for rows the beam already passed sets the late bit");
    w16(ppu, 0x0364, 0);
    runTo(sys, 200);
    w16(ppu, 0x035E, static_cast<uint16_t>(r16(ppu, 0x0366) + 1));   // the next frame
    w16(ppu, 0x02A0, 90); w16(ppu, 0x02A2, 30); w16(ppu, 0x02A4, 12); w16(ppu, 0x02A6, 4); w16(ppu, 0x02A8, 0x00FF); w16(ppu, 0x02AA, 0x00FF);   // $00FF00FF
    w16(ppu, 0x02AC, 0); w16(ppu, 0x02AE, 0); w16(ppu, 0x02B0, 0); w16(ppu, 0x02B2, 0x8000); w16(ppu, 0x02B4, 0x7FFF);
    ppu.writeMemory(0x02B6, 2);
    runTo(sys, 250);
    check(ppu.readMemory(0x0360) == 1, "a launch naming the next frame is still held at scanline 250 of this one");
    runTo(sys, 5);
    runTo(sys, 60);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0 && got(sys, 95, 31) == color16(0x00FF00FF) && got(sys, 95, 33) == color16(0x00FF00FF) && got(sys, 95, 34) != color16(0x00FF00FF),
          "...and draws in the next frame at the rows it named");
    runTo(sys, 20);
    w16(ppu, 0x0364, 0);
    for (int i = 0; i < 130; i++) fill(ppu, 0, 200, 4, 2, 0xFF0000FF);
    check((ppu.readMemory(0x0364) & 2) != 0 && ppu.readMemory(0x0360) == 128, "the 129th pending launch overflows: dropped, the sticky overflow bit set, 128 held");
    runTo(sys, 250);

    std::printf("== a draw for the next frame's top rows that runs before the frame boundary\n");
    runTo(sys, 232);
    w16(ppu, 0x0364, 0);
    w16(ppu, 0x035E, static_cast<uint16_t>(r16(ppu, 0x0366) + 1));
    w16(ppu, 0x02A0, 200); w16(ppu, 0x02A2, 0); w16(ppu, 0x02A4, 12); w16(ppu, 0x02A6, 4); w16(ppu, 0x02A8, 0x00FF); w16(ppu, 0x02AA, 0xFF00);   // $FF0000FF
    w16(ppu, 0x02AC, 0); w16(ppu, 0x02AE, 0); w16(ppu, 0x02B0, 0); w16(ppu, 0x02B2, 0x8000); w16(ppu, 0x02B4, 0x7FFF);
    ppu.writeMemory(0x02B6, 2);
    runTo(sys, 256);
    check(ppu.readMemory(0x0360) == 0, "it was dispatched before scanline 257, while the hardware is still in the old frame (its rows are 256-259 of the old frame's space)");
    runTo(sys, 20);
    check((ppu.readMemory(0x0364) & 3) == 0 && got(sys, 205, 0) == color16(0xFF0000FF) && got(sys, 205, 3) == color16(0xFF0000FF) && got(sys, 205, 4) != color16(0xFF0000FF),
          "and it landed on rows 0-3 of the new frame (the row shift into the absolute row space)");

    std::printf("== a queued draw waits for a line channel\n");
    runTo(sys, 20);
    w16(ppu, 0x0364, 0);
    for (int i = 0; i < 4; i++) fill(ppu, 0, 90 + i, 256, 100, 0x112233FF, 1);     // four immediate fills, 100 rows each: ~6,400 cycles apiece, all four channels
    check((ppu.readMemory(0x029C) & 0x0F) == 0x0F, "all four line channels busy");
    fill(ppu, 100, 28, 20, 4, 0xFFFF00FF);                                          // rows 28-31 are writable now: only the channels hold it
    check(ppu.readMemory(0x0360) == 1, "queued");
    runTo(sys, 25);
    check(ppu.readMemory(0x0360) == 1 || ppu.readMemory(0x0360) == 0, "(still waiting or just dispatched)");
    runTo(sys, 60);
    check(ppu.readMemory(0x0360) == 0 && (ppu.readMemory(0x0364) & 3) == 0 && got(sys, 105, 29) == color16(0xFFFF00FF), "it ran as soon as a channel freed: drawn, not late");

    std::printf("== stepping and batching stay state-identical with draws queued\n");
    {
        System a, b;
        setup(a); setup(b);
        for (System* s : {&a, &b}) {
            runTo(*s, 30);
            fill(s->getPPU(), 10, 90, 30, 4, 0xFF0000FF);
            fill(s->getPPU(), 50, 100, 30, 4, 0x00FF00FF);
        }
        for (int i = 0; i < 120000; i++) a.step();
        b.runCycles(120000);
        check(a.getPPU().stateHash() == b.getPPU().stateHash() && a.machineHash() == b.machineHash(), "stepped and batched runs hash the same");
    }

    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
