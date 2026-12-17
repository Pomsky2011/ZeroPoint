// The rev 17 PPU accelerators (docs/ppu.md): the divide window of the math port, and the three draw engines on the line blitter's channels - the affine blit ($0270),
// the fill ($02A0) and the line / triangle rasteriser ($02C0), all opt-in with $0362 bit 3. Checks: off = plain memory; every pixel of random launches against an
// independent reference in both render modes; exact timing; the channel pool and status bits; triangles by property (a shared edge is covered exactly once, the winding does
// not matter, the interior is the geometric one); lines by property; divide against 64-bit arithmetic including the edge cases; the state hash.
#include "ppu.h"
#include "display.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace ZeroPoint;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}
static void word(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }
static uint16_t rword(const PPU& ppu, uint16_t addr) { return static_cast<uint16_t>(ppu.readMemory(addr) | (ppu.readMemory(addr + 1) << 8)); }
static void run(PPU& ppu, uint64_t cycles) { for (uint64_t i = 0; i < cycles; i++) ppu.tick(); }

static const Color32 kProbe = 0x112233FF;

// independent copy of the palette expansion
static uint32_t expand16(uint16_t p) {
    const uint8_t r5 = (p >> 1) & 31, g5 = (p >> 6) & 31, b5 = (p >> 11) & 31;
    return (static_cast<uint32_t>((r5 << 3) | (r5 >> 2)) << 24) | (static_cast<uint32_t>((g5 << 3) | (g5 >> 2)) << 16) | (static_cast<uint32_t>((b5 << 3) | (b5 >> 2)) << 8) | ((p & 1) ? 0xFFu : 0u);
}

// SETDP R2, PALETTE256, SETDP R3, PALETTE16, JMR (at 8): the 256-entry palette from the table R2 names (in the render mode's entry format), the 16-entry one from R3's (always 16-bit words)
static const uint8_t kPalProgram[] = {0xF2, 0x08, 0xF6, 0x00, 0xF2, 0x0C, 0xF5, 0x00, 0xF7, 0x00};

struct Rig {
    Display display;
    PPU ppu;
    std::vector<uint8_t> mem;
    uint16_t pal[256];
    explicit Rig(RenderMode mode) : mem(65536, 0) {
        ppu.setDisplay(&display);
        display.setRenderMode(mode);
        for (int i = 0; i < 256; i++) {
            pal[i] = static_cast<uint16_t>((((i * 13 + 5) & 31) << 11) | (((i * 7 + 2) & 31) << 6) | (((i * 5 + 9) & 31) << 1) | 1);
            if (i % 16 == 0 || i == 5 || i == 77) pal[i] &= ~1u;   // alpha 0: transparent
            ppu.writeMemory(0x9000 + 2 * i, pal[i] & 0xFF); ppu.writeMemory(0x9001 + 2 * i, pal[i] >> 8);
        }
        if (mode == RenderMode::RGBA32) {   // 256 entries of RRGGBBAA, R first in memory
            for (int i = 0; i < 256; i++) { const uint32_t c = expand16(pal[i]); for (int b = 0; b < 4; b++) ppu.writeMemory(0x9000 + 4 * i + b, static_cast<uint8_t>(c >> (24 - 8 * b))); }
        }
        ppu.loadMicrocode(kPalProgram, sizeof kPalProgram);
        for (int i = 0; i < 16; i++) { ppu.writeMemory(0xA000 + 2 * i, pal[i] & 0xFF); ppu.writeMemory(0xA001 + 2 * i, pal[i] >> 8); }
        ppu.setRegister(2, 0x9000); ppu.setRegister(3, 0xA000); ppu.setRegister(62, 8);
        ppu.start();
        run(ppu, 600);
        ppu.writeMemory(0x0362, 0x0A);   // math (bit 1) and the draw ports (bit 3)
    }
    uint32_t palColor(int idx16, bool is256) const { return expand16(pal[is256 ? idx16 : idx16 & 15]); }   // in RGBA32 mode the 16-entry palette is the 16-bit one too (PALETTE16 reads 16-bit words)
    void fillMem(uint32_t seed) { std::mt19937 r(seed); for (uint32_t a = 0x4000; a < 0x8000; a++) { mem[a] = static_cast<uint8_t>(r()); ppu.writeMemory(static_cast<uint16_t>(a), mem[a]); } }
    void probeWindow() { for (int y = 0; y < 256; y++) if (display.isRowWritable(y)) for (int x = 0; x < 256; x++) display.setPixel32(x, y, kProbe); }
    void windowRows(int& lo, int& hi) const { lo = 0; while (lo < 256 && !display.isRowWritable(lo)) lo++; hi = lo; while (hi < 256 && display.isRowWritable(hi)) hi++; }
    bool busy() const { return (ppu.readMemory(0x029C) & 0x0F) != 0; }
    void drain() { for (int g = 0; busy() && g < 400000; g++) ppu.tick(); }
};

