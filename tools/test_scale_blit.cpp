// The PPU's scaled blit (rev 16): launch port at $0230-$0248, opt-in with $0362 bit 2, 4bpp palette16 bitmap stretched into a rectangle with a row clip.
// What it checks: off = plain memory; exact timing; texel selection (steps, flips, wrap, stride) against an independent reference over random launches in both render modes;
// row clips cut a rectangle into bands without moving a texel; transparency; the channel pool shared with the line blitter; the status bits; reset; the state hash.
#include "ppu.h"
#include "display.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using namespace ZeroPoint;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

// ppuasm of: DP = $9000; PALETTE16; loop: JMR loop
static const uint8_t kPaletteProgram[] = {
    0xe2, 0x3f, 0xe6, 0x00, 0xe3, 0xbf, 0xe7, 0x90, 0xf5, 0x00, 0xe0, 0x3e,
    0xe1, 0xbe, 0xe4, 0x0a, 0xe5, 0x00, 0xf7, 0x00
};

static const Color32 kProbe = 0x112233FF;   // a colour both render modes keep as it is (the palette's colours differ from it)

// ppuasm of: SETDP R20; (MOVDP R3+k; ADD DP, R2) twelve times; MOVDP R15 (the launch at $0248); HLT. R20 = $0230, R2 = 2, R3..R14 = the port words, R15 = 1.
static const uint8_t kLaunchProgram[] = {0xf2, 0x50, 0xf3, 0x0c, 0xaf, 0xc2, 0xf3, 0x10, 0xaf, 0xc2, 0xf3, 0x14, 0xaf, 0xc2, 0xf3, 0x18, 0xaf, 0xc2, 0xf3, 0x1c, 0xaf, 0xc2, 0xf3, 0x20, 0xaf, 0xc2, 0xf3, 0x24, 0xaf, 0xc2, 0xf3, 0x28, 0xaf, 0xc2, 0xf3, 0x2c, 0xaf, 0xc2, 0xf3, 0x30, 0xaf, 0xc2, 0xf3, 0x34, 0xaf, 0xc2, 0xf3, 0x38, 0xaf, 0xc2, 0xf3, 0x3c, 0xe0, 0x3e, 0xe1, 0xbe, 0xe4, 0x34, 0xe5, 0x00, 0xf7, 0x00};

static int popcount4(uint8_t v) { return ((v >> 0) & 1) + ((v >> 1) & 1) + ((v >> 2) & 1) + ((v >> 3) & 1); }
static void word(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }
static void run(PPU& ppu, int cycles) { for (int i = 0; i < cycles; i++) ppu.tick(); }

struct Params { uint16_t src, stride, u0, v0, du, dv, x, y, w, h, clip0, clip1; };
static void launchScaled(PPU& ppu, const Params& p) {
    word(ppu, 0x0230, p.src); word(ppu, 0x0232, p.stride); word(ppu, 0x0234, p.u0); word(ppu, 0x0236, p.v0);
    word(ppu, 0x0238, p.du); word(ppu, 0x023A, p.dv); word(ppu, 0x023C, p.x); word(ppu, 0x023E, p.y);
    word(ppu, 0x0240, p.w); word(ppu, 0x0242, p.h); word(ppu, 0x0244, p.clip0); word(ppu, 0x0246, p.clip1);
    ppu.writeMemory(0x0248, 1);
}
static void lineLaunch(PPU& ppu, uint16_t src, int16_t x, uint16_t y, uint16_t count) {
    word(ppu, 0x0340, src); word(ppu, 0x0342, static_cast<uint16_t>(x)); word(ppu, 0x0344, y); word(ppu, 0x0346, count);
    ppu.writeMemory(0x0348, 1);
}

