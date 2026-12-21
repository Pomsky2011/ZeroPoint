// Harness for the two-layer + sprite microcode v2 (ZPdevtools/ucode/layers, docs/ppu/layers.md), which runs on the PPU's
// tile-row queue. Runs the generated program on a live raster for a few frames per case and compares the whole latched
// frame with a per-pixel reference renderer (BG0, BG1, sprites, then the window layer), and checks the queue never flagged a late or an
// overflowed row: the "PPU must never lag" requirement is that bit staying clear.
//   test_layers <layers.bin> [seed]
//   LAYERS_SWEEP=1 test_layers ...   also sweeps the sprite load to find where the frame stops fitting
//   LAYERS_SNAPSHOT=dir test_layers ... every judged case is also written to dir/caseNNNN.zphs: the PPU memory image, palette, tiles and the frame the microcode really drew
//                                       (the test material for ZPhle, an HLE of the layers contract: it renders the same memory image without running any microcode)
//   LAYERS_OVERLAY=1 test_layers ... the overlay layer (BG2) is on in every scene: a random 16 x 8 map and a scroll taken from each case's own scroll words
#include "system.h"
#include "zp_layers_window.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

using namespace ZeroPoint;

struct Scene {
    uint16_t pal[256];
    uint8_t tiles[4][64][64];
    uint16_t map[2][64 * 64][2];   // word0 = tile (low byte; the high byte is junk on purpose), word1 = bank|attrs|$1000
    std::vector<ZPL_Sprite> sprites;
    std::vector<ZPL_Glyph> glyphs;   // proportional text: one cell each at a pixel x on a band, drawn after the sprites above both layers and before the window
    std::vector<uint16_t> cells;   // sprite cells, 2 words each, at ZPL_SPRCELLS
    std::vector<ZPL_Box> boxes;    // the window layer's boxes, their cells (2 words each) in the pool at ZPL_WINCELLS, and the glass fill cell
    std::vector<uint16_t> wcells;
    bool ovOn = false;             // the overlay layer: a 16 x 8 cell map (word0 = tile, word1 = bank|attrs|$1000), see drawOverlay
    uint16_t ov[16 * 8][2];
    unsigned glassMode = ZPL_GLASS_AVERAGE;
    uint16_t fill[2] = {0, 0};
    unsigned char wintab[ZPL_WIN_TABLE_BYTES] = {0};   // what zpl_build_window made of the boxes: the reference draws from it
    bool hasWin = false;
};

static const bool g_ovMode = std::getenv("LAYERS_OVERLAY") != nullptr;
static bool g_ovLive = false;   // setControl put the overlay in place for the case being run (not before the PPU has taken the palette, not under the palette bank tests): the reference draws it only then

static void w16(PPU& ppu, uint16_t addr, uint16_t v) { ppu.writeMemory(addr, v & 0xFF); ppu.writeMemory(addr + 1, v >> 8); }

static Scene makeScene(std::mt19937& rng) {
    Scene s;
    for (int i = 0; i < 256; i++) {
        uint16_t c = static_cast<uint16_t>(rng() & 0xFFFE);
        s.pal[i] = (i % 16 == 0) ? c : (c | 1);          // index 0, 16, 32.. are alpha 0: transparent under the T attribute
    }
    for (int b = 0; b < 4; b++) for (int t = 0; t < 64; t++) for (int p = 0; p < 64; p++) {
        int idx = rng() & 0xFF;
        if (b < 2 && idx % 16 == 0) idx++;                // banks 0-1 are opaque tiles, 2-3 have see-through pixels
        s.tiles[b][t][p] = static_cast<uint8_t>(idx);
    }
    for (int p = 0; p < 64; p++) s.tiles[3][63][p] = 16;   // bank 3 tile 63 is see-through whatever the palette: the raster tests cut holes in BG1 with it
    for (int l = 0; l < 2; l++) for (int c = 0; c < 64 * 64; c++) {
        const int bank = l == 0 ? rng() % 2 : rng() % 4;
        uint16_t attr = static_cast<uint16_t>(bank | 0x1000);
        if (rng() & 1) attr |= 0x08;                      // hflip
        if (rng() & 1) attr |= 0x10;                      // vflip
        if (l == 1 && (rng() & 1)) attr |= 0x04;          // transparent (BG0 stays opaque so every pixel is defined)
        s.map[l][c][0] = static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64));
        s.map[l][c][1] = attr;
    }
    if (g_ovMode) {   // the overlay is always see-through (the queue's T flag), so its cells' own T bits and the palette's alpha-0 entries both leave holes
        s.ovOn = true;
        for (int c = 0; c < 16 * 8; c++) {
            uint16_t attr = static_cast<uint16_t>((rng() % 4) | 0x1000);
            if (rng() & 1) attr |= 0x08;
            if (rng() & 1) attr |= 0x10;
            if (rng() & 1) attr |= 0x04;
            s.ov[c][0] = static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64));
            s.ov[c][1] = attr;
        }
    }
    return s;
}

// sprites with at most `tileBudget` cells in total, random sizes, positions (partly off-screen), flips and cells
static void addSprites(Scene& s, std::mt19937& rng, int count, int tileBudget, bool priorities = false) {
    s.sprites.clear(); s.cells.clear();
    int used = 0;
    for (int i = 0; i < count; i++) {
        ZPL_Sprite sp;
        sp.w = static_cast<unsigned short>(1 + rng() % 4); sp.h = static_cast<unsigned short>(1 + rng() % 4);
        if (used + sp.w * sp.h > tileBudget) break;
        sp.x = static_cast<short>(int(rng() % 300) - 30); sp.y = static_cast<short>(int(rng() % 290) - 30);
        sp.flags = static_cast<unsigned short>((rng() & 1 ? ZPL_SPR_HFLIP : 0) | (rng() & 1 ? ZPL_SPR_VFLIP : 0));
        if (priorities) { static const unsigned short prio[3] = {0, ZPL_SPR_PRIO_MID, ZPL_SPR_PRIO_BACK}; sp.flags |= prio[rng() % 3]; }
        sp.cells = static_cast<unsigned short>(ZPL_SPRCELLS + 4 * used);
        for (unsigned c = 0; c < sp.w * sp.h; c++) {
            uint16_t attr = static_cast<uint16_t>((rng() % 4) | 0x1000);
            if (rng() & 1) attr |= 0x08;
            if (rng() & 1) attr |= 0x10;
            if (rng() % 3) attr |= 0x04;                  // mostly transparent: sprites overlap what is under them
            s.cells.push_back(static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64)));
            s.cells.push_back(attr);
        }
        used += sp.w * sp.h;
        s.sprites.push_back(sp);
    }
}

// Wide sprites, mostly off-screen: up to 200 tiles across (the cell store holds 256), anywhere from only its last pixel column to only its first showing,
// and the same vertically, all four flips. They share one cell array, so what shows is the same cells whatever the clip. The builder launches only the
// cells on the screen: the per-pixel reference draws all of them, so a wrong clip (an off-by-one cell, a mirrored sprite clipped from the wrong end) is a wrong pixel.
static void addWideSprites(Scene& s, std::mt19937& rng, int count) {
    s.sprites.clear(); s.cells.clear();
    for (int c = 0; c < 256; c++) {
        s.cells.push_back(static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64)));
        uint16_t attr = static_cast<uint16_t>((rng() % 4) | 0x1000);
        if (rng() & 1) attr |= 0x08;
        if (rng() & 1) attr |= 0x10;
        if (rng() % 3) attr |= 0x04;
        s.cells.push_back(attr);
    }
    for (int i = 0; i < count; i++) {
        ZPL_Sprite sp;
        sp.w = static_cast<unsigned short>(i % 4 == 0 ? 20 + rng() % 13 : 33 + rng() % 168);   // some a bit under, most far over the screen's 32 tiles
        sp.h = static_cast<unsigned short>(sp.w > 128 ? 1 : 1 + rng() % 2);
        const int w8 = 8 * sp.w, h8 = 8 * sp.h;
        switch (rng() % 5) {
            case 0: sp.x = static_cast<short>(255); break;                                 // only its first pixel column shows
            case 1: sp.x = static_cast<short>(1 - w8); break;                              // only its last
            case 2: sp.x = static_cast<short>(-w8 / 2 + int(rng() % 8)); break;            // only its middle
            case 3: sp.x = static_cast<short>(-int(rng() % (w8 - 255 > 0 ? w8 - 255 : 1))); break;   // the left edge somewhere inside it
            default: sp.x = static_cast<short>(int(rng() % (w8 + 255)) - w8 + 1); break;   // anywhere it shows at all
        }
        switch (rng() % 3) {
            case 0: sp.y = static_cast<short>(int(rng() % 256) - int(rng() % 8)); break;
            case 1: sp.y = static_cast<short>(255 - int(rng() % 4)); break;                // only the top rows at the bottom edge
            default: sp.y = static_cast<short>(1 - h8 + int(rng() % 4)); break;            // only the bottom rows at the top edge
        }
        sp.flags = static_cast<unsigned short>((rng() & 1 ? ZPL_SPR_HFLIP : 0) | (rng() & 1 ? ZPL_SPR_VFLIP : 0));
        sp.cells = ZPL_SPRCELLS;
        s.sprites.push_back(sp);
    }
}

// proportional text: `perRow` glyphs on each of the bands in `rows`, left to right with a random advance (4-5 pixels when a row must hold the full ZPL_TEXT_MAX on the screen, wider otherwise, and
// a start that may hang off the left edge), random cells: any of the first 64 tiles with a junk high byte, any bank, random flips, and T half the time (the queue flag makes them transparent anyway)
static void addText(Scene& s, std::mt19937& rng, const std::vector<int>& rows, int perRow) {
    s.glyphs.clear();
    for (int row : rows) {
        const bool full = perRow >= static_cast<int>(ZPL_TEXT_MAX);
        int x = full ? static_cast<int>(rng() % 9) : static_cast<int>(rng() % 40) - 12;
        for (int i = 0; i < perRow; i++) {
            ZPL_Glyph g;
            g.x = static_cast<short>(x);
            g.row = static_cast<unsigned short>(row);
            g.tile = static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64));
            uint16_t attr = static_cast<uint16_t>((rng() % 4) | 0x1000);
            if (rng() & 1) attr |= 0x08;
            if (rng() & 1) attr |= 0x10;
            if (rng() & 1) attr |= 0x04;
            g.attr = attr;
            s.glyphs.push_back(g);
            x += full ? 4 + static_cast<int>(rng() % 2) : 4 + static_cast<int>(rng() % 6);
        }
    }
}

static int tilePixel(const Scene& s, uint16_t w0, uint16_t w1, int tx, int ty, bool* transparent) {
    const int px = (w1 & 0x08) ? 7 - tx : tx, py = (w1 & 0x10) ? 7 - ty : ty;
    const uint16_t color = s.pal[s.tiles[w1 & 3][w0 & 0xFF][py * 8 + px]];
    *transparent = (w1 & 0x04) && !(color & 1);
    return color;
}

static unsigned rd16(const unsigned char* p) { return p[0] | (p[1] << 8); }