// what a colour looks like once stored: RGBA16 keeps the 16-bit form, RGBA32 the colour itself
static uint32_t stored(RenderMode m, uint32_t c) { return m == RenderMode::RGBA16 ? Display::color32To16(c) : c; }
static uint32_t read(Rig& r, int x, int y, RenderMode m) { const Color32 c = r.display.getPixel(x, y); return m == RenderMode::RGBA16 ? Display::color32To16(c) : c; }

// ---- reference: affine -------------------------------------------------------------------------------------------------------------------------------------------
struct Aff { uint16_t src, stride; int32_t u0, v0, dudx, dvdx, dudy, dvdy; int x, y; int w, h; uint16_t flags; int clip0, clip1; };
static void launchAff(PPU& ppu, const Aff& a) {
    word(ppu, 0x0270, a.src); word(ppu, 0x0272, a.stride);
    const int32_t v[6] = {a.u0, a.v0, a.dudx, a.dvdx, a.dudy, a.dvdy};
    for (int k = 0; k < 6; k++) { word(ppu, static_cast<uint16_t>(0x0274 + 4 * k), static_cast<uint16_t>(static_cast<uint32_t>(v[k]) & 0xFFFF)); word(ppu, static_cast<uint16_t>(0x0276 + 4 * k), static_cast<uint16_t>(static_cast<uint32_t>(v[k]) >> 16)); }
    word(ppu, 0x028C, static_cast<uint16_t>(a.x)); word(ppu, 0x028E, static_cast<uint16_t>(a.y)); word(ppu, 0x0290, static_cast<uint16_t>(a.w)); word(ppu, 0x0292, static_cast<uint16_t>(a.h));
    word(ppu, 0x0294, a.flags); word(ppu, 0x0296, static_cast<uint16_t>(a.clip0)); word(ppu, 0x0298, static_cast<uint16_t>(a.clip1));
    ppu.writeMemory(0x029A, 1);
}
// the colour (32-bit RGBA) the launch writes at screen pixel (sx, sy), or -1
static int64_t affPixel(const Rig& r, const Aff& a, RenderMode mode, int sx, int sy) {
    const int w = std::min(a.w, 1024);
    if (sy < 0 || sy >= 256 || sx < 0 || sx >= 256 || sy < a.y || sy >= a.y + a.h || sy < a.clip0 || sy >= a.clip1 || sx < a.x || sx >= a.x + w) return -1;
    const int64_t i = sx - a.x, j = sy - a.y;
    const uint32_t u = static_cast<uint32_t>(a.u0 + i * a.dudx + j * a.dudy), v = static_cast<uint32_t>(a.v0 + i * a.dvdx + j * a.dvdy);
    int tx = static_cast<int32_t>(u) >> 16, ty = static_cast<int32_t>(v) >> 16;
    const int wlog = a.flags & 15, hlog = (a.flags >> 4) & 15;
    if (a.flags & 0x100) { if (tx < 0 || tx >= (1 << wlog) || ty < 0 || ty >= (1 << hlog)) return -1; }
    else { tx &= (1 << wlog) - 1; ty &= (1 << hlog) - 1; }
    const unsigned fmt = (a.flags >> 9) & 3;
    const uint32_t row = static_cast<uint32_t>(a.src) + static_cast<uint32_t>(ty) * a.stride;
    auto m = [&](uint32_t addr) { return r.mem[addr & 0xFFFF]; };
    uint32_t c;
    if (fmt == 0) { const uint8_t b = m(row + (tx >> 1)); c = r.palColor((tx & 1) ? (b & 15) : (b >> 4), false); }
    else if (fmt == 1) c = r.palColor(m(row + tx), true);
    else if (fmt == 2) c = expand16(static_cast<uint16_t>(m(row + 2 * tx) | (m(row + 2 * tx + 1) << 8)));
    else c = (static_cast<uint32_t>(m(row + 4 * tx)) << 24) | (static_cast<uint32_t>(m(row + 4 * tx + 1)) << 16) | (static_cast<uint32_t>(m(row + 4 * tx + 2)) << 8) | m(row + 4 * tx + 3);
    (void)mode;
    return (c & 0xFF) == 0 ? -1 : static_cast<int64_t>(c);
}
static uint64_t affCost(const Aff& a) {
    const int lo = std::max({a.y, a.clip0, 0}), hi = std::min({a.y + a.h, a.clip1, 256});
    return 12 + static_cast<uint64_t>(hi > lo ? hi - lo : 0) * std::min(a.w, 1024);
}