// The independent reference: the rectangle's pixels as colour indices (-1 = not written), straight from the definition in docs/ppu.md "Scaled blit".
static int expectIndex(const std::vector<uint8_t>& mem, const Params& p, int sx, int sy) {
    const int x0 = static_cast<int16_t>(p.x), y0 = static_cast<int16_t>(p.y);
    const int c0 = static_cast<int16_t>(p.clip0), c1 = static_cast<int16_t>(p.clip1);
    const int w = p.w > 1024 ? 1024 : p.w;
    if (sy < 0 || sy >= 256 || sy < y0 || sy >= y0 + p.h || sy < c0 || sy >= c1) return -1;
    if (sx < 0 || sx >= 256 || sx < x0 || sx >= x0 + w) return -1;
    const int64_t i = sx - x0, j = sy - y0;
    const int64_t u = ((static_cast<int64_t>(p.u0) + i * static_cast<int16_t>(p.du)) % 65536 + 65536) % 65536;
    const int64_t v = ((static_cast<int64_t>(p.v0) + j * static_cast<int16_t>(p.dv)) % 65536 + 65536) % 65536;
    const int64_t col = u >> 8, row = v >> 8;
    const int64_t addr = (static_cast<int64_t>(p.src) + row * p.stride + (col >> 1)) % 65536;
    const uint8_t b = mem[addr];
    return (col & 1) ? (b & 0x0F) : (b >> 4);
}
static uint64_t expectCost(const Params& p) {
    const int y0 = static_cast<int16_t>(p.y);
    int lo = y0, hi = y0 + p.h;
    if (static_cast<int16_t>(p.clip0) > lo) lo = static_cast<int16_t>(p.clip0);
    if (static_cast<int16_t>(p.clip1) < hi) hi = static_cast<int16_t>(p.clip1);
    if (lo < 0) lo = 0;
    if (hi > 256) hi = 256;
    const uint64_t rows = hi > lo ? hi - lo : 0;
    return 8 + rows * (p.w > 1024 ? 1024 : p.w);
}