// a box on the window grid with random cells: solid boxes get opaque tiles (banks 0-1, no T), overlays any tile and sometimes their own T
static void addBox(Scene& s, std::mt19937& rng, int col, int row, int w, int h, int kind) {
    ZPL_Box b;
    b.col = static_cast<unsigned short>(col); b.row = static_cast<unsigned short>(row);
    b.w = static_cast<unsigned short>(w); b.h = static_cast<unsigned short>(h); b.kind = static_cast<unsigned short>(kind);
    b.cells = static_cast<unsigned short>(ZPL_WINCELLS + 2 * s.wcells.size());
    if (kind != ZPL_BOX_GLASS) for (int c = 0; c < w * h; c++) {
        uint16_t attr = static_cast<uint16_t>((kind == ZPL_BOX_SOLID ? rng() % 2 : rng() % 4) | 0x1000);
        if (rng() & 1) attr |= 0x08;
        if (rng() & 1) attr |= 0x10;
        if (kind == ZPL_BOX_OVERLAY && (rng() & 1)) attr |= 0x04;
        s.wcells.push_back(static_cast<uint16_t>((rng() & 0xFF00) | (rng() % 64)));
        s.wcells.push_back(attr);
    }
    if (ZPL_WINCELLS + 2 * s.wcells.size() > ZPL_WINCELLS_END) { std::fprintf(stderr, "window cell pool is full\n"); std::exit(1); }
    s.boxes.push_back(b);
}

static void clearWindow(Scene& s) { s.boxes.clear(); s.wcells.clear(); s.hasWin = false; }

// what the blitter does to a pixel under the glass fill at translucency 15: PPU::blendColors, and only over a destination that is not all-zero
static uint16_t glassPixel(uint16_t src16, uint16_t dst16, unsigned mode) {
    const uint32_t src = Display::color16To32(src16), dst = Display::color16To32(dst16);
    if (dst == 0) return src16;
    const int sr = (src >> 24) & 0xFF, sg = (src >> 16) & 0xFF, sb = (src >> 8) & 0xFF, sa = src & 0xFF;
    const int dr = (dst >> 24) & 0xFF, dg = (dst >> 16) & 0xFF, db = (dst >> 8) & 0xFF;
    int r, g, b;
    switch (mode) {
        case 1: r = (sr + dr) >> 1; g = (sg + dg) >> 1; b = (sb + db) >> 1; break;
        case 2: r = dr > sr ? dr - sr : 0; g = dg > sg ? dg - sg : 0; b = db > sb ? db - sb : 0; break;
        default: r = std::min(255, sr + dr); g = std::min(255, sg + dg); b = std::min(255, sb + db); break;
    }
    const uint32_t out = (static_cast<uint32_t>((r * 255) >> 8) << 24) | (static_cast<uint32_t>((g * 255) >> 8) << 16) |
                         (static_cast<uint32_t>((b * 255) >> 8) << 8) | static_cast<uint32_t>((sa * 255) >> 8);
    return Display::color32To16(out);
}

// the window pass, band by band from the table the PPU gets: the glass fill (blended over what is there), then the ink over it
static void drawWindow(const Scene& s, std::vector<uint16_t>& frame) {
    if (!s.hasWin) return;
    const unsigned mode = rd16(s.wintab);
    for (int b = 0; b < ZPL_BANDS; b++) {
        const unsigned char* rec = s.wintab + ZPL_WIN_HDR_BYTES + b * ZPL_WIN_REC_BYTES;
        const unsigned icnt = rd16(rec), icol = rd16(rec + 2), isrc = rd16(rec + 4), iflg = rd16(rec + 6), gcnt = rd16(rec + 8), gcol = rd16(rec + 10);
        for (unsigned k = 0; k < gcnt; k++) for (int ty = 0; ty < 8; ty++) for (int tx = 0; tx < 8; tx++) {
            bool t;
            const uint16_t src = static_cast<uint16_t>(tilePixel(s, s.fill[0], s.fill[1], tx, ty, &t));
            uint16_t& px = frame[(8 * b + ty) * 256 + 8 * (gcol + k) + tx];
            px = glassPixel(src, px, mode);
        }
        for (unsigned k = 0; k < icnt; k++) {
            const unsigned ci = (isrc - ZPL_WINCELLS) / 2 + 2 * k;
            uint16_t w1 = s.wcells[ci + 1];
            if (iflg & ZPL_F_TRANSPARENT) w1 |= 0x04;
            for (int ty = 0; ty < 8; ty++) for (int tx = 0; tx < 8; tx++) {
                bool t;
                const uint16_t color = static_cast<uint16_t>(tilePixel(s, s.wcells[ci], w1, tx, ty, &t));
                if (!t) frame[(8 * b + ty) * 256 + 8 * (icol + k) + tx] = color;
            }
        }
    }
}

static bool g_l0t = false;   // ZPL_CTRL_L0FLAGS = T: BG0 is transparent too (the default is opaque)

// Raster layers (docs/ppu/layers.md "Raster layers"): per layer 0 plain, 1 per-line X scroll (a table of 256 words), 2 per-column Y displacement (33 words).
// setControl writes the tables at the end of the frame block like a cart does, BG1's topmost.
static int g_mode[2] = {0, 0};
static std::vector<uint16_t> g_tab[2];
static unsigned tabBytes(int l) { return g_mode[l] == 1 ? ZPL_TABX_BYTES : g_mode[l] == 2 ? ZPL_TABY_BYTES : 0; }
static unsigned tabBytes() { return tabBytes(0) + tabBytes(1); }
static void randomTables(std::mt19937& rng) {
    for (int l = 0; l < 2; l++) { g_tab[l].assign(g_mode[l] == 1 ? 256 : 33, 0); for (uint16_t& v : g_tab[l]) v = static_cast<uint16_t>(rng() & 511); }
}

static void drawLayer(const Scene& s, std::vector<uint16_t>& frame, int l, const int sc[4]) {
    for (int sy = 0; sy < 256; sy++) for (int sx = 0; sx < 256; sx++) {
        int wx = (sx + sc[2 * l]) & 511, wy = (sy + sc[2 * l + 1]) & 511;
        if (g_mode[l] == 1) wx = (sx + g_tab[l][sy]) & 511;                             // per-line X: the table is the line's X scroll, the Y scroll is as ever
        if (g_mode[l] == 2) wy = (sy + g_tab[l][(sx + (sc[2 * l] & 7)) >> 3]) & 511;   // per-column Y: the table is the world row at screen row 0 of the screen cell column
        const int c = (wy >> 3) * 64 + (wx >> 3);
        uint16_t w1 = s.map[l][c][1];
        if (l == 0 && g_l0t) w1 |= 0x04;                       // the queue's TRANSPARENT flag, whatever the cell's own T bit says
        bool t;
        const uint16_t color = static_cast<uint16_t>(tilePixel(s, s.map[l][c][0], w1, wx & 7, wy & 7, &t));
        if (!t) frame[sy * 256 + sx] = color;
    }
}

// the sprites of one priority (0 above both layers, 1 between them, 2 behind BG0), array order: later on top
static void drawSprites(const Scene& s, std::vector<uint16_t>& frame, unsigned prio) {
    for (const ZPL_Sprite& sp : s.sprites) {
        const unsigned p = (sp.flags & ZPL_SPR_PRIO_MASK) == ZPL_SPR_PRIO_BACK ? 2 : (sp.flags & ZPL_SPR_PRIO_MASK) == ZPL_SPR_PRIO_MID ? 1 : 0;
        if (p != prio) continue;
        for (int py = 0; py < sp.h * 8; py++) for (int px = 0; px < sp.w * 8; px++) {
            const int sy = sp.y + py, sx = sp.x + px;
            if (sy < 0 || sy >= 256 || sx < 0 || sx >= 256) continue;
            const int cx = (sp.flags & ZPL_SPR_HFLIP) ? sp.w - 1 - px / 8 : px / 8, cy = (sp.flags & ZPL_SPR_VFLIP) ? sp.h - 1 - py / 8 : py / 8;
            const int ci = (cy * sp.w + cx) * 2 + (sp.cells - ZPL_SPRCELLS) / 2;
            uint16_t w1 = s.cells[ci + 1];
            if (sp.flags & ZPL_SPR_HFLIP) w1 ^= 0x08;
            if (sp.flags & ZPL_SPR_VFLIP) w1 ^= 0x10;
            w1 |= 0x04;   // every sprite piece carries the queue's TRANSPARENT flag, whatever the cell's own T bit says
            bool t;
            const uint16_t color = static_cast<uint16_t>(tilePixel(s, s.cells[ci], w1, px & 7, py & 7, &t));
            if (!t) frame[sy * 256 + sx] = color;
        }
    }
}

// the text glyphs: each an 8x8 cell at (x, 8 row), drawn transparent like a sprite piece (the queue flag T). The builder leaves out glyphs wholly off the screen and takes at
// most ZPL_TEXT_MAX a band, so the reference does the same (a scene is judged whole: the generators never ask for more).
static void drawText(const Scene& s, std::vector<uint16_t>& frame) {
    unsigned perBand[ZPL_BANDS] = {0};
    for (const ZPL_Glyph& g : s.glyphs) {
        if (g.row >= ZPL_BANDS || g.x <= -8 || g.x >= 256) continue;
        if (perBand[g.row]++ >= ZPL_TEXT_MAX) continue;
        const uint16_t w1 = static_cast<uint16_t>(g.attr | 0x04);
        for (int py = 0; py < 8; py++) for (int px = 0; px < 8; px++) {
            const int sx = g.x + px, sy = 8 * g.row + py;
            if (sx < 0 || sx >= 256) continue;
            bool t;
            const uint16_t color = static_cast<uint16_t>(tilePixel(s, g.tile, w1, px, py, &t));
            if (!t) frame[sy * 256 + sx] = color;
        }
    }
}

// The overlay layer (BG2): drawn after the sprites above both layers, before the text. Its scroll is made from the case's own scroll words so every case has its own
// phase (any value 0..511: the microcode reduces X mod 128 and Y mod 64).
static void ovScroll(const int sc[4], int& x, int& y) { x = (sc[0] * 7 + sc[3] * 3 + 5) & 511; y = (sc[1] * 5 + sc[2] * 11 + 9) & 511; }
static void drawOverlay(const Scene& s, std::vector<uint16_t>& frame, const int sc[4]) {
    if (!s.ovOn || !g_ovLive) return;
    int ox, oy;
    ovScroll(sc, ox, oy);
    for (int sy = 0; sy < 256; sy++) for (int sx = 0; sx < 256; sx++) {
        const int wx = (sx + ox) & 127, wy = (sy + oy) & 63;
        const int c = (wy >> 3) * 16 + (wx >> 3);
        bool t;
        const uint16_t color = static_cast<uint16_t>(tilePixel(s, s.ov[c][0], static_cast<uint16_t>(s.ov[c][1] | 0x04), wx & 7, wy & 7, &t));
        if (!t) frame[sy * 256 + sx] = color;
    }
}

// z-order, bottom to top: sprites behind BG0, BG0, sprites between, BG1, sprites above, the overlay, the text, the window layer
static bool g_banksOn = false;                 // per-band palette banks (ZPL_CTRL_PALBASE): g_bank[band] picks the palette g_bankPal[bank] (bank 0 = the scene's own)
static int g_bank[32] = {0};
static int g_palTable = 0;                     // which of the two reserved tables the CPU writes this time
static uint16_t g_bankPal[8][256];