// ---- reference: fill ---------------------------------------------------------------------------------------------------------------------------------------------
struct Fill { int x, y, w, h; uint32_t c0, c1; uint16_t flags; int clip0, clip1; };
static void launchFill(PPU& ppu, const Fill& f) {
    word(ppu, 0x02A0, static_cast<uint16_t>(f.x)); word(ppu, 0x02A2, static_cast<uint16_t>(f.y)); word(ppu, 0x02A4, static_cast<uint16_t>(f.w)); word(ppu, 0x02A6, static_cast<uint16_t>(f.h));
    word(ppu, 0x02A8, f.c0 & 0xFFFF); word(ppu, 0x02AA, f.c0 >> 16); word(ppu, 0x02AC, f.c1 & 0xFFFF); word(ppu, 0x02AE, f.c1 >> 16);
    word(ppu, 0x02B0, f.flags); word(ppu, 0x02B2, static_cast<uint16_t>(f.clip0)); word(ppu, 0x02B4, static_cast<uint16_t>(f.clip1));
    ppu.writeMemory(0x02B6, 1);
}
static int64_t fillPixel(const Fill& f, int sx, int sy) {
    const int w = std::min(f.w, 1024);
    if (sy < 0 || sy >= 256 || sx < 0 || sx >= 256 || sy < f.y || sy >= f.y + f.h || sy < f.clip0 || sy >= f.clip1 || sx < f.x || sx >= f.x + w) return -1;
    uint32_t c0 = f.c0, c1 = f.c1;
    if (f.flags & 8) { c0 = expand16(static_cast<uint16_t>(f.c0)); c1 = expand16(static_cast<uint16_t>(f.c1)); }
    const int i = sx - f.x, j = sy - f.y;
    int k = 0, n = 0;
    switch (f.flags & 3) { case 1: k = j; n = f.h - 1; break; case 2: k = i; n = w - 1; break; case 3: k = i + j; n = w + f.h - 2; break; default: break; }
    uint32_t c = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        const int a = (c0 >> sh) & 255, b = (c1 >> sh) & 255;
        const int v = ((f.flags & 3) == 0 || n <= 0) ? a : a + ((b - a) * k) / n;
        c |= static_cast<uint32_t>(v) << sh;
    }
    if ((c & 0xFF) == 0 && !(f.flags & 16)) return -1;
    return c;
}

// ---- line / triangle launch --------------------------------------------------------------------------------------------------------------------------------------
struct Tri { uint16_t flags; int x0, y0, x1, y1, x2, y2; uint32_t color; int clip0, clip1; };
static void launchTri(PPU& ppu, const Tri& t) {
    word(ppu, 0x02C0, t.flags);
    const int v[6] = {t.x0, t.y0, t.x1, t.y1, t.x2, t.y2};
    for (int k = 0; k < 6; k++) word(ppu, static_cast<uint16_t>(0x02C2 + 2 * k), static_cast<uint16_t>(v[k]));
    word(ppu, 0x02CE, t.color & 0xFFFF); word(ppu, 0x02D0, t.color >> 16); word(ppu, 0x02D2, static_cast<uint16_t>(t.clip0)); word(ppu, 0x02D4, static_cast<uint16_t>(t.clip1));
    ppu.writeMemory(0x02D6, 1);
}

// the set of screen pixels (rows lo..hi) that differ from the probe
static std::vector<uint8_t> drawn(Rig& r, RenderMode m, int lo, int hi) {
    std::vector<uint8_t> s(256 * 256, 0);
    const uint32_t probe = read(r, 0, lo, m) == 0 ? 0 : stored(m, kProbe);
    (void)probe;
    for (int y = lo; y < hi; y++) for (int x = 0; x < 256; x++) s[y * 256 + x] = read(r, x, y, m) != stored(m, kProbe);
    return s;
}