int main() {
    Display display;
    PPU ppu;
    ppu.setDisplay(&display);
    display.setRenderMode(RenderMode::RGBA16);

    // palette: 16 entries; 0 and 5 transparent (alpha 0), the rest distinct opaque colours
    uint16_t pal[16];
    for (int i = 0; i < 16; i++) pal[i] = static_cast<uint16_t>(((i * 2 + 1) << 11) | ((31 - i * 2) << 6) | (((i * 7) & 31) << 1) | 1);
    pal[0] = 0x0000; pal[5] = 0x7C00;
    for (int i = 0; i < 16; i++) { ppu.writeMemory(0x9000 + 2 * i, pal[i] & 0xFF); ppu.writeMemory(0x9001 + 2 * i, pal[i] >> 8); }
    ppu.loadMicrocode(kPaletteProgram, sizeof kPaletteProgram);
    ppu.start();
    run(ppu, 200);

    // ---- the port is off until $0362 bit 2: plain memory, a write to $0248 launches nothing ----
    std::printf("== opt-in ==\n");
    for (int i = 0; i < 16; i++) display.setPixel32(i, 4, 0x112233FF);
    const Color32 sentinel = display.getPixel(0, 4);
    ppu.writeMemory(0x2000, 0x12);
    Params q = {0x2000, 1, 0, 0, 0x0100, 0, 2, 4, 4, 1, 0, 256};
    launchScaled(ppu, q);
    check(ppu.readMemory(0x0230) == 0x00 && ppu.readMemory(0x0231) == 0x20, "off: the port words read back what was written (plain memory)");
    check(ppu.readMemory(0x024A) == 0, "off: $024A is plain memory (0)");
    run(ppu, 40);
    check(display.getPixel(2, 4) == sentinel, "off: no launch");

    ppu.writeMemory(0x0362, 0x04);
    check(ppu.readMemory(0x024A) == 0, "on: idle status 0");
    const uint64_t hashOn = ppu.stateHash();
    ppu.writeMemory(0x0362, 0x00);
    ppu.writeMemory(0x0362, 0x04);
    check(ppu.stateHash() == hashOn, "the state hash is a function of the state");

    // ---- the colours: which pixel a palette index gives, learned from the line blitter (trusted by its own test) ----
    std::printf("== timing and a first picture ==\n");
    // source $2000: a 4x2 texel bitmap, stride 2 bytes: row 0 = 1 2 3 4, row 1 = 6 7 8 9
    const uint8_t bmp[] = {0x12, 0x34, 0x67, 0x89};
    for (int i = 0; i < 4; i++) ppu.writeMemory(0x2000 + i, bmp[i]);
    // 2x in x and y: step 128 (0.5 texel a pixel), 8 x 4 pixels at (10, 2)
    q = {0x2000, 2, 0, 0, 0x0080, 0x0080, 10, 2, 8, 4, 0, 256};
    for (int y = 2; y < 6; y++) for (int x = 8; x < 20; x++) display.setPixel32(x, y, kProbe);
    launchScaled(ppu, q);
    check((ppu.readMemory(0x024A) & 0x0F) == 0x01, "status shows one busy channel");
    const int cost = 8 + 4 * 8;
    run(ppu, cost - 1);
    check((ppu.readMemory(0x024A) & 0x0F) == 0x01 && display.getPixel(10, 2) == sentinel, "busy and nothing written a cycle before 8 + rows * width");
    run(ppu, 1);
    check((ppu.readMemory(0x024A) & 0x0F) == 0x00, "free at 8 + rows * width");
    // pixel (10 + i, 2 + j) is texel (i / 2, j / 2): rows 0,0,1,1 of the bitmap
    int drawn = 0;
    for (int j = 0; j < 4; j++) for (int i = 0; i < 8; i++) {
        const int idx = (bmp[(j / 2) * 2 + (i / 2) / 2] >> (((i / 2) & 1) ? 0 : 4)) & 15;
        const Color32 got = display.getPixel(10 + i, 2 + j);
        drawn += idx != 0;
        if (idx == 0) { if (got != sentinel) { check(false, "a transparent texel left the framebuffer alone"); break; } }
    }
    check(drawn == 4 * 8, "every texel of the bitmap is opaque here (so 32 pixels were drawn)");
    check(display.getPixel(10, 2) == display.getPixel(11, 2) && display.getPixel(10, 2) == display.getPixel(10, 3) && display.getPixel(12, 2) != display.getPixel(10, 2), "each texel is a 2 x 2 block");

    // ---- random launches against the reference, both render modes ----
    std::mt19937 rng(20261215);
    std::vector<uint8_t> mem(65536);
    for (uint32_t a = 0x4000; a < 0x8000; a++) { mem[a] = static_cast<uint8_t>(rng()); ppu.writeMemory(a, mem[a]); }
    // which rows are writable (the rolling window) and what each palette index looks like in each mode
    for (int mode = 0; mode < 2; mode++) {
        std::printf("== random launches, %s ==\n", mode == 0 ? "RGBA16" : "RGBA32");
        display.setRenderMode(mode == 0 ? RenderMode::RGBA16 : RenderMode::RGBA32);
        std::vector<int> rows;
        for (int y = 0; y < 256; y++) {
            display.setPixel32(0, y, kProbe);
            if (display.getPixel(0, y) != 0) rows.push_back(y);
        }
        check(!rows.empty(), "some rows are in the window");
        const int rowLo = rows.empty() ? 0 : rows.front(), rowHi = rows.empty() ? 0 : rows.back() + 1;
        // a one pixel line blit per palette index gives its colour in this mode; 0xFFFFFFFF stays "transparent"
        Color32 colour[16];
        const int probeRow = rowLo;
        for (int k = 0; k < 16; k++) {
            ppu.writeMemory(0x3000, static_cast<uint8_t>(k << 4));
            display.setPixel32(0, probeRow, kProbe);
            lineLaunch(ppu, 0x3000, 0, probeRow, 1);
            run(ppu, 20);
            colour[k] = display.getPixel(0, probeRow);
        }
        display.setPixel32(0, probeRow, kProbe);
        const Color32 untouched = display.getPixel(0, probeRow);
                int cases = 0, mismatched = 0, timingBad = 0, drew = 0;
        for (int n = 0; n < 4000; n++) {
            Params p;
            p.src = static_cast<uint16_t>(0x4000 + rng() % 0x800);
            p.stride = static_cast<uint16_t>(rng() % 65);
            p.u0 = static_cast<uint16_t>(rng() & 0xFFFF);
            p.v0 = static_cast<uint16_t>(rng() & 0xFFFF);
            const bool unit = rng() % 3 == 0;                                  // a third of them one texel a pixel (the unscaled case), the rest any step up to 4 texels
            p.du = static_cast<uint16_t>(unit ? (rng() % 2 ? 0x0100 : 0xFF00) : static_cast<int>(rng() % 2049) - 1024);
            p.dv = static_cast<uint16_t>(unit ? (rng() % 2 ? 0x0100 : 0xFF00) : static_cast<int>(rng() % 2049) - 1024);
            p.x = static_cast<uint16_t>(static_cast<int>(rng() % 340) - 60);
            p.y = static_cast<uint16_t>(rowLo + static_cast<int>(rng() % 30) - 12);
            p.w = static_cast<uint16_t>(1 + rng() % 300);
            p.h = static_cast<uint16_t>(1 + rng() % 24);
            p.clip0 = static_cast<uint16_t>(rowLo - 3 + static_cast<int>(rng() % 24));
            p.clip1 = static_cast<uint16_t>(static_cast<int>(p.clip0) + static_cast<int>(rng() % 30));
            if (rng() % 5 == 0) { p.clip0 = 0x8000; p.clip1 = 0x7FFF; }       // "no clip" the way a program says it
            if (rng() % 7 == 0) p.w = static_cast<uint16_t>(1024 + rng() % 500);   // wider than the port takes
            // the rows the rectangle can touch are the window's: put a sentinel there
            for (int y = rowLo; y < rowHi; y++) for (int x = 0; x < 256; x += 1) display.setPixel32(x, y, kProbe);
            launchScaled(ppu, p);
            const uint64_t cost2 = expectCost(p);
            if (cost2 > 1) {
                run(ppu, static_cast<int>(std::min<uint64_t>(cost2, 300000)) - 1);
                if ((ppu.readMemory(0x024A) & 0x0F) != 0x01) timingBad++;
                run(ppu, 1);
            } else run(ppu, 1);
            if ((ppu.readMemory(0x024A) & 0x0F) != 0x00) timingBad++;
            cases++;
            bool bad = false;
            for (int y = rowLo; y < rowHi && !bad; y++) for (int x = 0; x < 256; x++) {
                const int idx = expectIndex(mem, p, x, y);
                Color32 want = untouched;
                if (idx >= 0 && (pal[idx] & 1)) { want = colour[idx]; drew++; }
                if (display.getPixel(x, y) != want) { bad = true; break; }
            }
            if (bad) { mismatched++; if (mismatched <= 3) std::printf("    case %d: src %04X stride %u u0 %04X v0 %04X du %d dv %d x %d y %d w %u h %u clip %d..%d\n", n, p.src, p.stride, p.u0, p.v0, static_cast<int16_t>(p.du), static_cast<int16_t>(p.dv), static_cast<int16_t>(p.x), static_cast<int16_t>(p.y), p.w, p.h, static_cast<int16_t>(p.clip0), static_cast<int16_t>(p.clip1)); }
        }
        std::printf("    %d launches, %d pixels drawn\n", cases, drew);
        check(mismatched == 0, "every pixel of every launch matches the reference");
        check(timingBad == 0, "every launch is busy until 8 + rows * width and free then");
        check(drew > 100000, "the launches drew a lot (the comparison is not empty)");
    }
    display.setRenderMode(RenderMode::RGBA16);

    // ---- a rectangle cut into row bands lands where the whole one does ----
    std::printf("== clipping into bands ==\n");
    {
        std::vector<uint8_t> m2 = mem;
        Params p = {0x4100, 40, 0x0300, 0x0100, 0x00B0, 0x00C0, 20, 0, 90, 16, 0x8000, 0x7FFF};
        std::vector<int> rows;
        for (int y = 0; y < 256; y++) { display.setPixel32(0, y, kProbe); if (display.getPixel(0, y) != 0) rows.push_back(y); }
        const int a = rows.front(), b = rows.front() + 8;
        p.y = static_cast<uint16_t>(a - 3);
        auto snapshot = [&](std::vector<Color32>& out) { out.clear(); for (int y = a; y < a + 8; y++) for (int x = 0; x < 256; x++) out.push_back(display.getPixel(x, y)); };
        for (int y = a; y < a + 8; y++) for (int x = 0; x < 256; x++) display.setPixel32(x, y, kProbe);
        launchScaled(ppu, p); run(ppu, 8 + 16 * 90 + 2);
        std::vector<Color32> whole; snapshot(whole);
        for (int y = a; y < a + 8; y++) for (int x = 0; x < 256; x++) display.setPixel32(x, y, kProbe);
        Params lo = p, hi = p;
        lo.clip0 = static_cast<uint16_t>(a); lo.clip1 = static_cast<uint16_t>(a + 4);
        hi.clip0 = static_cast<uint16_t>(a + 4); hi.clip1 = static_cast<uint16_t>(b);
        launchScaled(ppu, lo); launchScaled(ppu, hi); run(ppu, 8 + 16 * 90 + 2);
        std::vector<Color32> parts; snapshot(parts);
        check(whole == parts && !whole.empty(), "two clipped halves draw what the whole rectangle draws (j counts from the rectangle's top, not the clip)");
    }

    // ---- a PPU program launches it with MOVDP, and the batched executor makes the same machine as stepping ----
    std::printf("== launched by a PPU program ==\n");
    {
        Display dA, dB;
        PPU a, b;
        PPU* ppus[2] = {&a, &b};
        Display* disps[2] = {&dA, &dB};
        for (int k = 0; k < 2; k++) {
            ppus[k]->setDisplay(disps[k]);
            disps[k]->setRenderMode(RenderMode::RGBA16);
            for (int i = 0; i < 16; i++) { ppus[k]->writeMemory(0x9000 + 2 * i, pal[i] & 0xFF); ppus[k]->writeMemory(0x9001 + 2 * i, pal[i] >> 8); }
            ppus[k]->loadMicrocode(kPaletteProgram, sizeof kPaletteProgram);
            ppus[k]->start();
            for (int i = 0; i < 200; i++) ppus[k]->tick();
            for (uint32_t addr = 0x4000; addr < 0x8000; addr++) ppus[k]->writeMemory(addr, mem[addr]);
            ppus[k]->loadMicrocode(kLaunchProgram, sizeof kLaunchProgram, 0);
            ppus[k]->writeMemory(0x0362, 0x04);                       // loading a program turned it off: a program turns the port on itself
            const uint16_t w[12] = {0x4100, 40, 0x0300, 0x0100, 0x00B0, 0x00C0, 20, 2, 90, 6, 0x8000, 0x7FFF};
            ppus[k]->setRegister(2, 2); ppus[k]->setRegister(15, 1); ppus[k]->setRegister(20, 0x0230);
            for (int i = 0; i < 12; i++) ppus[k]->setRegister(3 + i, w[i]);
            ppus[k]->setExecutionPointer(0);
            for (int y = 0; y < 8; y++) for (int x = 0; x < 256; x++) disps[k]->setPixel32(x, y, kProbe);
        }
        for (int i = 0; i < 700; i++) a.tick();
        for (uint32_t done = 0; done < 700;) done += b.runBatch(700 - done);
        int drawn = 0;
        for (int y = 2; y < 8; y++) for (int x = 20; x < 110; x++) drawn += dA.getPixel(x, y) != dA.getPixel(0, 0);
        check(drawn > 300, "the program's MOVDP stores launched a blit that drew");
        bool same = true;
        for (int y = 0; y < 8; y++) for (int x = 0; x < 256; x++) same = same && dA.getPixel(x, y) == dB.getPixel(x, y);
        check(same && a.stateHash() == b.stateHash(), "stepped (tick) and batched (runBatch) end in the same machine: pixels and state hash");
    }

    // ---- retire order: a small blit launched after a big one lands on top, though it would finish first ----
    std::printf("== launch order ==\n");
    {
        run(ppu, 30000);
        std::vector<int> rows;
        for (int y = 0; y < 256; y++) { display.setPixel32(0, y, kProbe); if (display.getPixel(0, y) != 0) rows.push_back(y); }
        const int r0 = rows.front();
        for (int x = 0; x < 64; x++) display.setPixel32(x, r0 + 2, kProbe);
        const Color32 sent = display.getPixel(60, r0 + 2);     // what the probe colour is in this render mode
        const uint8_t one[] = {0x11, 0x11}, two[] = {0x22, 0x22};
        for (int i = 0; i < 20; i++) ppu.writeMemory(0x4200 + i, one[0]);       // 40 texels of index 1
        for (int i = 0; i < 2; i++) ppu.writeMemory(0x4300 + i, two[i]);
        Params big = {0x4200, 0, 0, 0, 0x0100, 0, 0, static_cast<uint16_t>(r0 + 2), 40, 1, 0x8000, 0x7FFF};     // texel index 1 across 40 pixels: cost 48
        Params small = {0x4300, 0, 0, 0, 0x0100, 0, 10, static_cast<uint16_t>(r0 + 2), 4, 1, 0x8000, 0x7FFF};   // texel index 2 across 4 pixels at x = 10: cost 12
        launchScaled(ppu, big);
        launchScaled(ppu, small);
        run(ppu, 20);
        check(display.getPixel(10, r0 + 2) == sent && (ppu.readMemory(0x024A) & 0x0F) == 0x03, "20 cycles in the small one is not done: it waits for the big one");
        run(ppu, 28);
        check(popcount4(ppu.readMemory(0x024A)) == 1 && display.getPixel(5, r0 + 2) != sent && display.getPixel(10, r0 + 2) == display.getPixel(5, r0 + 2),
              "the big one has retired at 48 (its colour is there), the small one has not");
        run(ppu, 1);
        check((ppu.readMemory(0x024A) & 0x0F) == 0x00, "the small one retires the cycle after: both done");
        const Color32 c1 = display.getPixel(5, r0 + 2), c2 = display.getPixel(10, r0 + 2);
        check(c1 != c2 && display.getPixel(14, r0 + 2) == c1 && display.getPixel(13, r0 + 2) == c2, "the small sprite's texels (index 2) are on top of the big one's (index 1), which shows around it");
    }

    // ---- the four channels are shared with the line blitter; the status bit; reset ----
    std::printf("== channels ==\n");
    {
        Params p = {0x4000, 8, 0, 0, 0x0100, 0x0100, 0, 0, 200, 40, 0x8000, 0x7FFF};
        run(ppu, 20000);
        ppu.writeMemory(0x024A, 0);
        launchScaled(ppu, p);
        lineLaunch(ppu, 0x2000, 0, 6, 200);
        launchScaled(ppu, p);
        lineLaunch(ppu, 0x2000, 0, 6, 200);
        check((ppu.readMemory(0x024A) & 0x8F) == 0x0F, "two scaled and two line launches fill the four channels, no overrun yet");
        launchScaled(ppu, p);
        check((ppu.readMemory(0x024A) & 0x80) != 0, "a fifth is dropped and sets the sticky bit");
        check((ppu.readMemory(0x034A) & 0x80) == 0, "(the line blitter's own bit is not the scaled one)");
        ppu.writeMemory(0x024A, 0);
        check((ppu.readMemory(0x024A) & 0x80) == 0, "a write to $024A clears it");
        run(ppu, 20000);
        check((ppu.readMemory(0x024A) & 0x0F) == 0, "the channels drain");
        ppu.reset();
        ppu.writeMemory(0x0230, 0x55);
        check(ppu.readMemory(0x0230) == 0x55 && ppu.readMemory(0x024A) == 0, "after a reset the port is off again (plain memory)");
    }

    std::printf(failures ? "FAILED (%d)\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