static std::vector<uint16_t> referenceOne(const Scene& s, const int sc[4]) {
    std::vector<uint16_t> frame(256 * 256, 0);
    drawSprites(s, frame, 2);
    drawLayer(s, frame, 0, sc);
    drawSprites(s, frame, 1);
    drawLayer(s, frame, 1, sc);
    drawSprites(s, frame, 0);
    drawOverlay(s, frame, sc);
    drawText(s, frame);
    drawWindow(s, frame);
    return frame;
}

// A band's pixels depend on its own bank only (every launch of a band reads the bank selected for it), so the reference of a scene with banks is the plain
// reference rendered once per bank in use, each band taken from the render of its own.
static std::vector<uint16_t> reference(const Scene& s, const int sc[4]) {
    if (!g_banksOn) return referenceOne(s, sc);
    std::vector<uint16_t> out(256 * 256, 0);
    bool done[8] = {false};
    for (int b = 0; b < 32; b++) {
        const int k = g_bank[b];
        if (done[k]) continue;
        done[k] = true;
        Scene t = s;
        if (k) std::memcpy(t.pal, g_bankPal[k], sizeof t.pal);
        const std::vector<uint16_t> f = referenceOne(t, sc);
        for (int bb = b; bb < 32; bb++) if (g_bank[bb] == k) std::memcpy(&out[bb * 8 * 256], &f[bb * 8 * 256], 8 * 256 * sizeof(uint16_t));
    }
    return out;
}

static void uploadTile(PPU& ppu, int bank, int id, const uint8_t* px) {
    static const uint8_t mini[] = {0xFD, 0x64, 0xF1, 0x6A, 0xF7, 0x00};   // SETTILEBANK R25, SETTILE R26 mode 2, JMR (parked)
    ppu.loadMicrocode(mini, sizeof mini, 0);
    ppu.setRegister(25, static_cast<uint16_t>(bank));
    ppu.setRegister(26, static_cast<uint16_t>(id));
    ppu.setRegister(62, 4);
    ppu.setExecutionPointer(0);
    if (ppu.getState() != PPUState::Running) ppu.start();
    for (int i = 0; i < 12; i++) ppu.tick();
    for (int i = 0; i < 64; i++) ppu.writeMemory(0x0300 + i, px[i]);
}

struct Ov { bool on = false; uint16_t map[16 * 8][2]; };
static Ov g_ov;   // the overlay of the scene last loaded: setControl puts it in place once the PPU has taken the palette it shares its memory with

static void loadScene(System& sys, const Scene& s) {
    PPU& ppu = sys.getPPU();
    g_ov.on = s.ovOn;
    std::memcpy(g_ov.map, s.ov, sizeof g_ov.map);
    for (int i = 0; i < 256; i++) w16(ppu, ZPL_PAL + 2 * i, s.pal[i]);
    for (int l = 0; l < 2; l++) for (int c = 0; c < 64 * 64; c++) {
        w16(ppu, (l ? ZPL_MAP1 : ZPL_MAP0) + 4 * c, s.map[l][c][0]);
        w16(ppu, (l ? ZPL_MAP1 : ZPL_MAP0) + 4 * c + 2, s.map[l][c][1]);
    }
}

// Like a cart: the frame block (scroll words + sprite stream) is written into the idle one of two buffers, then LISTBASE flips to it.
static uint16_t g_nextBase = ZPL_LISTS;

static unsigned long g_budget = ZPL_BAND_BUDGET;   // what the list builder admits per band; the sweep varies it
static unsigned long g_bandBudget[ZPL_BANDS];      // what is left of it for sprites once the window has taken its share
static uint16_t g_nextWin = ZPL_WIN0;
static uint16_t g_winBase = 0;                     // what setControl flips WINBASE to: 0 = no window

// Window layer: the pool cells, the glass fill row, then the table into the idle one of two buffers. Returns the box-bands dropped.
static unsigned loadWindow(System& sys, Scene& s) {
    PPU& ppu = sys.getPPU();
    s.hasWin = !s.boxes.empty();
    for (int b = 0; b < ZPL_BANDS; b++) g_bandBudget[b] = g_budget;
    if (!s.hasWin) { g_winBase = 0; return 0; }
    for (size_t i = 0; i < s.wcells.size(); i++) w16(ppu, ZPL_WINCELLS + 2 * static_cast<uint16_t>(i), s.wcells[i]);
    for (int c = 0; c < ZPL_WIN_COLS; c++) { w16(ppu, ZPL_GLFILL + 4 * c, s.fill[0]); w16(ppu, ZPL_GLFILL + 4 * c + 2, s.fill[1]); }
    const unsigned dropped = zpl_build_window(s.boxes.data(), static_cast<unsigned>(s.boxes.size()), s.glassMode, g_budget, s.wintab, g_bandBudget);
    for (unsigned k = 0; k < ZPL_WIN_TABLE_BYTES; k++) ppu.writeMemory(static_cast<uint16_t>(g_nextWin + k), s.wintab[k]);
    g_winBase = g_nextWin;
    g_nextWin = g_nextWin == ZPL_WIN0 ? ZPL_WIN1 : ZPL_WIN0;
    return dropped;
}

// what the saturation runs actually put in a frame (printed with their verdict: a pass means nothing if the bands were empty)
static unsigned g_statBand = 0, g_statFrame = 0, g_statWidest = 0, g_statRuns = 0;
static int g_textOver = 0, g_textOverBand = 0;   // a test of the PPU's clamp: that many records past ZPL_TEXT_MAX in one band (see loadSprites)

static unsigned loadSprites(System& sys, Scene& s) {
    PPU& ppu = sys.getPPU();
    for (size_t i = 0; i < s.cells.size(); i++) w16(ppu, ZPL_SPRCELLS + 2 * static_cast<uint16_t>(i), s.cells[i]);
    static unsigned char lists[ZPL_BANDS][ZPL_LIST_STRIDE];
    unsigned long uniform[ZPL_BANDS];
    for (int b = 0; b < ZPL_BANDS; b++) uniform[b] = g_budget;
    const unsigned dropped = zpl_build_lists_bands(s.sprites.data(), static_cast<unsigned>(s.sprites.size()), lists, g_winBase ? g_bandBudget : uniform);
    unsigned framePieces = 0;
    for (int b = 0; b < ZPL_BANDS; b++) {   // the "never lag" argument (docs/ppu/layers.md) needs every piece to launch at most 33 cells, the most that touch the screen
        const unsigned hdr = lists[b][0] | (lists[b][1] << 8);
        const unsigned total = (hdr & (ZPL_EXT_FLAG - 1)) + ((hdr & ZPL_EXT_FLAG) ? (lists[b][ZPL_EXT_OFF] | (lists[b][ZPL_EXT_OFF + 1] << 8)) + (lists[b][ZPL_EXT_OFF + 2] | (lists[b][ZPL_EXT_OFF + 3] << 8)) : 0);
        for (unsigned j = 0; j < total; j++) {
            const unsigned count = lists[b][2 + j * 14 + 2] | (lists[b][2 + j * 14 + 3] << 8);
            g_statWidest = std::max(g_statWidest, count);
            if (count > 33) { std::fprintf(stderr, "band %d piece %u launches %u cells: the builder must clip to the screen\n", b, j, count); std::exit(1); }
        }
        framePieces += total;
        g_statBand = std::max(g_statBand, total);
    }
    g_statFrame = std::max(g_statFrame, framePieces);
    g_statRuns++;
    static unsigned char text[ZPL_BANDS][ZPL_TEXT_STRIDE];
    zpl_build_text(s.glyphs.data(), static_cast<unsigned>(s.glyphs.size()), text);
    if (g_textOver > 0) {   // a count above what the PPU takes (the builder never makes one): ZPL_TEXT_MAX + g_textOver records in one band, the extras junk that must not be drawn
        unsigned char* t = text[g_textOverBand];
        const unsigned c = t[0] | (t[1] << 8);
        if (c == ZPL_TEXT_MAX && g_textOver <= ZPL_TEXT_SLACK) {
            for (unsigned k = 0; k < static_cast<unsigned>(g_textOver) * ZPL_TEXT_REC_BYTES; k++) t[2 + c * ZPL_TEXT_REC_BYTES + k] = static_cast<unsigned char>(0x5A + k);
            zpl_put16(t, c + g_textOver);
        }
    }
    static unsigned char stream[4096];
    const unsigned n = zpl_pack_stream_text(lists, text, stream, sizeof stream - ZPL_STREAM_OFF - tabBytes());   // the raster tables take the end of the block   // the PPU reads the packed stream after the scroll words
    if (n == 0) { std::fprintf(stderr, "sprite stream does not fit\n"); std::exit(1); }
    for (unsigned k = 0; k < n; k++) ppu.writeMemory(static_cast<uint16_t>(g_nextBase + ZPL_STREAM_OFF + k), stream[k]);
    return dropped;
}


// Saturation placement. One frame block (4 KiB) holds ZPL_MAX_PIECES = 278 pieces, so a frame can never have every band carry the 15 a band may: it
// has a run of consecutive full bands instead, which is the worst case for a backlog (each band starts behind the one before). place 0 puts the run at
// the top of the screen, place 1 at the bottom, right before the frame wraps to the next one's band 0.
// v = {sprites per band, width in tiles, y offset in the band}; a width of 64 or more is a giant with only its middle cells on screen.
static void placeSaturation(Scene& s, const int v[3], int place, bool mixPrio) {
    const int perBand = std::min(15, v[0] * (v[2] ? 2 : 1));
    const int nb = std::min(static_cast<int>(ZPL_BANDS), (4088 - static_cast<int>(tabBytes()) - 6 * ZPL_BANDS - 220) / (14 * perBand + 6));
    const int first = place ? ZPL_BANDS - nb : 0;
    s.sprites.clear(); s.cells.clear();
    const int ncells = std::max(4, std::min(v[1], 256));
    for (int c = 0; c < ncells; c++) { s.cells.push_back(static_cast<uint16_t>(c % 63 + 1)); s.cells.push_back(static_cast<uint16_t>((c % 4) | 0x1000)); }
    static const unsigned short prio[3] = {0, ZPL_SPR_PRIO_MID, ZPL_SPR_PRIO_BACK};
    for (int band = first; band < first + nb; band++) for (int k = 0; k < v[0]; k++) {
        ZPL_Sprite sp;
        sp.w = static_cast<unsigned short>(v[1]); sp.h = 1;
        sp.x = v[1] >= 64 ? static_cast<short>(-8 * (v[1] / 2) + k % 8)        // a giant: its middle cells are the ones showing
             : v[1] >= 16 ? static_cast<short>(k % 8)                         // the very wide ones start at the left edge so every cell is on screen
             : static_cast<short>((k * (256 / v[0] - 4)) % 224);
        sp.y = static_cast<short>(8 * band + v[2]);
        sp.flags = static_cast<unsigned short>((mixPrio ? prio[k % 3] : 0) | (v[1] >= 64 && (k & 1) ? ZPL_SPR_HFLIP : 0));
        sp.cells = ZPL_SPRCELLS;
        s.sprites.push_back(sp);
    }
}

static int failures = 0;

