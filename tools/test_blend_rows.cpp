// A blending TILEDRAW in RGBA16 is drawn a row at a time (blendRows16 in ppu.cpp); PPU::setReferenceBlits(true) draws the
// same blit with the per-pixel loop that was the only path before. They must give the same framebuffer (and PPU state)
// for every blend mode, translucency, attribute, tile, palette and position, over a framebuffer that already holds
// something to blend with. Random cases, a fixed seed.
#include "ppu.h"
#include "display.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace ZeroPoint;

static uint32_t rng = 12345;
static uint32_t rnd() { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

struct Case {
    bool bpp8;
    int blend, attrs;                 // blend 1-3; attrs = $00FC bits 2-5 (transparent, hflip, vflip, row clip)
    uint8_t nibbles[4];               // translucency per tile slot
    int16_t x, y, clip0, clip1;
    uint8_t tileId;
    uint8_t tileData[64];
    uint16_t pal16[16], pal256[256];
    bool rawPalette;                  // 8bpp palette loaded in the 32-bit format and the mode switched back: not 5-bit values
    uint8_t raw[1024];
    std::vector<uint8_t> background;  // the 8 KiB window before the blit
};

static uint16_t color(bool clear) {
    const uint32_t r = rnd() & 31, g = rnd() & 31, b = rnd() & 31;
    return clear ? 0 : static_cast<uint16_t>((b << 11) | (g << 6) | (r << 1) | 1);
}

static Case makeCase() {
    Case c;
    c.bpp8 = rnd() & 1;
    c.blend = 1 + rnd() % 3;
    c.attrs = (rnd() & 0x0F) << 2;
    for (int i = 0; i < 4; i++) c.nibbles[i] = (rnd() % 5 == 0) ? 0 : (rnd() % 5 == 0 ? 15 : rnd() & 15);
    c.x = static_cast<int16_t>(static_cast<int>(rnd() % 280) - 14);
    c.y = static_cast<int16_t>(static_cast<int>(rnd() % 26) - 6);
    c.clip0 = static_cast<int16_t>(static_cast<int>(rnd() % 14) - 2);
    c.clip1 = static_cast<int16_t>(c.clip0 + static_cast<int>(rnd() % 12));
    c.tileId = static_cast<uint8_t>(rnd());
    for (uint8_t& b : c.tileData) b = static_cast<uint8_t>(rnd());
    for (uint16_t& p : c.pal16) p = color(rnd() % 4 == 0);
    for (uint16_t& p : c.pal256) p = color(rnd() % 6 == 0);
    c.rawPalette = c.bpp8 && rnd() % 3 == 0;
    for (uint8_t& b : c.raw) b = static_cast<uint8_t>(rnd() % 7 == 0 ? 0 : rnd());
    c.background.resize(0x2000);
    for (size_t i = 0; i < c.background.size(); i += 2) {
        const uint32_t pick = rnd() % 8;   // blank (0), alpha bit only (1) and real colors: the blender skips the first
        const uint16_t px = pick == 0 ? 0 : pick == 1 ? 1 : color(rnd() % 8 == 0);
        c.background[i] = px & 0xFF;
        c.background[i + 1] = px >> 8;
    }
    return c;
}

static void put16(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }

// Runs one case on a fresh PPU and returns its window bytes and state hash.
static void run(const Case& c, bool reference, std::vector<uint8_t>& window, uint64_t& hash, uint64_t& displayHash) {
    Display display;
    display.setRenderMode(RenderMode::RGBA16);
    PPU ppu;
    ppu.setDisplay(&display);
    ppu.setReferenceBlits(reference);
    ppu.start();
    for (int i = 0; i < 16; i++) put16(ppu, 0x9000 + 2 * i, c.pal16[i]);
    if (c.rawPalette) {
        // load the 256-color palette in the 32-bit format (4 bytes an entry), then back to RGBA16: the entries are not
        // 5-bit values any more, so the blender cannot use its tables for them
        for (int i = 0; i < 1024; i++) ppu.writeMemory(0x9100 + i, c.raw[i]);
        const uint8_t load[] = {0xF4, 0x80, 0xF2, 0x08, 0xF6, 0x00, 0xF4, 0x00, 0xF7, 0x00};
        ppu.loadMicrocode(load, sizeof load);
        ppu.start();
        ppu.setExecutionPointer(0);
        ppu.setRegister(2, 0x9100);
        ppu.setRegister(62, 8);
        for (int i = 0; i < 500; i++) ppu.tick();
    } else {
        for (int i = 0; i < 256; i++) put16(ppu, 0x9100 + 2 * i, c.pal256[i]);
    }
    std::memcpy(display.getFramebuffer16(), c.background.data(), c.background.size());
    // The tile goes in the definition buffer ($0300): 4bpp is 4 bytes a row, 8bpp 8.
    for (int i = 0; i < (c.bpp8 ? 64 : 32); i++) ppu.writeMemory(0x0300 + i, c.tileData[i]);
    ppu.writeMemory(0x00FC, static_cast<uint8_t>(c.attrs | c.blend));
    ppu.writeMemory(0x00FE, static_cast<uint8_t>(c.nibbles[0] | (c.nibbles[1] << 4)));
    ppu.writeMemory(0x00FF, static_cast<uint8_t>(c.nibbles[2] | (c.nibbles[3] << 4)));
    ppu.writeMemory(0x00FD, 0x08 | 0x10);   // push the translucency and the attributes
    put16(ppu, 0x0200, static_cast<uint16_t>(c.x));
    put16(ppu, 0x0202, static_cast<uint16_t>(c.y));
    put16(ppu, 0x0204, static_cast<uint16_t>(c.clip0));
    put16(ppu, 0x0206, static_cast<uint16_t>(c.clip1));

    // SETDP R1 / PALETTE16, (SETDP R2 / PALETTE256,) SETTILE R0 mode, TILEDRAW, then spin on a JMR to itself
    const uint8_t full[] = {0xF2, 0x04, 0xF5, 0x00, 0xF2, 0x08, 0xF6, 0x00, 0xF1, static_cast<uint8_t>(c.bpp8 ? 2 : 0), 0xFC, 0x00, 0xF7, 0x00};
    const uint8_t keep[] = {0xF2, 0x04, 0xF5, 0x00, 0xF1, static_cast<uint8_t>(c.bpp8 ? 2 : 0), 0xFC, 0x00, 0xF7, 0x00};
    const uint8_t* prog = c.rawPalette ? keep : full;
    const size_t len = c.rawPalette ? sizeof keep : sizeof full;
    ppu.loadMicrocode(prog, len);
    ppu.start();
    ppu.setExecutionPointer(0);
    ppu.setRegister(0, c.tileId);
    ppu.setRegister(1, 0x9000);
    ppu.setRegister(2, 0x9100);
    ppu.setRegister(62, static_cast<uint16_t>(len - 2));
    for (int i = 0; i < 3000; i++) ppu.tick();
    window.assign(reinterpret_cast<const uint8_t*>(display.getFramebuffer16()), reinterpret_cast<const uint8_t*>(display.getFramebuffer16()) + 0x2000);
    hash = ppu.stateHash();
    displayHash = display.stateHash();
}

// The line blitter (PPU::executeLineBlit) has a table-driven path for long runs in RGBA16; the reference is the
// per-pixel loop. A run of random palette indices at a random place over a random background, both ways.
static int lineCases(int cases) {
    int bad = 0, changed = 0;
    for (int n = 0; n < cases; n++) {
        const int x = static_cast<int>(rnd() % 300) - 24, y = static_cast<int>(rnd() % 22) - 3;
        const int count = 1 + static_cast<int>(rnd() % (rnd() % 3 == 0 ? 20 : 256));
        uint16_t pal[16];
        for (uint16_t& p : pal) p = color(rnd() % 4 == 0);
        uint8_t src[128];
        for (uint8_t& b : src) b = static_cast<uint8_t>(rnd());
        std::vector<uint8_t> bg(0x2000);
        for (uint8_t& b : bg) b = static_cast<uint8_t>(rnd());
        std::vector<uint8_t> out[2];
        for (int ref = 0; ref < 2; ref++) {
            Display display;
            display.setRenderMode(RenderMode::RGBA16);
            PPU ppu;
            ppu.setDisplay(&display);
            ppu.setReferenceBlits(ref != 0);
            for (int i = 0; i < 16; i++) put16(ppu, 0x9000 + 2 * i, pal[i]);
            for (int i = 0; i < 128; i++) ppu.writeMemory(0x2000 + i, src[i]);
            const uint8_t prog[] = {0xF2, 0x04, 0xF5, 0x00, 0xF7, 0x00};
            ppu.loadMicrocode(prog, sizeof prog);
            ppu.start();
            ppu.setExecutionPointer(0);
            ppu.setRegister(1, 0x9000);
            ppu.setRegister(62, 4);
            for (int i = 0; i < 200; i++) ppu.tick();
            std::memcpy(display.getFramebuffer16(), bg.data(), bg.size());
            put16(ppu, 0x0340, 0x2000); put16(ppu, 0x0342, static_cast<uint16_t>(x)); put16(ppu, 0x0344, static_cast<uint16_t>(y)); put16(ppu, 0x0346, static_cast<uint16_t>(count));
            ppu.writeMemory(0x0348, 1);
            for (int i = 0; i < 400; i++) ppu.tick();
            out[ref].assign(reinterpret_cast<const uint8_t*>(display.getFramebuffer16()), reinterpret_cast<const uint8_t*>(display.getFramebuffer16()) + 0x2000);
        }
        if (out[1] != bg) changed++;
        if (out[0] != out[1] && bad++ < 5) std::printf("LINE MISMATCH case %d: x %d y %d count %d\n", n, x, y, count);
    }
    std::printf("%d line-blit cases, %d drew something, %d mismatched\n", cases, changed, bad);
    return bad;
}

int main(int argc, char** argv) {
    const int cases = argc > 1 ? std::atoi(argv[1]) : 4000;
    int bad = 0, changed = 0;
    for (int n = 0; n < cases; n++) {
        const Case c = makeCase();
        std::vector<uint8_t> a, b;
        uint64_t ha, hb, da, db;
        run(c, false, a, ha, da);
        run(c, true, b, hb, db);
        if (a != c.background) changed++;
        if (a != b || ha != hb || da != db) {
            if (bad++ < 5) {
                size_t at = 0;
                while (at < a.size() && a[at] == b[at]) at++;
                std::printf("MISMATCH case %d: %dbpp blend %d attrs %02X x %d y %d tile %d alpha %d/%d/%d/%d clip [%d,%d) first diff byte %zu (%02X vs %02X)%s%s\n",
                            n, c.bpp8 ? 8 : 4, c.blend, c.attrs, c.x, c.y, c.tileId, c.nibbles[0], c.nibbles[1], c.nibbles[2], c.nibbles[3],
                            c.clip0, c.clip1, at, at < a.size() ? a[at] : 0, at < b.size() ? b[at] : 0, ha != hb ? " [ppu hash]" : "", da != db ? " [display hash]" : "");
            }
        }
    }
    std::printf("%d cases, %d changed the framebuffer, %d mismatched\n", cases, changed, bad);
    bad += lineCases(cases / 2);
    std::printf(bad ? "FAILED\n" : "all ok\n");
    return bad ? 1 : 0;
}