int main() {
    for (const RenderMode mode : {RenderMode::RGBA16, RenderMode::RGBA32}) {
        const char* mname = mode == RenderMode::RGBA16 ? "RGBA16" : "RGBA32";
        std::printf("######## %s ########\n", mname);
        Rig r(mode);
        PPU& ppu = r.ppu;
        int rowLo, rowHi;
        r.windowRows(rowLo, rowHi);
        const int span = rowHi - rowLo;   // 16 rows in RGBA16, 8 in RGBA32

        std::printf("== %s: the ports are plain memory with $0362 bit 3 off\n", mname);
        ppu.writeMemory(0x0362, 0x02);
        r.probeWindow();
        word(ppu, 0x02A4, 5); word(ppu, 0x02A6, 3);
        Fill f0 = {10, rowLo + 1, 20, 4, 0xFF0000FF, 0, 0, 0, 256};
        launchFill(ppu, f0);
        run(ppu, 100);
        check(read(r, 12, rowLo + 2, mode) == stored(mode, kProbe), "off: a write to the fill GO word launches nothing");
        check(rword(ppu, 0x02A4) == 20, "off: the words read back what was written");
        check(ppu.readMemory(0x029C) == 0 && ppu.readMemory(0x02B8) == 0 && ppu.readMemory(0x02D8) == 0, "off: the status words are plain memory (0)");
        ppu.writeMemory(0x0362, 0x0A);

        std::printf("== %s: fill\n", mname);
        {
            Fill f = {10, rowLo + 1, 20, 4, 0xFF0000FF, 0, 0, 0, 256};
            r.probeWindow();
            launchFill(ppu, f);
            check((ppu.readMemory(0x02B8) & 0x0F) == 0x01, "status shows one busy channel");
            run(ppu, 8 + 4 * 5 - 1);
            check((ppu.readMemory(0x02B8) & 0x0F) == 0x01 && read(r, 10, rowLo + 1, mode) == stored(mode, kProbe), "busy, nothing written, a cycle before 8 + rows * ceil(width / 4)");
            run(ppu, 1);
            check((ppu.readMemory(0x02B8) & 0x0F) == 0 && read(r, 10, rowLo + 1, mode) == stored(mode, 0xFF0000FF), "free and drawn after it");
        }
        int cases = 0, bad = 0, timingBad = 0, pixels = 0;
        std::mt19937 rng(mode == RenderMode::RGBA16 ? 1 : 2);
        for (int n = 0; n < 1200; n++) {
            Fill f;
            f.x = static_cast<int>(rng() % 340) - 60; f.y = rowLo + static_cast<int>(rng() % 20) - 8; f.w = 1 + static_cast<int>(rng() % 300); f.h = 1 + static_cast<int>(rng() % 14);
            f.c0 = static_cast<uint32_t>(rng()); f.c1 = static_cast<uint32_t>(rng());
            f.flags = static_cast<uint16_t>((rng() % 4) | ((rng() % 3 == 0) ? 8 : 0) | ((rng() % 4 == 0) ? 16 : 0));
            if (!(f.flags & 16) && (rng() % 4)) { f.c0 |= 0xFF; f.c1 |= 0xFF; }   // mostly opaque, some alpha
            f.clip0 = rowLo - 2 + static_cast<int>(rng() % 12); f.clip1 = f.clip0 + static_cast<int>(rng() % 16);
            if (rng() % 5 == 0) { f.clip0 = -32768; f.clip1 = 32767; }
            if (rng() % 9 == 0) f.w = 1024 + static_cast<int>(rng() % 100);
            r.probeWindow();
            launchFill(ppu, f);
            const int lo = std::max({f.y, f.clip0, 0}), hi = std::min({f.y + f.h, f.clip1, 256});
            const uint64_t cost = 8 + static_cast<uint64_t>(hi > lo ? hi - lo : 0) * ((std::min(f.w, 1024) + 3) / 4);
            if (cost > 1) { run(ppu, cost - 1); if ((ppu.readMemory(0x02B8) & 0x0F) != 1) timingBad++; run(ppu, 1); } else run(ppu, 1);
            if ((ppu.readMemory(0x02B8) & 0x0F) != 0) timingBad++;
            bool mismatch = false;
            for (int y = rowLo; y < rowHi && !mismatch; y++) for (int x = 0; x < 256; x++) {
                const int64_t w = fillPixel(f, x, y);
                const uint32_t want = w < 0 ? stored(mode, kProbe) : stored(mode, static_cast<uint32_t>(w));
                if (read(r, x, y, mode) != want) { mismatch = true; break; }
                if (w >= 0) pixels++;
            }
            cases++;
            if (mismatch) { bad++; if (bad <= 3) std::printf("    case %d: x %d y %d w %d h %d flags %04X c0 %08X c1 %08X clip %d..%d\n", n, f.x, f.y, f.w, f.h, f.flags, f.c0, f.c1, f.clip0, f.clip1); }
        }
        std::printf("    %d fills, %d pixels\n", cases, pixels);
        check(bad == 0, "every pixel of every fill matches the reference (solid, three gradients, 16-bit colours, alpha 0, clips)");
        check(timingBad == 0, "every fill is busy until 8 + rows * ceil(width / 4)");

        std::printf("== %s: affine blit\n", mname);
        r.fillMem(7);
        cases = bad = timingBad = pixels = 0;
        for (int n = 0; n < 1500; n++) {
            Aff a;
            a.src = static_cast<uint16_t>(0x4000 + rng() % 0x800);
            a.stride = static_cast<uint16_t>(rng() % 40);   // every texel read stays inside the 0x4000-0x7FFF the test mirrors (a 256-row texture of 4-byte texels at stride 39 ends at 0x7500)
            const bool unit = rng() % 4 == 0;
            a.u0 = static_cast<int32_t>(rng()); a.v0 = static_cast<int32_t>(rng());
            if (unit) { a.dudx = 0x10000; a.dvdx = 0; a.dudy = 0; a.dvdy = 0x10000; }
            else { a.dudx = static_cast<int32_t>(rng() % 0x30000) - 0x18000; a.dvdx = static_cast<int32_t>(rng() % 0x30000) - 0x18000; a.dudy = static_cast<int32_t>(rng() % 0x30000) - 0x18000; a.dvdy = static_cast<int32_t>(rng() % 0x30000) - 0x18000; }
            a.x = static_cast<int>(rng() % 340) - 60; a.y = rowLo + static_cast<int>(rng() % 20) - 8; a.w = 1 + static_cast<int>(rng() % 280); a.h = 1 + static_cast<int>(rng() % 14);
            a.flags = static_cast<uint16_t>((rng() % 9) | ((rng() % 9) << 4) | ((rng() % 2) << 8) | ((rng() % 4) << 9));   // widths and heights 1..256 texels
            a.clip0 = rowLo - 2 + static_cast<int>(rng() % 12); a.clip1 = a.clip0 + static_cast<int>(rng() % 16);
            if (rng() % 5 == 0) { a.clip0 = -32768; a.clip1 = 32767; }
            if (rng() % 11 == 0) a.w = 1024 + static_cast<int>(rng() % 100);
            r.probeWindow();
            launchAff(ppu, a);
            const uint64_t cost = affCost(a);
            if (cost > 1) { run(ppu, std::min<uint64_t>(cost, 300000) - 1); if ((ppu.readMemory(0x029C) & 0x0F) != 1) timingBad++; run(ppu, 1); } else run(ppu, 1);
            if ((ppu.readMemory(0x029C) & 0x0F) != 0) timingBad++;
            bool mismatch = false;
            for (int y = rowLo; y < rowHi && !mismatch; y++) for (int x = 0; x < 256; x++) {
                const int64_t w = affPixel(r, a, mode, x, y);
                const uint32_t want = w < 0 ? stored(mode, kProbe) : stored(mode, static_cast<uint32_t>(w));
                if (read(r, x, y, mode) != want) { mismatch = true; break; }
                if (w >= 0) pixels++;
            }
            cases++;
            if (mismatch) { bad++; if (bad <= 3) std::printf("    case %d: src %04X stride %u flags %04X x %d y %d w %d h %d clip %d..%d u0 %08X v0 %08X\n", n, a.src, a.stride, a.flags, a.x, a.y, a.w, a.h, a.clip0, a.clip1, static_cast<uint32_t>(a.u0), static_cast<uint32_t>(a.v0)); }
        }
        std::printf("    %d launches, %d pixels\n", cases, pixels);
        check(bad == 0, "every pixel of every affine launch matches the reference (rotation, scale, flips, wrap and clamp, 4bpp / 8bpp / 16-bit / 32-bit texels)");
        check(timingBad == 0, "every launch is busy until 12 + rows * width");
        check(pixels > 4000 * span, "the launches drew a lot");

        std::printf("== %s: directed boundary cases\n", mname);
        {
            // CLAMP at the exact edge of a texture: an 8 x 4 texture of opaque texels, a 14 x 7 rectangle stepping one texel a pixel from (-3, -2): only the texture's own 8 x 4 pixels draw
            for (int i = 0; i < 64; i++) { ppu.writeMemory(0x5000 + i, 0x11); r.mem[0x5000 + i] = 0x11; }
            Aff a = {0x5000, 4, -3 * 65536, -2 * 65536, 65536, 0, 0, 65536, 20, rowLo, 14, 7, static_cast<uint16_t>(3 | (2 << 4) | 0x100), -32768, 32767};
            r.probeWindow(); launchAff(ppu, a); r.drain(); run(ppu, 4);
            int inside = 0, outside = 0;
            for (int y = rowLo; y < rowLo + 7; y++) for (int x = 20; x < 34; x++) {
                const bool on = read(r, x, y, mode) != stored(mode, kProbe);
                const bool want = (x - 20 - 3) >= 0 && (x - 20 - 3) < 8 && (y - rowLo - 2) >= 0 && (y - rowLo - 2) < 4;
                if (on == want) inside += on; else outside++;
            }
            check(outside == 0 && inside == 32, "CLAMP draws exactly the texture's 8 x 4 texels (the row and column just past its edge are not drawn)");
            // the top-left rule on a diagonal: the pixels whose centres are exactly on it belong to the triangle that has it as a left edge, and to only that one
            Tri lower = {1, 20, rowLo, 28, rowLo + 8, 20, rowLo + 8, 0xFFFFFFFF, -32768, 32767};   // the half below-left of the diagonal: it is the lower triangle's right edge
            Tri upper = {1, 20, rowLo, 28, rowLo, 28, rowLo + 8, 0xFFFFFFFF, -32768, 32767};        // the half above-right: the diagonal is its left edge
            if (span < 9) { lower.y1 = rowLo + 7; lower.y2 = rowLo + 7; upper.y2 = rowLo + 7; lower.x1 = 27; upper.x2 = 27; }
            r.probeWindow(); launchTri(ppu, lower); r.drain(); run(ppu, 4);
            int onLower = 0;
            for (int k = 0; k < 7; k++) onLower += read(r, 20 + k, rowLo + k, mode) != stored(mode, kProbe);
            r.probeWindow(); launchTri(ppu, upper); r.drain(); run(ppu, 4);
            int onUpper = 0;
            for (int k = 0; k < 7; k++) onUpper += read(r, 20 + k, rowLo + k, mode) != stored(mode, kProbe);
            check(onLower == 0 && onUpper == 7, "the diagonal's pixels (centres exactly on the edge) go to the triangle whose left edge it is, and not to the other");
        }

        std::printf("== %s: line and triangle\n", mname);
        {
            // lines: endpoints, count, connectivity, distance from the ideal line
            int lineBad = 0;
            for (int n = 0; n < 400; n++) {
                Tri t = {0, static_cast<int>(rng() % 256), rowLo + static_cast<int>(rng() % span), static_cast<int>(rng() % 256), rowLo + static_cast<int>(rng() % span), 0, 0, 0xFFFFFFFF, -32768, 32767};
                if (rng() % 3 == 0) t.y1 = t.y0;
                if (rng() % 4 == 0) t.x1 = t.x0;
                r.probeWindow();
                launchTri(ppu, t);
                run(ppu, 8 + static_cast<uint64_t>(std::max(std::abs(t.x1 - t.x0), std::abs(t.y1 - t.y0)) + 1));
                const std::vector<uint8_t> s = drawn(r, mode, rowLo, rowHi);
                int count = 0; bool ok = true;
                for (int y = rowLo; y < rowHi; y++) for (int x = 0; x < 256; x++) if (s[y * 256 + x]) {
                    count++;
                    // within half a pixel of the ideal line on the minor axis
                    const double dx = t.x1 - t.x0, dy = t.y1 - t.y0;
                    const double len = std::max(std::fabs(dx), std::fabs(dy));
                    if (len == 0) { ok = ok && x == t.x0 && y == t.y0; continue; }
                    const double k = std::fabs(dx) >= std::fabs(dy) ? (x - t.x0) / dx : (y - t.y0) / dy;
                    const double ix = t.x0 + k * dx, iy = t.y0 + k * dy;
                    ok = ok && std::fabs(ix - x) <= 0.5001 && std::fabs(iy - y) <= 0.5001 && k >= -1e-9 && k <= 1 + 1e-9;
                }
                ok = ok && count == std::max(std::abs(t.x1 - t.x0), std::abs(t.y1 - t.y0)) + 1;
                ok = ok && s[t.y0 * 256 + t.x0] && s[t.y1 * 256 + t.x1];
                if (!ok) lineBad++;
            }
            check(lineBad == 0, "400 lines: both ends drawn, exactly max(dx, dy) + 1 pixels, every pixel within half a pixel of the ideal line");
        }
        {
            int triBad = 0, tris = 0, edgeBad = 0, quads = 0, windBad = 0;
            for (int n = 0; n < 300; n++) {
                Tri t = {1, static_cast<int>(rng() % 200) + 10, rowLo + static_cast<int>(rng() % (span + 8)) - 4, static_cast<int>(rng() % 200) + 10, rowLo + static_cast<int>(rng() % (span + 8)) - 4,
                         static_cast<int>(rng() % 200) + 10, rowLo + static_cast<int>(rng() % (span + 8)) - 4, 0xFFFFFFFF, -32768, 32767};
                r.probeWindow(); launchTri(ppu, t); run(ppu, 20000);
                const std::vector<uint8_t> s = drawn(r, mode, rowLo, rowHi);
                // the same triangle with the other winding
                Tri u = t; std::swap(u.x1, u.x2); std::swap(u.y1, u.y2);
                r.probeWindow(); launchTri(ppu, u); run(ppu, 20000);
                if (drawn(r, mode, rowLo, rowHi) != s) windBad++;
                // the geometric interior: pixels whose centre is strictly inside (by more than 1e-6) are drawn, strictly outside are not
                const double ax = t.x0, ay = t.y0, bx = t.x1, by = t.y1, cx = t.x2, cy = t.y2;
                const double area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
                bool ok = true;
                for (int y = rowLo; y < rowHi && ok; y++) for (int x = 0; x < 256; x++) {
                    const double px = x + 0.5, py = y + 0.5;
                    const double e0 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * (area > 0 ? 1 : -1);
                    const double e1 = ((cx - bx) * (py - by) - (cy - by) * (px - bx)) * (area > 0 ? 1 : -1);
                    const double e2 = ((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) * (area > 0 ? 1 : -1);
                    const double mn = std::min({e0, e1, e2});
                    if (area == 0) { if (s[y * 256 + x]) ok = false; }
                    else if (mn > 1e-6 && !s[y * 256 + x]) { ok = false; break; }
                    else if (mn < -1e-6 && s[y * 256 + x]) { ok = false; break; }
                }
                tris++;
                if (!ok) triBad++;
            }
            check(triBad == 0, "300 triangles: every pixel strictly inside is drawn, every pixel strictly outside is not, a zero-area triangle draws nothing");
            check(windBad == 0, "both windings of a triangle draw the same pixels");
            // a quad split along a diagonal: the two triangles share the edge, no pixel is drawn twice and none is missed
            for (int n = 0; n < 200; n++) {
                const int ax = static_cast<int>(rng() % 100) + 10, ay = rowLo + static_cast<int>(rng() % 3);
                const int bx = ax + 4 + static_cast<int>(rng() % 120), by = ay + static_cast<int>(rng() % 3);
                const int cx = bx + static_cast<int>(rng() % 20) - 10, cy = ay + 2 + static_cast<int>(rng() % (span - 5));
                int dx = ax + static_cast<int>(rng() % 20) - 10, dy = cy + static_cast<int>(rng() % 3) - 1;
                const auto side = [&](int px, int py) { return static_cast<int64_t>(cx - ax) * (py - ay) - static_cast<int64_t>(cy - ay) * (px - ax); };
                if ((side(bx, by) > 0) == (side(dx, dy) > 0)) { dx = ax + cx - dx; dy = ay + cy - dy; }   // reflected through the middle of AC: now on the far side from B
                Tri t1 = {1, ax, ay, bx, by, cx, cy, 0xFFFFFFFF, -32768, 32767}, t2 = {1, ax, ay, cx, cy, dx, dy, 0xFFFFFFFF, -32768, 32767};
                r.probeWindow(); launchTri(ppu, t1); run(ppu, 20000); const std::vector<uint8_t> s1 = drawn(r, mode, rowLo, rowHi);
                r.probeWindow(); launchTri(ppu, t2); run(ppu, 20000); const std::vector<uint8_t> s2 = drawn(r, mode, rowLo, rowHi);
                r.probeWindow(); launchTri(ppu, t1); launchTri(ppu, t2); run(ppu, 40000); const std::vector<uint8_t> both = drawn(r, mode, rowLo, rowHi);
                bool ok = true;
                for (size_t i = 0; i < both.size(); i++) { if (s1[i] && s2[i]) ok = false; if (both[i] != (s1[i] | s2[i])) ok = false; }
                quads++;
                if (!ok) edgeBad++;
            }
            check(edgeBad == 0, "200 triangle pairs sharing an edge: no pixel on both (top-left rule), and both together are exactly the union");
            (void)tris; (void)quads;
        }

        std::printf("== %s: status, channel pool, retire order\n", mname);
        {
            r.probeWindow();
            for (int i = 0; i < 4; i++) { Fill f = {0, rowLo, 256, 4, 0xFF0000FF, 0, 0, 0, 256}; launchFill(ppu, f); }
            check((ppu.readMemory(0x029C) & 0x8F) == 0x0F, "four launches occupy all four channels (the status of any engine shows it), no overrun yet");
            Fill f = {0, rowLo, 256, 4, 0x00FF00FF, 0, 0, 0, 256}; launchFill(ppu, f);
            check((ppu.readMemory(0x02B8) & 0x80) != 0 && (ppu.readMemory(0x02D8) & 0x80) != 0, "a fifth launch is dropped and sets the sticky overrun bit (every status word shows it)");
            ppu.writeMemory(0x029C, 0);
            check((ppu.readMemory(0x02B8) & 0x80) == 0, "writing a status word clears it");
            r.drain();
            check(read(r, 4, rowLo, mode) == stored(mode, 0xFF0000FF), "the dropped launch drew nothing");
            // retire order: a small fill launched after a big one lands on top though it would finish first
            r.probeWindow();
            Fill big = {0, rowLo, 256, 8, 0x0000FFFF, 0, 0, 0, 256}, small = {10, rowLo, 4, 1, 0xFFFF00FF, 0, 0, 0, 256};
            launchFill(ppu, big); launchFill(ppu, small);
            r.drain(); run(ppu, 10);
            check(read(r, 11, rowLo, mode) == stored(mode, 0xFFFF00FF) && read(r, 20, rowLo, mode) == stored(mode, 0x0000FFFF), "a later small launch is drawn after the earlier big one (launch order)");
        }
    }

    std::printf("== blend (RGBA16): the launch's blend mode and translucency slot 0\n");
    {
        Rig r(RenderMode::RGBA16);
        PPU& ppu = r.ppu;
        int lo, hi; r.windowRows(lo, hi);
        // blend mode 3 (add), translucency nibble 8 for slot 0: VOC $00FC = mode, $00FE/$00FF = the nibbles, $00FD = push
        ppu.writeMemory(0x00FC, 3); ppu.writeMemory(0x00FE, 0x08); ppu.writeMemory(0x00FF, 0x00); ppu.writeMemory(0x00FD, 0x08);
        auto blendAdd = [](uint32_t src, uint32_t dst) {
            const uint16_t af = (8 << 4) | 8;
            uint32_t out = 0;
            for (int sh = 24; sh >= 8; sh -= 8) {
                const int s = (src >> sh) & 255, d = (dst >> sh) & 255;
                const int b = std::min(255, s + d);
                out |= static_cast<uint32_t>(((b * af) + (d * (255 - af))) >> 8) << sh;
            }
            return out | static_cast<uint32_t>(((src & 255) * af) >> 8);
        };
        r.probeWindow();
        const uint32_t dst = static_cast<uint32_t>(r.display.getPixel(40, lo));
        Fill f = {30, lo, 20, 2, 0x4080C0FF, 0, 4, 0, 256};
        launchFill(ppu, f); r.drain(); run(ppu, 4);
        check(read(r, 40, lo, RenderMode::RGBA16) == Display::color32To16(blendAdd(0x4080C0FF, dst)), "a BLEND fill: the add blend of its colour over the pixel there, with alpha 8");
        check(read(r, 29, lo, RenderMode::RGBA16) == stored(RenderMode::RGBA16, kProbe), "(and nothing outside it)");
        Fill g = {30, lo + 4, 20, 2, 0x4080C0FF, 0, 0, 0, 256};
        launchFill(ppu, g); r.drain(); run(ppu, 4);
        check(read(r, 40, lo + 4, RenderMode::RGBA16) == Display::color32To16(0x4080C0FF), "without the flag the colour is stored as it is");
        // an affine launch with BLEND over the same destination
        for (int i = 0; i < 8; i++) { r.ppu.writeMemory(0x4000 + i, 0x11); r.mem[0x4000 + i] = 0x11; }
        Aff a = {0x4000, 4, 0, 0, 0x10000, 0, 0, 0x10000, 60, lo + 8, 8, 2, static_cast<uint16_t>(0x0A00 | 3 | (1 << 4) | 0x800), -32768, 32767};   // 8 x 2 texels of 8bpp... fmt 1 = bytes
        a.flags = static_cast<uint16_t>(3 | (1 << 4) | (1 << 9) | 0x800);   // 8 x 2 texture, 8bpp, blend
        const uint32_t dst2 = static_cast<uint32_t>(r.display.getPixel(60, lo + 8));
        launchAff(ppu, a); r.drain(); run(ppu, 4);
        check(read(r, 60, lo + 8, RenderMode::RGBA16) == Display::color32To16(blendAdd(r.palColor(0x11, true), dst2)), "a BLEND affine blit blends its texel (palette 256 entry $11) over the pixel there");
    }

    std::printf("== divide\n");
    {
        Rig r(RenderMode::RGBA16);
        PPU& ppu = r.ppu;
        std::mt19937_64 rng(99);
        int bad = 0, n = 0;
        auto get32 = [&](uint16_t lo) { return static_cast<uint32_t>(rword(ppu, lo)) | (static_cast<uint32_t>(rword(ppu, static_cast<uint16_t>(lo + 2))) << 16); };
        for (int i = 0; i < 20000; i++) {
            uint32_t nn = static_cast<uint32_t>(rng());
            uint16_t d = static_cast<uint16_t>(rng());
            switch (i % 8) { case 0: d = 0; break; case 1: d = 1; break; case 2: d = 0xFFFF; break; case 3: nn = 0x80000000u; d = 0xFFFF; break; case 4: nn &= 0xFFFF; break; case 5: nn = 0; break; default: break; }
            word(ppu, 0x0254, nn & 0xFFFF); word(ppu, 0x0256, static_cast<uint16_t>(nn >> 16)); word(ppu, 0x0258, d);
            uint32_t uq, ur, sq; uint16_t sr;
            if (d == 0) { uq = 0xFFFFFFFFu; ur = nn & 0xFFFF; } else { uq = nn / d; ur = nn % d; }
            const int32_t ns = static_cast<int32_t>(nn); const int32_t ds = static_cast<int16_t>(d);
            if (ds == 0) { sq = ns < 0 ? 0x80000000u : 0x7FFFFFFFu; sr = static_cast<uint16_t>(nn & 0xFFFF); }
            else if (ns == INT32_MIN && ds == -1) { sq = 0x7FFFFFFFu; sr = 0; }
            else { sq = static_cast<uint32_t>(static_cast<int64_t>(ns) / ds); sr = static_cast<uint16_t>(static_cast<int64_t>(ns) % ds); }
            n++;
            if (get32(0x025A) != uq || rword(ppu, 0x025E) != static_cast<uint16_t>(ur) || get32(0x0260) != sq || rword(ppu, 0x0264) != sr) bad++;
        }
        check(bad == 0, "20000 divisions (random, by 0, by 1, by -1, -2^31 / -1, small dividends) match 64-bit arithmetic");
        word(ppu, 0x0254, 1000); word(ppu, 0x0256, 0); word(ppu, 0x0258, 7);
        check(rword(ppu, 0x025A) == 142 && rword(ppu, 0x025E) == 6, "1000 / 7 = 142 rem 6");
        ppu.writeMemory(0x0362, 0x08);
        check(rword(ppu, 0x025A) == 0, "with the math bit off the results read as plain memory (0)");
        ppu.writeMemory(0x0362, 0x0A);
        const uint64_t h1 = ppu.stateHash();
        ppu.writeMemory(0x0362, 0x08); ppu.writeMemory(0x0362, 0x0A);
        check(ppu.stateHash() == h1, "the state hash is a function of the state");
        (void)n;
    }

    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