static void setControl(PPU& ppu, const int sc[4], int sprites) {
    for (int i = 0; i < 4; i++) w16(ppu, g_nextBase + ZPL_SCROLL_OFF + 2 * i, static_cast<uint16_t>(sc[i]));   // scroll lives in the frame block with the sprite lists
    w16(ppu, ZPL_CTRL_NCOLS, 33);
    w16(ppu, ZPL_CTRL_SPREN, static_cast<uint16_t>(sprites));
    w16(ppu, ZPL_CTRL_L1FLAGS, 0);
    w16(ppu, ZPL_CTRL_L0FLAGS, g_l0t ? ZPL_F_TRANSPARENT : 0);
    w16(ppu, ZPL_CTRL_WINBASE, g_winBase);
    w16(ppu, ZPL_CTRL_L0MODE, static_cast<uint16_t>(g_mode[0]));
    w16(ppu, ZPL_CTRL_L1MODE, static_cast<uint16_t>(g_mode[1]));
    {
        const uint16_t tab = g_palTable ? 0x1D80 : ZPL_PALTAB;   // the reserved table, or one the CPU put in free PPU memory (the sprite cell area is only used up to ~240 B here)
        for (int b = 0; b < 32; b++) w16(ppu, static_cast<uint16_t>(tab + 2 * b), static_cast<uint16_t>(g_bank[b]));
        w16(ppu, ZPL_CTRL_PALBASE, g_banksOn ? tab : 0);
    }
    for (int l = 1, end = g_nextBase + ZPL_FRAME_BLOCK; l >= 0; l--) {   // BG1's table is the topmost, BG0's just below it
        end -= static_cast<int>(tabBytes(l));
        if (g_mode[l] == 1) for (int i = 0; i < 256; i++) w16(ppu, static_cast<uint16_t>(end + 2 * i), g_tab[l][i]);
        if (g_mode[l] == 2) for (int i = 0; i < ZPL_TABY_COLS; i++) {      // per-column Y: the world row split into the tile row (0..63) and the fine row (0..7)
            w16(ppu, static_cast<uint16_t>(end + 2 * i), g_tab[l][i] >> 3);
            w16(ppu, static_cast<uint16_t>(end + 2 * (ZPL_TABY_COLS + i)), g_tab[l][i] & 7);
        }
    }
    {   // the overlay: its map goes where the palette copy was, so only once the PPU runs (RUN was already set by an earlier call: it has read the palette). Off under the palette bank
        // tests, which stage their palettes in the same place.
        const bool running = ppu.readMemory(ZPL_CTRL_RUN) != 0 || ppu.readMemory(ZPL_CTRL_RUN + 1) != 0;
        const bool on = g_ov.on && running && !g_banksOn;
        g_ovLive = on;
        if (on) for (int c = 0; c < 16 * 8; c++) { w16(ppu, static_cast<uint16_t>(ZPL_PAL + 4 * c), g_ov.map[c][0]); w16(ppu, static_cast<uint16_t>(ZPL_PAL + 4 * c + 2), g_ov.map[c][1]); }
        int ox, oy;
        ovScroll(sc, ox, oy);
        w16(ppu, ZPL_CTRL_L2SCX, static_cast<uint16_t>(ox));
        w16(ppu, ZPL_CTRL_L2SCY, static_cast<uint16_t>(oy));
        w16(ppu, ZPL_CTRL_L2BASE, on ? ZPL_PAL : 0);
    }
    w16(ppu, ZPL_CTRL_LISTBASE, g_nextBase);                       // flip to the block just filled
    g_nextBase = g_nextBase == ZPL_LISTS ? ZPL_LISTS2 : ZPL_LISTS;   // and fill the other one next time
    w16(ppu, ZPL_CTRL_RUN, 1);   // the PPU idles (serving tile uploads) until told to run
}

// run frames, then compare the last full latched frame; returns the mismatching pixel count
// A snapshot of one judged case for ZPhle: "ZPHS", u32 version (1), u32 feature bits (what the scene uses beyond plain BG0/BG1), the PPU memory $0000-$FFFF as the PPU holds it
// ($0000-$035F and $C000 up are zeros: microcode and open bus), the 256 palette words the scene was started with (the palette copy's memory is reused after RUN), the tiles
// (4 banks x 256 x 64 bytes; the harness only fills the first 64 of each), the frame the microcode drew (256 x 256 colour words) and, from version 2, the eight palette banks
// (8 x 256 words; bank 0 is the scene's own palette, 1-7 what the palette bank tests loaded).
enum { SNAP_SPRITES = 1, SNAP_TEXT = 2, SNAP_WINDOW = 4, SNAP_OVERLAY = 8, SNAP_RASTER_X = 16, SNAP_RASTER_Y = 32, SNAP_BANKS = 64 };
static void writeSnapshot(PPU& ppu, const Scene& scene, const uint16_t* frame) {
    static const char* dir = std::getenv("LAYERS_SNAPSHOT");
    static int n = 0;
    if (!dir) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/case%04d.zphs", dir, n++);
    FILE* f = std::fopen(path, "wb");
    if (!f) { std::printf("cannot write %s\n", path); return; }
    uint32_t feat = 0;
    if (!scene.sprites.empty()) feat |= SNAP_SPRITES;
    if (!scene.glyphs.empty()) feat |= SNAP_TEXT;
    if (scene.hasWin || !scene.boxes.empty()) feat |= SNAP_WINDOW;
    if (g_ovLive) feat |= SNAP_OVERLAY;
    for (int l = 0; l < 2; l++) { if (g_mode[l] == 1) feat |= SNAP_RASTER_X; if (g_mode[l] == 2) feat |= SNAP_RASTER_Y; }
    if (g_banksOn) feat |= SNAP_BANKS;
    const uint32_t head[2] = {2, feat};
    std::fwrite("ZPHS", 1, 4, f); std::fwrite(head, 4, 2, f);
    std::vector<uint8_t> mem(65536, 0);
    for (unsigned a = 0x0360; a < 0xC000; a++) mem[a] = ppu.readMemory(static_cast<uint16_t>(a));
    std::fwrite(mem.data(), 1, mem.size(), f);
    std::fwrite(scene.pal, 2, 256, f);
    static uint8_t tiles[4][256][64];
    std::memset(tiles, 0, sizeof tiles);
    for (int b = 0; b < 4; b++) std::memcpy(tiles[b], scene.tiles[b], sizeof scene.tiles[b]);
    std::fwrite(tiles, 1, sizeof tiles, f);
    std::fwrite(frame, 2, 256 * 256, f);
    uint16_t banks[8][256];
    std::memcpy(banks[0], scene.pal, sizeof banks[0]);
    for (int b = 1; b < 8; b++) std::memcpy(banks[b], g_bankPal[b], sizeof banks[b]);
    std::fwrite(banks, 2, 8 * 256, f);
    std::fclose(f);
}

static int runCase(System& sys, const Scene& scene, const int sc[4], int frames, bool verbose, int* lateOut = nullptr) {
    PPU& ppu = sys.getPPU();
    for (int f = 0; f < frames; f++) {
        sys.runCycles(System::CYCLES_PER_FRAME);
        if (verbose) std::printf("      frame %d: status %d, pending %u, EP=$%04X\n", f, ppu.readMemory(0x0364), ppu.readMemory(0x0360), ppu.getExecutionPointer());
    }
    for (int g = 0; sys.getDisplay().getCurrentScanline() != 258 && g < 2 * static_cast<int>(System::CYCLES_PER_FRAME); g++) sys.step();
    const uint8_t status = ppu.readMemory(0x0364);
    if (lateOut) *lateOut = status;
    const std::vector<uint16_t> want = reference(scene, sc);
    int bad = 0, shown = 0;
    std::vector<Color32> row(256);
    int badBand[32] = {0};
    std::vector<uint16_t> drawn(256 * 256);
    for (int y = 0; y < 256; y++) {
        sys.getDisplay().getScanline(y, row.data());
        for (int x = 0; x < 256; x++) {
            drawn[y * 256 + x] = Display::color32To16(row[x]);
            if (Display::color32To16(row[x]) != want[y * 256 + x]) {
                bad++; badBand[y / 8]++;
                if (verbose && shown++ < 14) {
                    int covers = 0;
                    for (const ZPL_Sprite& sp : scene.sprites) covers += (x >= sp.x && x < sp.x + sp.w * 8 && y >= sp.y && y < sp.y + sp.h * 8);
                    std::printf("      y=%d x=%d want %04X got %04X (sprites covering this pixel: %d)\n", y, x, want[y * 256 + x], Display::color32To16(row[x]), covers);
                }
            }
        }
    }
    writeSnapshot(ppu, scene, drawn.data());
    if (bad && verbose) {
        std::printf("      bad pixels per band:");
        for (int b = 0; b < 32; b++) if (badBand[b]) std::printf(" %d:%d", b, badBand[b]);
        std::printf("\n");
    }
    return bad;
}

// the window scenes: disjoint row ranges, so no band holds two ink spans or two glass spans
static void buildWindowScene(Scene& s, std::mt19937& rng, int id) {
    auto span = [&](int maxw, int* col, int* w) { *w = 1 + static_cast<int>(rng() % maxw); *col = static_cast<int>(rng() % (ZPL_WIN_COLS + 1 - *w)); };
    int col, w;
    s.fill[0] = static_cast<uint16_t>(rng() % 64);
    s.fill[1] = static_cast<uint16_t>(0x1000 | (rng() % 2) | ((rng() & 1) ? 0x08 : 0) | ((rng() & 1) ? 0x10 : 0));   // an opaque tile, no T
    s.glassMode = ZPL_GLASS_AVERAGE;
    switch (id) {
        case 1: span(19, &col, &w); addBox(s, rng, col, 2, w, 4, ZPL_BOX_SOLID);        // 21 rows of at most 19 cells: the cell pool holds 408
                span(19, &col, &w); addBox(s, rng, col, 9, w, 8, ZPL_BOX_SOLID);
                span(19, &col, &w); addBox(s, rng, col, 22, w, 9, ZPL_BOX_SOLID); break;
        case 2: addBox(s, rng, 0, 1, 1, 3, ZPL_BOX_SOLID); addBox(s, rng, 31, 5, 1, 2, ZPL_BOX_SOLID); addBox(s, rng, 0, 9, 32, 3, ZPL_BOX_SOLID);
                addBox(s, rng, 30, 14, 2, 2, ZPL_BOX_SOLID); addBox(s, rng, 0, 18, 2, 2, ZPL_BOX_SOLID); addBox(s, rng, 1, 22, 31, 3, ZPL_BOX_SOLID);
                addBox(s, rng, 0, 26, 31, 3, ZPL_BOX_SOLID); break;
        case 3: span(4, &col, &w); addBox(s, rng, col, 3, w, 3, ZPL_BOX_OVERLAY);
                span(4, &col, &w); addBox(s, rng, col, 10, w, 5, ZPL_BOX_OVERLAY);
                span(4, &col, &w); addBox(s, rng, col, 20, w, 8, ZPL_BOX_OVERLAY); break;
        case 4: case 5: case 6:
                s.glassMode = static_cast<unsigned>(id - 3);
                span(3, &col, &w); addBox(s, rng, col, 3, w, 4, ZPL_BOX_GLASS);
                span(3, &col, &w); addBox(s, rng, col, 12, w, 3, ZPL_BOX_GLASS); break;
        case 7: s.glassMode = ZPL_GLASS_AVERAGE;                      // text on glass: the same cells, both kinds (needs more budget than the shipped one)
                addBox(s, rng, 6, 4, 3, 3, ZPL_BOX_GLASS); addBox(s, rng, 6, 4, 3, 3, ZPL_BOX_OVERLAY); break;
        case 8: s.glassMode = ZPL_GLASS_ADD;
                span(20, &col, &w); addBox(s, rng, col, 2, w, 4, ZPL_BOX_SOLID);
                span(3, &col, &w); addBox(s, rng, col, 8, w, 2, ZPL_BOX_OVERLAY);
                span(3, &col, &w); addBox(s, rng, col, 12, w, 2, ZPL_BOX_GLASS); break;
        default: break;
    }
}

// pause and resume (docs/ppu/layers.md "Pause"), as a function so LAYERS_PAUSEONLY=1 can run it alone (the whole suite takes minutes)
static void testPause(System& sys, Scene& scene, std::mt19937& rng, bool verbose) {
    PPU& ppu = sys.getPPU();
    {   // pause and resume (docs/ppu/layers.md "Pause"): RUN = 0 sends the PPU back to its upload state at the end of the frame in hand; the CPU's tile mailbox works as before the first start; RUN = 3 resumes
        // WITHOUT loading the palette again (junk is put where the palette copy was, so a resume that read it would show). The reference is rendered from the scene with its tiles changed.
        std::printf("== pause and resume: new tile pixels uploaded while the game runs\n");
        g_mode[0] = g_mode[1] = 0; g_l0t = false; g_banksOn = false;
        const Ov savedOv = g_ov; g_ov.on = false;                                // the junk goes where the overlay's map would be
        clearWindow(scene); loadWindow(sys, scene);
        auto waitFor = [&](uint16_t addr, uint16_t value, int maxSlices) {   // let the PPU run in slices of a sixteenth of a frame until the word has the value
            for (int i = 0; i < maxSlices; i++) {
                if ((ppu.readMemory(addr) | (ppu.readMemory(addr + 1) << 8)) == value) return true;
                sys.runCycles(System::CYCLES_PER_FRAME / 16);
            }
            return (ppu.readMemory(addr) | (ppu.readMemory(addr + 1) << 8)) == value;
        };
        int pbad = 0, pruns = 0;
        static const int pscrolls[][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {457, 301, 130, 509}};
        for (int round = 0; round < 6; round++) {
            const int* sc = pscrolls[round % 3];
            for (int tries = 0; tries < 60; tries++) {                           // the reference draws every sprite, so judge scenes the budget admits whole
                addSprites(scene, rng, 10, 30, true);
                if (loadSprites(sys, scene) == 0) break;
            }
            setControl(ppu, sc, 1);
            for (int f = 0; f < 3; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            const int nchange = 1 + round * 3;                                   // 1, 4, 7, 10, 13, 16 tiles
            std::vector<std::pair<int, int>> changed;
            for (int k = 0; k < nchange; k++) {
                const int b = static_cast<int>(rng() % 4), t = static_cast<int>(rng() % 64);
                for (int px = 0; px < 64; px++) {
                    int idx = static_cast<int>(rng() & 0xFF);
                    if (b < 2 && idx % 16 == 0) idx++;
                    scene.tiles[b][t][px] = static_cast<uint8_t>(idx);
                }
                changed.push_back({b, t});
            }
            w16(ppu, ZPL_CTRL_RUN, 0);                                           // pause
            bool uploaded = true;
            for (const auto& bt : changed) {
                w16(ppu, ZPL_CTRL_TILEBANK, static_cast<uint16_t>(bt.first));
                w16(ppu, ZPL_CTRL_TILEID, static_cast<uint16_t>(bt.second));
                w16(ppu, ZPL_CTRL_TILEREQ, 1);
                uploaded = uploaded && waitFor(ZPL_CTRL_TILEREQ, 2, 64);         // the PPU answers once it is idle: at most a frame later
                for (int i = 0; i < 64; i++) ppu.writeMemory(static_cast<uint16_t>(0x0300 + i), scene.tiles[bt.first][bt.second][i]);
                w16(ppu, ZPL_CTRL_TILEREQ, 3);
                uploaded = uploaded && waitFor(ZPL_CTRL_TILEREQ, 0, 64);
            }
            for (int i = 0; i < 256; i++) w16(ppu, static_cast<uint16_t>(ZPL_PAL + 2 * i), static_cast<uint16_t>(0xBEEF ^ i));   // a palette reload would take this
            w16(ppu, ZPL_CTRL_RUN, 3);                                           // resume
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);                                                 // (no second setControl: it flips to the other frame block, which holds no sprites)
            int status = 0;
            const int bad = runCase(sys, scene, sc, 3, verbose, &status);
            pruns++;
            if (!uploaded || bad || (status & 3)) {
                pbad++;
                std::printf("  FAIL: round %d, %d tiles: uploads %s, %d wrong pixels, late/overflow bits %d\n", round, nchange, uploaded ? "served" : "NOT SERVED", bad, status & 3);
            }
            w16(ppu, 0x0364, 0);
        }
        std::printf("  %s: %d pauses, tiles changed through the mailbox and rendered right after the resume, %d failed\n", pbad == 0 ? "ok  " : "FAIL", pruns, pbad);
        if (pbad) failures++;
        g_ov = savedOv;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <layers.bin> [seed]\n", argv[0]); return 2; }
    const unsigned seed = argc > 2 ? std::atoi(argv[2]) : 1;
    std::vector<uint8_t> code;
    if (FILE* f = std::fopen(argv[1], "rb")) {
        uint8_t buf[4096]; size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) code.insert(code.end(), buf, buf + n);
        std::fclose(f);
    } else { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
    const bool verbose = std::getenv("LAYERS_VERBOSE") != nullptr;
    const bool textOnly = std::getenv("LAYERS_TEXTONLY") != nullptr;   // only the proportional text cases and their saturation
    const bool banksOnly = std::getenv("LAYERS_BANKSONLY") != nullptr;   // only the palette bank cases
    const bool satOnly = std::getenv("LAYERS_SATONLY") != nullptr;   // only the shipped-budget saturation: for the --pad builds, whose code overruns the window tables

    std::mt19937 rng(seed);
    Scene scene = makeScene(rng);
    System sys;
    sys.getDisplay().setRenderMode(RenderMode::RGBA16);
    PPU& ppu = sys.getPPU();
    for (int b = 0; b < 4; b++) for (int t = 0; t < 64; t++) uploadTile(ppu, b, t, scene.tiles[b][t]);
    loadScene(sys, scene);
    addSprites(scene, rng, 0, 0);
    const int zero[4] = {0, 0, 0, 0};
    setControl(ppu, zero, 0);
    loadSprites(sys, scene);
    ppu.loadMicrocode(code.data(), code.size(), 0);   // palette is loaded by the microcode itself, after the tile uploads
    ppu.setExecutionPointer(0);

    if (std::getenv("LAYERS_PAUSEONLY")) { testPause(sys, scene, rng, verbose); std::printf("%s\n", failures ? "FAILED" : "all ok"); return failures ? 1 : 0; }
    struct Case { const char* name; int sc[4]; int sprites; int count; int budget; bool wide; };
    const Case cases[] = {
        {"BG only, tile-aligned scroll",            {0, 0, 0, 0},          0, 0, 0},
        {"BG only, fine X and Y on both layers",    {3, 3, 5, 6},          0, 0, 0},
        {"BG only, big scroll, wraps both axes",    {457, 301, 130, 509},  0, 0, 0},
        {"BG only, different phases per layer",     {19, 1, 250, 7},       0, 0, 0},
        {"sprites, fine scroll",                    {3, 3, 5, 6},          1, 14, 40},
        {"sprites, aligned scroll",                 {0, 0, 0, 0},          1, 14, 40},
        {"sprites, wrapping scroll",                {457, 301, 130, 509},  1, 20, 60},
        {"wide sprites, mostly off-screen, fine scroll",      {3, 3, 5, 6},          1, 6, 0, true},
        {"wide sprites, mostly off-screen, aligned scroll",   {0, 0, 0, 0},          1, 6, 0, true},
        {"wide sprites, mostly off-screen, wrapping scroll",  {457, 301, 130, 509},  1, 6, 0, true},
        {"wide sprites, many",                                {3, 3, 5, 6},          1, 12, 0, true},
    };
    if (!satOnly && !textOnly && !banksOnly) {
    for (const Case& c : cases) {
        unsigned dropped = 0;
        clearWindow(scene); loadWindow(sys, scene);
        for (int tries = 0; tries < 60; tries++) {   // the reference draws every sprite, so judge scenes the budget admits whole
            if (c.wide) addWideSprites(scene, rng, c.count); else addSprites(scene, rng, c.count, c.budget);
            dropped = loadSprites(sys, scene);
            if (dropped == 0) break;
        }
        setControl(ppu, c.sc, c.sprites);
        // The harness rewrites the one buffer the PPU is walking (a cart double-buffers): let the transition frames pass, then judge.
        for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
        w16(ppu, 0x0364, 0);
        int status = 0;
        if (verbose) std::printf("   [before case: EP=$%04X REC=$%04X NREC=%u ORIG=%u frames=%u pending=%u]\n", ppu.getExecutionPointer(), ppu.getRegister(44), ppu.getRegister(45), ppu.getRegister(53), ppu.readMemory(ZPL_CTRL_FRAMES) | (ppu.readMemory(ZPL_CTRL_FRAMES + 1) << 8), ppu.readMemory(0x0360));
        const int bad = runCase(sys, scene, c.sc, 3, verbose, &status);
        const bool ok = bad == 0 && (status & 3) == 0 && dropped == 0;
        std::printf("  %s: %s (%d sprites, %u pieces dropped; %d wrong pixels; late/overflow bits %d; frames produced %u)\n", ok ? "ok  " : "FAIL", c.name,
                    static_cast<int>(scene.sprites.size()), dropped, bad, status & 3, ppu.readMemory(ZPL_CTRL_FRAMES) | (ppu.readMemory(ZPL_CTRL_FRAMES + 1) << 8));
        if (!ok) failures++;
        w16(ppu, 0x0364, 0);
    }
    }

    if (!satOnly && !textOnly && !banksOnly) {
    {   // the window layer: boxes of each kind over every scroll, with and without sprites (which it covers), against the per-pixel reference
        struct WinCase { const char* name; int sc[4]; int scene; int sprites; int sprBudget; unsigned long budget; };
        const WinCase wcases[] = {
            {"window: solid boxes, fine scroll",              {3, 3, 5, 6},         1, 0, 0, 0},
            {"window: solid boxes, aligned scroll",           {0, 0, 0, 0},         1, 0, 0, 0},
            {"window: solid boxes, wrapping scroll",          {457, 301, 130, 509}, 1, 0, 0, 0},
            {"window: solid at the screen edges, fine scroll", {3, 3, 5, 6},        2, 0, 0, 0},
            {"window: solid at the screen edges, aligned",    {0, 0, 0, 0},         2, 0, 0, 0},
            {"window: solid at the screen edges, X only",     {5, 0, 3, 0},         2, 0, 0, 0},
            {"window: overlay boxes",                         {3, 3, 5, 6},         3, 0, 0, 0},
            {"window: glass, average",                        {3, 3, 5, 6},         4, 0, 0, 0},
            {"window: glass, subtract",                       {3, 3, 5, 6},         5, 0, 0, 0},
            {"window: glass, add",                            {0, 0, 0, 0},         6, 0, 0, 0},
            {"window: text on glass, budget 2000",            {0, 0, 0, 0},         7, 0, 0, 2000},
            {"window: all three kinds",                       {3, 3, 5, 6},         8, 0, 0, 0},
            {"window over sprites, fine scroll",              {3, 3, 5, 6},         8, 1, 14, 0},
            {"window over sprites, aligned scroll",           {0, 0, 0, 0},         1, 1, 14, 0},
            {"window over sprites, wrapping scroll",          {457, 301, 130, 509}, 3, 1, 14, 0},
        };
        for (const WinCase& c : wcases) {
            unsigned wdropped = 0, dropped = 0;
            for (int tries = 0; tries < 60; tries++) {
                g_budget = c.budget ? c.budget : ZPL_BAND_BUDGET;
                clearWindow(scene); buildWindowScene(scene, rng, c.scene);
                wdropped = loadWindow(sys, scene);
                addSprites(scene, rng, c.sprites ? 20 : 0, c.sprBudget);
                dropped = loadSprites(sys, scene);
                if (wdropped == 0 && dropped == 0) break;
            }
            setControl(ppu, c.sc, c.sprites);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, c.sc, 3, verbose, &status);
            const bool ok = bad == 0 && (status & 3) == 0 && dropped == 0 && wdropped == 0;
            std::printf("  %s: %s (%d boxes, %u box-bands dropped, %d sprites, %u pieces dropped; %d wrong pixels; late/overflow bits %d)\n", ok ? "ok  " : "FAIL", c.name,
                        static_cast<int>(scene.boxes.size()), wdropped, static_cast<int>(scene.sprites.size()), dropped, bad, status & 3);
            if (!ok) failures++;
            w16(ppu, 0x0364, 0);
        }
        g_budget = ZPL_BAND_BUDGET;
        clearWindow(scene); loadWindow(sys, scene);
    }
    }

    if (!satOnly && !textOnly) {   // palette banks (docs/ppu/layers.md "Palette banks"): the CPU loads banks 1-3 through the mailbox, a table picks one per band
        std::printf("== palette banks\n");
        g_banksOn = false;
        setControl(ppu, zero, 0);                                               // RUN: the image load wiped the control block, a case's setControl is what normally starts the microcode
        for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);   // the microcode serves its mailbox from its first frame loop: let it start
        if (verbose) std::printf("   [after warm-up: frames=%u PALREQ=%u RUN=%u EP=$%04X state=%d]\n", ppu.readMemory(ZPL_CTRL_FRAMES) | (ppu.readMemory(ZPL_CTRL_FRAMES + 1) << 8), ppu.readMemory(ZPL_CTRL_PALREQ), ppu.readMemory(ZPL_CTRL_RUN), ppu.getExecutionPointer(), static_cast<int>(ppu.getState()));
        bool loaded = true;
        for (int k = 1; k <= 3; k++) {
            for (int i = 0; i < 256; i++) {
                const uint16_t c = static_cast<uint16_t>(rng() & 0xFFFE);
                g_bankPal[k][i] = (i % 16 == 0) ? c : (c | 1);
            }
            for (int i = 0; i < 256; i++) w16(ppu, ZPL_PAL + 2 * i, g_bankPal[k][i]);
            w16(ppu, ZPL_CTRL_PALSRC, ZPL_PAL);
            w16(ppu, ZPL_CTRL_PALREQ, static_cast<uint16_t>(k + 1));
            int frames = 0;
            while ((ppu.readMemory(ZPL_CTRL_PALREQ) | ppu.readMemory(ZPL_CTRL_PALREQ + 1)) != 0 && frames < 3) { sys.runCycles(System::CYCLES_PER_FRAME); frames++; }
            if (frames >= 3) loaded = false;
        }
        std::printf("  %s: the mailbox served three bank loads, each acked within a frame\n", loaded ? "ok  " : "FAIL");
        if (!loaded) failures++;
        struct BankCase { const char* name; int sc[4]; int sprites; int window; int mapKind; int table; bool text; };
        const BankCase bcases[] = {
            {"banks: bands cycle through banks 0-3, BG only, fine scroll",   {3, 3, 5, 6},         0, 0, 0, 0, false},
            {"banks: a random bank per band, BG only, wrapping scroll",      {457, 301, 130, 509}, 0, 0, 1, 0, false},
            {"banks: sprites of every priority, random banks",               {3, 3, 5, 6},         1, 0, 1, 0, false},
            {"banks: a table of the CPU's own, sprites, aligned scroll",             {0, 0, 0, 0},         1, 0, 1, 1, false},
            {"banks: window boxes of all three kinds over sprites",          {3, 3, 5, 6},         1, 8, 1, 0, false},
            {"banks: proportional text rows among sprites",                  {3, 3, 5, 6},         1, 0, 1, 1, true},
            {"banks: one bank everywhere is that bank's palette",            {3, 3, 5, 6},         1, 0, 2, 0, false},
        };
        for (const BankCase& c : bcases) {
            for (int b = 0; b < 32; b++) g_bank[b] = c.mapKind == 0 ? b % 4 : c.mapKind == 1 ? static_cast<int>(rng() % 4) : 2;
            g_banksOn = true; g_palTable = c.table;
            unsigned wdropped = 0, dropped = 0;
            for (int tries = 0; tries < 60; tries++) {
                g_budget = ZPL_BAND_BUDGET;
                clearWindow(scene);
                if (c.window) buildWindowScene(scene, rng, c.window);
                wdropped = loadWindow(sys, scene);
                scene.glyphs.clear();
                addSprites(scene, rng, c.sprites ? 20 : 0, 40, c.text);
                if (c.text) {
                    std::vector<int> rows;
                    while (static_cast<int>(rows.size()) < 4) { const int r = static_cast<int>(rng() % ZPL_BANDS); if (std::find(rows.begin(), rows.end(), r) == rows.end()) rows.push_back(r); }
                    addText(scene, rng, rows, 30);
                    g_textOver = 0;
                }
                dropped = loadSprites(sys, scene);
                if (wdropped == 0 && dropped == 0) break;
            }
            setControl(ppu, c.sc, c.sprites);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, c.sc, 3, verbose, &status);
            const bool ok = bad == 0 && (status & 3) == 0 && dropped == 0 && wdropped == 0;
            std::printf("  %s: %s (%d wrong pixels; late/overflow bits %d)\n", ok ? "ok  " : "FAIL", c.name, bad, status & 3);
            if (!ok) failures++;
            w16(ppu, 0x0364, 0);
        }
        // switched off again (PALBASE = 0): bank 0 everywhere, as if the feature did not exist
        g_banksOn = false;
        loadSprites(sys, scene);                                                // setControl flips to the other frame block: it has to hold this scene's sprites
        setControl(ppu, bcases[0].sc, 1);
        for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
        w16(ppu, 0x0364, 0);
        {
            int status = 0;
            const int bad = runCase(sys, scene, bcases[0].sc, 3, verbose, &status);
            const bool ok = bad == 0 && (status & 3) == 0;
            std::printf("  %s: banks off again: bank 0 everywhere (%d wrong pixels)\n", ok ? "ok  " : "FAIL", bad);
            if (!ok) failures++;
        }
        w16(ppu, 0x0364, 0);
        g_palTable = 0;
        scene.glyphs.clear();
        g_budget = ZPL_BAND_BUDGET;
        clearWindow(scene); loadWindow(sys, scene);
    }

    if (banksOnly) { std::printf("%s\n", failures ? "FAILED" : "all ok"); return failures ? 1 : 0; }

    if (!satOnly) {   // proportional text (docs/ppu/layers.md "Text"): glyph records after the band's sprites, before the window, against the per-pixel reference
        struct TextCase { const char* name; int sc[4]; int sprites; int rows; int perRow; bool window; int over; };
        const TextCase tcases[] = {
            {"text: three rows of 24 glyphs, aligned scroll",          {0, 0, 0, 0},         0, 3, 24, false, 0},
            {"text: six rows of 48 glyphs (the full band), fine scroll", {3, 3, 5, 6},       0, 6, 48, false, 0},
            {"text: glyphs hanging off the left and right edges",      {3, 3, 5, 6},         0, 5, 40, false, 0},
            {"text: rows among sprites of every priority",             {3, 3, 5, 6},         1, 5, 32, false, 0},
            {"text: rows under a window",                              {3, 3, 5, 6},         0, 5, 32, true, 0},
            {"text: sprites and a window, wrapping scroll",            {457, 301, 130, 509}, 1, 6, 40, true, 0},
            {"text: a count above the PPU's clamp is cut, the stream stays in step", {0, 0, 0, 0}, 1, 4, 48, false, 3},
        };
        for (const TextCase& c : tcases) {
            unsigned wdropped = 0, dropped = 0;
            std::vector<int> rows;
            for (int tries = 0; tries < 60; tries++) {
                g_budget = ZPL_BAND_BUDGET;
                clearWindow(scene);
                if (c.window) buildWindowScene(scene, rng, 3);
                wdropped = loadWindow(sys, scene);
                addSprites(scene, rng, c.sprites ? 20 : 0, 40, true);
                rows.clear();
                while (static_cast<int>(rows.size()) < c.rows) { const int r = static_cast<int>(rng() % ZPL_BANDS); if (std::find(rows.begin(), rows.end(), r) == rows.end()) rows.push_back(r); }
                addText(scene, rng, rows, c.perRow);
                g_textOver = c.over; g_textOverBand = rows[0];
                dropped = loadSprites(sys, scene);
                if (wdropped == 0 && dropped == 0) break;
            }
            setControl(ppu, c.sc, 1);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, c.sc, 3, verbose, &status);
            const bool ok = bad == 0 && (status & 3) == 0 && dropped == 0 && wdropped == 0;
            std::printf("  %s: %s (%d glyphs, %d sprites, %d boxes; %d wrong pixels; late/overflow bits %d)\n", ok ? "ok  " : "FAIL", c.name, static_cast<int>(scene.glyphs.size()),
                        static_cast<int>(scene.sprites.size()), static_cast<int>(scene.boxes.size()), bad, status & 3);
            if (!ok) failures++;
            w16(ppu, 0x0364, 0);
        }
        g_textOver = 0;
        scene.glyphs.clear();
        g_budget = ZPL_BAND_BUDGET;
        clearWindow(scene); loadWindow(sys, scene);
    }

    if (!satOnly) {   // text saturation: full rows of 48 glyphs in consecutive bands (a run is the worst case for a backlog, like the sprites'), with sprites on top of it, at the top and the bottom of the frame
        std::printf("== saturation with text: 9 consecutive rows of %u glyphs, sprites among them, plain and per-column Y layers\n", static_cast<unsigned>(ZPL_TEXT_MAX));
        static const int scrolls[][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {5, 5, 0, 3}};
        int late = 0, wrongRuns = 0, runs = 0;
        for (int wcfg = 0; wcfg < 2; wcfg++) for (const auto& sc : scrolls) for (int place = 0; place < 2; place++) for (int trial = 0; trial < 3; trial++) {
            g_mode[0] = g_mode[1] = wcfg ? 2 : 0; randomTables(rng);
            clearWindow(scene); loadWindow(sys, scene);
            g_budget = ZPL_BAND_BUDGET;
            addSprites(scene, rng, 14, 36, true);
            std::vector<int> rows;
            for (int i = 0; i < 9; i++) rows.push_back(place ? ZPL_BANDS - 9 + i : i);
            addText(scene, rng, rows, ZPL_TEXT_MAX);
            g_textOver = 0;
            const unsigned dropped = loadSprites(sys, scene);
            setControl(ppu, sc, 1);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, sc, 3, false, &status);
            runs++;
            if (status & 3) late++;
            if (bad || dropped) { wrongRuns++; std::printf("    FAIL: run %d (layers %s, place %d): %d wrong pixels, %u sprite pieces dropped\n", runs, wcfg ? "per-column Y" : "plain", place, bad, dropped); }
            w16(ppu, 0x0364, 0);
        }
        const bool ok = late == 0 && wrongRuns == 0;
        std::printf("  %s: %d runs, %d with a late or overflowed row, %d with wrong pixels\n", ok ? "ok  " : "FAIL", runs, late, wrongRuns);
        if (!ok) failures++;
        g_mode[0] = g_mode[1] = 0; g_l0t = false;
        scene.glyphs.clear();
        clearWindow(scene); loadWindow(sys, scene);
    }

    if (!satOnly) {   // text on top of the heaviest sprite bands: every band of a run holds the widest full set of sprites AND a full 48-glyph row (the frame block's 4 KiB limits how many bands can: `keep`)
        std::printf("== saturation with text and full sprite bands (15 pieces a band, the widest cells), plain and both-layers-per-column-Y\n");
        static const int scrolls[][4] = {{3, 3, 5, 6}, {5, 5, 0, 3}};
        static const int variants[][3] = {{15, 32, 0}, {15, 64, 3}, {15, 16, 2}, {8, 4, 5}};
        int late = 0, wrongRuns = 0, runs = 0, widest = 0, droppedRuns = 0;
        for (int wcfg = 0; wcfg < 2; wcfg++) for (const auto& sc : scrolls) for (const auto& v : variants) for (int place = 0; place < 2; place++) {
            g_mode[0] = g_mode[1] = wcfg ? 2 : 0; randomTables(rng);
            clearWindow(scene); loadWindow(sys, scene);
            g_budget = ZPL_BAND_BUDGET;
            placeSaturation(scene, v, place, true);
            const int perBand = std::min(15, v[0] * (v[2] ? 2 : 1));
            const int avail = 4088 - static_cast<int>(tabBytes()) - 6 * ZPL_BANDS - 220;
            const int nb = std::min(static_cast<int>(ZPL_BANDS), avail / (14 * perBand + 6));
            const int first = place ? ZPL_BANDS - nb : 0;
            const int keep = std::max(1, std::min(nb / 2, avail / (14 * perBand + 6 + 294)));
            // the sprites of the bands past the first `keep` go; the kept bands carry the text
            std::vector<ZPL_Sprite> kept;
            for (const ZPL_Sprite& sp : scene.sprites) { const int band = sp.y / 8; if (band >= first + (place ? nb - keep : 0) && band < first + (place ? nb : keep)) kept.push_back(sp); }
            scene.sprites = kept;
            std::vector<int> rows;
            for (int i = 0; i < keep; i++) rows.push_back(place ? ZPL_BANDS - keep + i : i);
            addText(scene, rng, rows, ZPL_TEXT_MAX);
            g_textOver = 0;
            const unsigned dropped = loadSprites(sys, scene);
            widest = std::max(widest, keep);
            setControl(ppu, sc, 1);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, sc, 3, false, &status);
            runs++;
            if (status & 3) late++;
            if (dropped == 0 && bad) { wrongRuns++; std::printf("    FAIL: run %d (variant %d/%d/%d, layers %s, place %d, %d bands): %d wrong pixels\n", runs, v[0], v[1], v[2], wcfg ? "per-column Y" : "plain", place, keep, bad); }   // pixels are judged only when the builder dropped nothing (the reference draws every sprite); the late bit always
            if (dropped) droppedRuns++;
            w16(ppu, 0x0364, 0);
        }
        const bool ok = late == 0 && wrongRuns == 0;
        std::printf("  %s: %d runs (up to %d consecutive bands of 15 sprites + 48 glyphs; %d had sprite pieces dropped by the budget, judged on the late bit only), %d with a late or overflowed row, %d with wrong pixels\n", ok ? "ok  " : "FAIL", runs, widest, droppedRuns, late, wrongRuns);
        if (!ok) failures++;
        g_mode[0] = g_mode[1] = 0; g_l0t = false;
        scene.glyphs.clear();
        clearWindow(scene); loadWindow(sys, scene);
    }

    std::vector<unsigned long> budgetList = {ZPL_BAND_BUDGET};   // LAYERS_BUDGET=a,b,c: the saturation tests run at each
    if (const char* list = std::getenv("LAYERS_BUDGET")) { budgetList.clear(); for (const char* q = list; *q;) { budgetList.push_back(std::strtoul(q, const_cast<char**>(&q), 10)); if (*q == ',') q++; } }

    if (!satOnly && !textOnly) {
    for (size_t wbi = 0; wbi < budgetList.size(); wbi++) {   // saturation with a window: whatever the window shape, the sprites the builder still admits never make a band late
        g_budget = budgetList[wbi];
        std::printf("== saturation with the window layer at a per-band budget of %lu, fine scroll on both layers\n", g_budget); g_statBand = g_statFrame = g_statWidest = g_statRuns = 0;
        static const int scrolls[][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {1, 7, 2, 4}, {7, 1, 6, 2}, {5, 5, 0, 3}};
        const int variants[][3] = {{2, 4, 0}, {4, 2, 0}, {8, 1, 5}, {4, 4, 0}, {6, 4, 3}, {16, 4, 3}, {16, 1, 7}, {15, 16, 2}, {15, 32, 0}, {15, 32, 0}, {15, 32, 5}, {15, 64, 3}, {15, 128, 0}, {15, 200, 7}};
        const char* shapeNames[] = {"solid 28x12", "solid full-width strip", "solid 1-wide column", "overlay 4 + glass 3", "solid 2-wide + overlay", "overlay and glass on the same rows", "solid 12x32 (tall)"};
        int lateRuns = 0;
        // the layers' raster modes: plain, and both layers per-column Y (the most producer work per band); LAYERS_RASTER_ALL=1 runs every combination
        static const int wcfgs[5][2] = {{0, 0}, {2, 2}, {1, 1}, {1, 2}, {2, 1}};
        const int nwcfg = std::getenv("LAYERS_RASTER_ALL") ? 5 : 2;
        for (int wcfg = 0; wcfg < nwcfg; wcfg++) for (int shape = 0; shape < 7; shape++) for (const auto& sc : scrolls) for (const auto& v : variants) for (int place = 0; place < 2; place++) {
            g_mode[0] = wcfgs[wcfg][0]; g_mode[1] = wcfgs[wcfg][1]; randomTables(rng);
            clearWindow(scene);
            scene.fill[0] = 3; scene.fill[1] = 0x1000; scene.glassMode = ZPL_GLASS_AVERAGE;
            switch (shape) {
                case 0: addBox(scene, rng, 2, 10, 28, 12, ZPL_BOX_SOLID); break;
                case 1: addBox(scene, rng, 0, 24, 32, 8, ZPL_BOX_SOLID); break;
                case 2: addBox(scene, rng, 7, 0, 1, 32, ZPL_BOX_SOLID); break;
                case 3: addBox(scene, rng, 5, 4, 4, 6, ZPL_BOX_OVERLAY); addBox(scene, rng, 9, 12, 3, 6, ZPL_BOX_GLASS); break;
                case 4: addBox(scene, rng, 3, 2, 2, 10, ZPL_BOX_SOLID); addBox(scene, rng, 20, 20, 4, 8, ZPL_BOX_OVERLAY); break;
                case 5: addBox(scene, rng, 4, 8, 3, 8, ZPL_BOX_GLASS); addBox(scene, rng, 4, 8, 3, 8, ZPL_BOX_OVERLAY); break;
                default: addBox(scene, rng, 6, 0, 12, 32, ZPL_BOX_SOLID); break;
            }
            loadWindow(sys, scene);
            placeSaturation(scene, v, place, false);
            const unsigned dropped = loadSprites(sys, scene);
            setControl(ppu, sc, 1);
            for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            const int status = ppu.readMemory(0x0364);
            if (status & 3) std::printf("  LATE: window %s, %d sprites of %d tiles per band at +%d, scroll %d,%d,%d,%d, run at the %s, layer modes %d/%d: %u pieces dropped; bits %d\n", shapeNames[shape], v[0], v[1], v[2], sc[0], sc[1], sc[2], sc[3], place ? "bottom" : "top", g_mode[0], g_mode[1], dropped, status & 3);
            lateRuns += status & 3 ? 1 : 0;
            w16(ppu, 0x0364, 0);
        }
        g_mode[0] = g_mode[1] = 0;
        const bool ok = lateRuns == 0;
        std::printf("  %s: saturated bands under a window never go late at %lu\n", ok ? "ok  " : "FAIL", g_budget);
        std::printf("     (%u frames loaded: up to %u pieces in a band, %u in a frame, widest piece %u cells)\n", g_statRuns, g_statBand, g_statFrame, g_statWidest);
        if (!ok && wbi == 0) failures++;
        clearWindow(scene); loadWindow(sys, scene);
        g_budget = ZPL_BAND_BUDGET;
    }
    }

    {   // saturation at the shipped budget, then (LAYERS_BUDGET=1) a sweep of the budget to find where it stops fitting
        const std::vector<unsigned long>& budgets = budgetList;
        for (size_t bi = 0; bi < budgets.size(); bi++) {
            g_budget = budgets[bi];
            std::printf("== saturation at a per-band budget of %lu channel-cycles, fine scroll on both layers\n", g_budget); g_statBand = g_statFrame = g_statWidest = g_statRuns = 0;
            static int scrolls[64][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {1, 7, 2, 4}, {7, 1, 6, 2}, {5, 5, 0, 3}};
            size_t nScrolls = 5;
            if (std::getenv("LAYERS_ALLPHASES")) {   // every (fine Y of BG0, fine Y of BG1) pair: the background's cost depends on nothing else
                nScrolls = 0;
                for (int o0 = 0; o0 < 8; o0++) for (int o1 = 0; o1 < 8; o1++) { scrolls[nScrolls][0] = 3; scrolls[nScrolls][1] = 16 + o0; scrolls[nScrolls][2] = 5; scrolls[nScrolls][3] = 40 + o1; nScrolls++; }
            }
            int lateRuns = 0;
            // {sprites per band, width in tiles, y offset inside the band}: all share one 4-cell array, so nothing but the budget limits them
            const int variants[][3] = {{2, 4, 0}, {2, 4, 3}, {4, 2, 0}, {8, 1, 5}, {4, 4, 0}, {6, 4, 3}, {16, 4, 3}, {16, 1, 7}, {15, 16, 2}, {15, 32, 0}, {15, 32, 0}, {15, 32, 5}, {15, 64, 3}, {15, 128, 0}, {15, 200, 7}};
            static const int rcfgs[5][2] = {{0, 0}, {1, 1}, {2, 2}, {1, 2}, {2, 1}};   // each layer's raster mode: plain, per-line X, per-column Y, in the combinations
            for (int rcfg = 0; rcfg < 5; rcfg++) for (size_t si = 0; si < nScrolls; si++) for (const auto& v : variants) for (int place = 0; place < 2; place++) {
                const int* sc = scrolls[si];
                g_mode[0] = rcfgs[rcfg][0]; g_mode[1] = rcfgs[rcfg][1]; randomTables(rng);
                if (std::getenv("LAYERS_ALLPHASES") && !(v[0] == 16 || v[0] == 15 || v[0] == 6 || (v[0] == 4 && v[1] == 4))) continue;
                placeSaturation(scene, v, place, false);
                const unsigned dropped = loadSprites(sys, scene);
                setControl(ppu, sc, 1);
                for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
                w16(ppu, 0x0364, 0);
                for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
                const int status = ppu.readMemory(0x0364);
                if (status & 3) std::printf("  LATE: %2d sprites of %d tiles per band at +%d, scroll %d,%d,%d,%d, run at the %s, layer modes %d/%d: %u pieces dropped; bits %d\n", v[0], v[1], v[2], sc[0], sc[1], sc[2], sc[3], place ? "bottom" : "top", g_mode[0], g_mode[1], dropped, status & 3);
                lateRuns += status & 3 ? 1 : 0;
                w16(ppu, 0x0364, 0);
            }
            g_mode[0] = g_mode[1] = 0;
            const bool ok = lateRuns == 0;
            std::printf("  %s: saturated bands never go late at %lu\n", ok ? "ok  " : "FAIL", g_budget);
        std::printf("     (%u frames loaded: up to %u pieces in a band, %u in a frame, widest piece %u cells)\n", g_statRuns, g_statBand, g_statFrame, g_statWidest);
            if (!ok && bi == 0) failures++;
        }
        g_budget = ZPL_BAND_BUDGET;
    }

    if (!satOnly && !textOnly) {
    {   // sprite priority: behind BG0, between the layers, above both, against the per-pixel reference. BG0 gets the see-through tiles first, and L0FLAGS = T
        // (g_l0t) makes them see-through: only then does a sprite behind BG0 show at all (with BG0 opaque it must vanish, which the reference checks too)
        for (int c = 0; c < 64 * 64; c++) scene.map[0][c][1] = static_cast<uint16_t>((scene.map[0][c][1] & ~3) | (rng() % 4));
        loadScene(sys, scene);
        struct PrioCase { const char* name; int sc[4]; bool l0t; int winScene; int sprites; int tiles; };   // sprites/tiles: fewer under a window, which takes its share of the band budget
        const PrioCase pcases[] = {
            {"priority: BG0 opaque, fine scroll",              {3, 3, 5, 6},         false, 0, 24, 70},
            {"priority: BG0 opaque, aligned scroll",           {0, 0, 0, 0},         false, 0, 24, 70},
            {"priority: BG0 transparent, fine scroll",         {3, 3, 5, 6},         true,  0, 24, 70},
            {"priority: BG0 transparent, aligned scroll",      {0, 0, 0, 0},         true,  0, 24, 70},
            {"priority: BG0 transparent, wrapping scroll",     {457, 301, 130, 509}, true,  0, 24, 70},
            {"priority: BG0 transparent, different phases",    {19, 1, 250, 7},      true,  0, 24, 70},
            {"priority: under a solid window, fine scroll",    {3, 3, 5, 6},         true,  1, 16, 40},
            {"priority: under overlay and glass",              {3, 3, 5, 6},         true,  8, 10, 25},
        };
        for (const PrioCase& c : pcases) {
            unsigned dropped = 0, wdropped = 0;
            g_l0t = c.l0t;
            for (int tries = 0; tries < 60; tries++) {
                clearWindow(scene);
                if (c.winScene) buildWindowScene(scene, rng, c.winScene);
                wdropped = loadWindow(sys, scene);
                addSprites(scene, rng, c.sprites, c.tiles, true);
                dropped = loadSprites(sys, scene);
                if (dropped == 0 && wdropped == 0) break;
            }
            setControl(ppu, c.sc, 1);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, c.sc, 3, verbose, &status);
            const bool ok = bad == 0 && (status & 3) == 0 && dropped == 0 && wdropped == 0;
            std::printf("  %s: %s (%d sprites, %u pieces dropped; %d wrong pixels; late/overflow bits %d)\n", ok ? "ok  " : "FAIL", c.name,
                        static_cast<int>(scene.sprites.size()), dropped, bad, status & 3);
            if (!ok) failures++;
            w16(ppu, 0x0364, 0);
        }
        // saturated bands with the pieces spread over the three priorities: the extra passes must not make a band late
        std::printf("== saturation with the pieces spread over the three priorities, BG0 transparent, fine scroll on both layers\n"); g_statBand = g_statFrame = g_statWidest = g_statRuns = 0;
        g_l0t = true;
        clearWindow(scene); loadWindow(sys, scene);
        static const int scrolls[][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {1, 7, 2, 4}, {7, 1, 6, 2}, {5, 5, 0, 3}};
        const int variants[][3] = {{2, 4, 0}, {4, 2, 0}, {8, 1, 5}, {4, 4, 0}, {6, 4, 3}, {16, 4, 3}, {16, 1, 7}, {15, 16, 2}, {15, 32, 0}, {15, 32, 0}, {15, 32, 5}, {15, 64, 3}, {15, 128, 0}, {15, 200, 7}};
        int lateRuns = 0;
        for (const auto& sc : scrolls) for (const auto& v : variants) for (int place = 0; place < 2; place++) {
            placeSaturation(scene, v, place, true);
            const unsigned dropped = loadSprites(sys, scene);
            setControl(ppu, sc, 1);
            for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            for (int f = 0; f < 4; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            const int status = ppu.readMemory(0x0364);
            if (status & 3) std::printf("  LATE: %2d sprites of %d tiles per band at +%d, scroll %d,%d,%d,%d, run at the %s: %u pieces dropped; bits %d\n", v[0], v[1], v[2], sc[0], sc[1], sc[2], sc[3], place ? "bottom" : "top", dropped, status & 3);
            lateRuns += status & 3 ? 1 : 0;
            w16(ppu, 0x0364, 0);
        }
        std::printf("  %s: saturated bands with mixed priorities never go late\n", lateRuns == 0 ? "ok  " : "FAIL");
        std::printf("     (%u frames loaded: up to %u pieces in a band, %u in a frame, widest piece %u cells)\n", g_statRuns, g_statBand, g_statFrame, g_statWidest);
        if (lateRuns) failures++;
        g_l0t = false;
    }
    }


    if (!satOnly && !textOnly) {
    {   // raster layers: each layer plain, per-line X or per-column Y, against the per-pixel reference, alone and under sprites of every priority and a window.
        // The tables are random (0..511 everywhere), the worst case for the clip and the wrap; a per-line table of 256 words and a per-column one of 33.
        std::printf("== raster layers: per-line X and per-column Y on each layer, against the per-pixel reference\n");
        struct RCase { const char* name; int m0, m1; };
        const RCase rcases[] = {{"BG0 per-line X", 1, 0}, {"BG1 per-line X", 0, 1}, {"BG0 per-column Y", 2, 0}, {"BG1 per-column Y", 0, 2},
                                {"both per-line X", 1, 1}, {"both per-column Y", 2, 2}, {"BG0 X, BG1 Y", 1, 2}, {"BG0 Y, BG1 X", 2, 1}};
        static const int rscrolls[][4] = {{3, 3, 5, 6}, {0, 0, 0, 0}, {457, 301, 130, 509}, {19, 1, 250, 7}};
        const char* extraNames[] = {"layers alone", "with sprites of every priority", "with a window over glass"};
        for (int c = 0; c < 64 * 64; c += 3) {   // holes in BG1 (a third of its cells): BG0 shows through them, so a wrong BG0 is seen and not just hidden behind an opaque BG1
            scene.map[1][c][0] = static_cast<uint16_t>((scene.map[1][c][0] & 0xFF00) | 63);
            scene.map[1][c][1] = 0x1000 | 3 | 0x04;
        }
        loadScene(sys, scene);
        int rbad = 0, rruns = 0;
        for (const RCase& rc : rcases) for (int extra = 0; extra < 3; extra++) for (const auto& sc : rscrolls) {
            g_mode[0] = rc.m0; g_mode[1] = rc.m1; randomTables(rng);
            g_l0t = extra == 1;
            unsigned dropped = 0, wdropped = 0;
            clearWindow(scene);
            for (int tries = 0; tries < 60; tries++) {   // the reference draws everything, so judge scenes the budget admits whole
                if (extra == 2) buildWindowScene(scene, rng, 8);
                wdropped = loadWindow(sys, scene);
                if (extra == 1) addSprites(scene, rng, 20, 60, true); else if (extra == 2) addSprites(scene, rng, 6, 20); else addSprites(scene, rng, 0, 0);
                dropped = loadSprites(sys, scene);
                if (dropped == 0 && wdropped == 0) break;
                clearWindow(scene);
            }
            setControl(ppu, sc, extra != 0);
            for (int f = 0; f < 2; f++) sys.runCycles(System::CYCLES_PER_FRAME);
            w16(ppu, 0x0364, 0);
            int status = 0;
            const int bad = runCase(sys, scene, sc, 3, verbose, &status);
            rruns++;
            if (bad || (status & 3) || dropped || wdropped) {
                rbad++;
                std::printf("  FAIL: %s, %s, scroll %d,%d,%d,%d: %d wrong pixels; late/overflow bits %d; %u pieces and %u box-bands dropped\n", rc.name, extraNames[extra], sc[0], sc[1], sc[2], sc[3], bad, status & 3, dropped, wdropped);
            }
            w16(ppu, 0x0364, 0);
        }
        std::printf("  %s: %d raster cases (%d with sprites, %d with a window), %d failed\n", rbad == 0 ? "ok  " : "FAIL", rruns, rruns / 3, rruns / 3, rbad);
        if (rbad) failures++;
        g_mode[0] = g_mode[1] = 0; g_l0t = false;
        clearWindow(scene); loadWindow(sys, scene);
    }
    }


    if (!satOnly && !textOnly && !banksOnly) testPause(sys, scene, rng, verbose);

    if (std::getenv("LAYERS_SWEEP")) {
        std::printf("== sprite load sweep (fine scroll on both layers): where the frame stops fitting\n");
        const int sc[4] = {3, 3, 5, 6};
        for (int budget = 20; budget <= 260; budget += 20) {
            int lateFrames = 0, wrong = 0; unsigned droppedTotal = 0;
            for (int trial = 0; trial < 3; trial++) {
                addSprites(scene, rng, 200, budget);
                droppedTotal += loadSprites(sys, scene);
                setControl(ppu, sc, 1);
                int status = 0;
                wrong += runCase(sys, scene, sc, 4, false, &status) > 0;
                lateFrames += status & 1;
                w16(ppu, 0x0364, 0);
            }
            std::printf("  %3d sprite cells: %d/3 trials had wrong pixels, late bit in %d/3, %u pieces dropped by the per-band cap\n", budget, wrong, lateFrames, droppedTotal);
        }
    }
    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
