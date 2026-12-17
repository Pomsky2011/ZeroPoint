// The rev 17 PPU accelerators (docs/ppu.md): the divide window of the math port, and the three draw engines that share the line blitter's four channels - the affine blit
// (a rotated / scaled / flipped texture into a rectangle, 4bpp / 8bpp / direct colour), the fill (a solid or gradient rectangle) and the line / triangle rasteriser. Like the
// scaled blit each is a port of words that a write to its GO word snapshots into a free channel; the pixels are written when the channel completes, in launch order after
// every earlier tile blit, through the palette bank the launch selected (palSnapshot) and the blend settings as they were then.
#include "ppu.h"
#include "display.h"
#include <algorithm>
#include <cassert>
#include <cstdlib>

namespace ZeroPoint {

namespace {

constexpr uint16_t CYC_AFF_BASE = 12;    // affine blit: 12 + one cycle per destination pixel of each row it writes
constexpr uint16_t CYC_FILL_BASE = 8;    // fill: 8 + one cycle per four pixels of each row (it writes a word at a time)
constexpr uint16_t CYC_TRI_BASE = 12;    // line: 8 + one per pixel; triangle: 12 + per bounding-box row 1 + one per two pixels across

inline uint32_t u32(uint16_t lo, uint16_t hi) { return static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16); }

// the rows of a rectangle at y0 (signed) that a launch with the clip window [clip0, clip1) (signed words) writes: [lo, hi) inside 0..256
inline void clipRows(int y0, int h, uint16_t clip0, uint16_t clip1, int& lo, int& hi) {
    lo = std::max({y0, static_cast<int>(static_cast<int16_t>(clip0)), 0});
    hi = std::min({y0 + h, static_cast<int>(static_cast<int16_t>(clip1)), 256});
}

// a colour channel a + (b - a) k / n, truncating toward zero (n = 0: a)
inline uint32_t lerp8(uint32_t a, uint32_t b, int k, int n) {
    if (n <= 0) return a;
    return static_cast<uint32_t>(static_cast<int>(a) + ((static_cast<int>(b) - static_cast<int>(a)) * k) / n);
}
inline uint32_t lerpColor(uint32_t c0, uint32_t c1, int k, int n) {
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) out |= lerp8((c0 >> sh) & 0xFF, (c1 >> sh) & 0xFF, k, n) << sh;
    return out;
}

}  // namespace

// ---- divide ---------------------------------------------------------------------------------------------------------------------------------------------------------

uint8_t PPU::divPortByte(uint16_t address) const {
    // The dividend (two words), the divisor and the six results are all functions of the three words written. Unsigned: the 32-bit quotient and the 16-bit remainder;
    // a divisor of 0 gives a quotient of $FFFFFFFF and the low word of the dividend as remainder. Signed (32-bit / 16-bit, truncated toward zero, the remainder
    // takes the dividend's sign): a divisor of 0 gives the largest value of the dividend's sign ($7FFFFFFF or $80000000) and the dividend's low word as remainder, and
    // -2^31 / -1 (which does not fit) gives $7FFFFFFF and a remainder of 0.
    const uint16_t word = static_cast<uint16_t>(address & ~1u);
    const uint32_t n = u32(memory[DIV_NL] | (memory[DIV_NL + 1] << 8), memory[DIV_NH] | (memory[DIV_NH + 1] << 8));
    const uint16_t d = static_cast<uint16_t>(memory[DIV_D] | (memory[DIV_D + 1] << 8));
    uint16_t v;
    switch (word) {
        case DIV_UQ_LO: case DIV_UQ_HI: {
            const uint32_t q = d == 0 ? 0xFFFFFFFFu : n / d;
            v = static_cast<uint16_t>(word == DIV_UQ_LO ? q & 0xFFFF : q >> 16);
            break;
        }
        case DIV_UREM: v = d == 0 ? static_cast<uint16_t>(n & 0xFFFF) : static_cast<uint16_t>(n % d); break;
        case DIV_SQ_LO: case DIV_SQ_HI: case DIV_SREM: {
            const int32_t ns = static_cast<int32_t>(n);
            const int32_t ds = static_cast<int16_t>(d);
            uint32_t q; uint16_t r;
            if (ds == 0) { q = ns < 0 ? 0x80000000u : 0x7FFFFFFFu; r = static_cast<uint16_t>(n & 0xFFFF); }
            else if (ns == INT32_MIN && ds == -1) { q = 0x7FFFFFFFu; r = 0; }
            else { q = static_cast<uint32_t>(ns / ds); r = static_cast<uint16_t>(ns % ds); }
            v = word == DIV_SREM ? r : static_cast<uint16_t>(word == DIV_SQ_LO ? q & 0xFFFF : q >> 16);
            break;
        }
        default: return memory[address];
    }
    return static_cast<uint8_t>((address & 1) ? (v >> 8) : (v & 0xFF));
}

// ---- launch ---------------------------------------------------------------------------------------------------------------------------------------------------------

uint8_t PPU::drawStatus() const {
    uint8_t status = drawOverrun ? LINE_STATUS_OVERRUN : 0;
    for (size_t i = 0; i < NUM_LINE_CHANNELS; i++)
        if (blitChannels[NUM_BLIT_CHANNELS + i].busy) status |= static_cast<uint8_t>(1u << i);
    return status;
}

// The local rows [lo, hi) (inside 0..256) a launch of `kind` with the port words `w` can write; empty when hi <= lo.
bool PPU::drawRows(uint8_t kind, const uint16_t* w, int& lo, int& hi) {
    switch (kind) {
        case 1: lo = w[2]; hi = w[2] < 256 ? lo + 1 : lo; break;                                        // a line blit: row Y, unsigned
        case 2: clipRows(static_cast<int16_t>(w[7]), w[9], w[10], w[11], lo, hi); break;                // scaled: Y, H, CLIP0, CLIP1
        case 3: clipRows(static_cast<int16_t>(w[15]), w[17], w[19], w[20], lo, hi); break;
        case 4: clipRows(static_cast<int16_t>(w[1]), w[3], w[9], w[10], lo, hi); break;
        default: {
            const int cmd = w[0] & 3;
            const int y0 = static_cast<int16_t>(w[2]), y1 = static_cast<int16_t>(w[4]), y2 = static_cast<int16_t>(w[6]);
            const int miny = cmd == 1 ? std::min({y0, y1, y2}) : std::min(y0, y1), maxy = cmd == 1 ? std::max({y0, y1, y2}) : std::max(y0, y1);
            lo = std::max({miny, static_cast<int>(static_cast<int16_t>(w[9])), 0});
            hi = std::min({maxy + 1, static_cast<int>(static_cast<int16_t>(w[10])), 256});
            if (cmd > 1) hi = lo;
        }
    }
    return hi > lo;
}

uint64_t PPU::drawCost(uint8_t kind, const uint16_t* w, int lo, int hi) {
    const uint64_t rows = hi > lo ? static_cast<uint64_t>(hi - lo) : 0;
    switch (kind) {
        case 1: return 8 + static_cast<uint64_t>(w[3]);                                                  // CYC_LINE_BASE + one a pixel
        case 2: return 8 + rows * std::min<uint16_t>(w[8], SCALE_MAX_W);                                 // CYC_SCALE_BASE + rows * W
        case 3: return CYC_AFF_BASE + rows * std::min<uint16_t>(w[16], AFF_MAX_W);
        case 4: return CYC_FILL_BASE + rows * ((std::min<uint16_t>(w[2], AFF_MAX_W) + 3u) / 4u);
        default: {
            const int x0 = static_cast<int16_t>(w[1]), y0 = static_cast<int16_t>(w[2]), x1 = static_cast<int16_t>(w[3]), y1 = static_cast<int16_t>(w[4]);
            if ((w[0] & 3) == 0) return 8 + static_cast<uint64_t>(std::max(std::abs(x1 - x0), std::abs(y1 - y0)) + 1);
            if ((w[0] & 3) != 1) return CYC_TRI_BASE;
            const int x2 = static_cast<int16_t>(w[5]);
            const int minx = std::max(std::min({x0, x1, x2}), 0), maxx = std::min(std::max({x0, x1, x2}), 255);
            const uint64_t width = maxx >= minx ? static_cast<uint64_t>(maxx - minx + 1) : 0;
            return CYC_TRI_BASE + rows * (1 + (width + 1) / 2);
        }
    }
}

void PPU::setupDrawChannel(BlitChannel& ch, uint8_t kind, const uint16_t* w) const {
    ch.kind = kind;
    if (kind == 1) { ch.lineSrc = w[0]; ch.x = w[1]; ch.y = w[2]; ch.lineCount = w[3]; }
    else if (kind == 2) {
        ch.lineSrc = w[0]; ch.sStride = w[1]; ch.sU0 = w[2]; ch.sV0 = w[3]; ch.sDu = w[4]; ch.sDv = w[5];
        ch.x = w[6]; ch.y = w[7]; ch.sW = std::min<uint16_t>(w[8], SCALE_MAX_W); ch.sH = w[9]; ch.sClip0 = w[10]; ch.sClip1 = w[11];
    } else for (unsigned k = 0; k < 24; k++) ch.dw[k] = w[k];
}

void PPU::goDraw(uint8_t kind, uint16_t first, unsigned nwords, uint8_t goValue) {
    std::array<uint16_t, 24> w{};
    for (unsigned k = 0; k < nwords; k++) w[k] = static_cast<uint16_t>(memory[first + 2 * k] | (memory[first + 2 * k + 1] << 8));
    if (draw17Port && (goValue & 2)) { queueDraw(kind, w.data()); return; }
    if (launchDrawNow(kind, w.data())) return;
    if (kind == 1) lineOverrun = true; else if (kind == 2) scaleOverrun = true; else drawOverrun = true;
}

bool PPU::launchDrawNow(uint8_t kind, const uint16_t* w) {
    // Snapshot the words into a free channel of the line blitter's four; the pixels are written when it completes. Launch order is retire order and a draw also waits for every
    // earlier tile blit (so overlapping draws keep their z-order whatever they cost); the line blit alone keeps no order, as it never did.
    for (size_t i = NUM_BLIT_CHANNELS; i < blitChannels.size(); i++) {
        BlitChannel& ch = blitChannels[i];
        if (ch.busy) continue;
        ch = BlitChannel();
        ch.pal = palSnapshot();
        ch.blendMode = tileBlendMode;
        ch.translucency = tileTranslucency;
        setupDrawChannel(ch, kind, w);
        int lo, hi; drawRows(kind, w, lo, hi);
        const uint64_t cost = drawCost(kind, w, lo, hi);
        ch.busy = true;
        busyBlitChannelCount++;
        if (kind == 1) {
            ch.completeAt = clk + cost;
        } else {
            ch.completeAt = std::max(clk + cost, lastTileCompleteAt + 1);
            lastTileCompleteAt = ch.completeAt;
        }
        flightInsert(ch.completeAt, static_cast<unsigned>(i));
        refreshEvent();
        return true;
    }
    return false;
}

void PPU::queueDraw(uint8_t kind, const uint16_t* w) {
    // The launch goes into the tile-row queue's ring (so it keeps program order with queued tile rows), with its rows made absolute from the frame word at $035E exactly as a
    // queued tile row's are; it is dispatched when its last row is writable and a line channel is free, and the late bit is set if a row has left the window by the time it runs.
    if (tqPending + 1 > TQ_CAPACITY) { tqOverflow = true; return; }
    RowCmd& c = tqRing[(tqHead + tqCount) % TQ_CAPACITY];
    c = RowCmd();
    c.drawKind = kind;
    c.count = 1;
    for (unsigned k = 0; k < 24; k++) c.dw[k] = w[k];
    const int64_t fro = display != nullptr ? display->getFrameRowOffset() : 0;
    const int64_t hw = fro / VISIBLE_SCANLINES;
    const int16_t ahead = static_cast<int16_t>(static_cast<uint16_t>(memory[TQ_FRAME] | (memory[TQ_FRAME + 1] << 8)) - static_cast<uint16_t>(hw & 0xFFFF));
    c.absY = fro + static_cast<int64_t>(ahead) * VISIBLE_SCANLINES;
    c.blendMode = tileBlendMode;
    c.translucency = tileTranslucency;
    c.pal = palSnapshot();
    int lo, hi;
    c.empty = !drawRows(kind, w, lo, hi);
    c.r0 = c.absY + lo; c.r1 = c.absY + hi - 1;
    c.blitCost = static_cast<uint32_t>(drawCost(kind, w, lo, hi));
    if (tqPending == 0) tqAt = clk + 1;
    tqCount++;
    tqPending += 1;
    refreshEvent();
}

int PPU::drawRowShift(const BlitChannel& ch) const {
    return ch.fromQueue && display != nullptr ? static_cast<int>(ch.absY - display->getFrameRowOffset()) : 0;
}

void PPU::dispatchQueuedDraw(const RowCmd& cmd) {
    for (size_t i = NUM_BLIT_CHANNELS; i < blitChannels.size(); i++) {
        BlitChannel& ch = blitChannels[i];
        if (ch.busy) continue;
        ch = BlitChannel();
        ch.pal = cmd.pal;
        ch.blendMode = cmd.blendMode;
        ch.translucency = cmd.translucency;
        setupDrawChannel(ch, cmd.drawKind, cmd.dw.data());
        ch.fromQueue = true;
        ch.absY = cmd.absY;
        ch.busy = true;
        busyBlitChannelCount++;
        ch.completeAt = std::max(clk + cmd.blitCost, lastTileCompleteAt + 1);
        lastTileCompleteAt = ch.completeAt;
        flightInsert(ch.completeAt, static_cast<unsigned>(i));
        return;
    }
    assert(false && "a queued draw was dispatched with no line channel free");
}

void PPU::executeDraw(const BlitChannel& ch) {
    if (display == nullptr) return;
    if (ch.kind == 3) executeAffine(ch);
    else if (ch.kind == 4) executeFill(ch);
    else if (ch.kind == 5) executeLineTri(ch);
}

// One destination pixel: converts to the framebuffer's format, blending with what is there first when the launch asked for it (RGBA16 only, like the tile blitter's
// blend modes: the launch's blend mode, with the translucency of slot 0 as the alpha; an alpha of 0 or an empty destination pixel stores the colour unblended).
static inline void storePixel(PPU& ppu, Display* display, uint8_t* base, bool mode16, int x, uint32_t color, bool blend, uint8_t bmode, uint8_t alpha,
                              uint32_t (PPU::*blender)(uint32_t, uint32_t, uint8_t, uint8_t)) {
    if (mode16) {
        uint8_t* px = base + 2 * x;
        if (blend && alpha > 0) {
            const uint16_t d16 = static_cast<uint16_t>(px[0] | (px[1] << 8));
            const uint8_t r5 = (d16 >> 1) & 0x1F, g5 = (d16 >> 6) & 0x1F, b5 = (d16 >> 11) & 0x1F;
            const uint8_t r8 = static_cast<uint8_t>((r5 << 3) | (r5 >> 2)), g8 = static_cast<uint8_t>((g5 << 3) | (g5 >> 2)), b8 = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
            const uint32_t dst = (static_cast<uint32_t>(r8) << 24) | (static_cast<uint32_t>(g8) << 16) | (static_cast<uint32_t>(b8) << 8) | ((d16 & 1) ? 0xFFu : 0u);
            if (dst != 0) color = (ppu.*blender)(color, dst, bmode, alpha);
        }
        const uint16_t c16 = Display::color32To16(color);
        px[0] = static_cast<uint8_t>(c16 & 0xFF);
        px[1] = static_cast<uint8_t>(c16 >> 8);
    } else {
        uint8_t* px = base + 4 * x;
        px[0] = static_cast<uint8_t>(color >> 24); px[1] = static_cast<uint8_t>((color >> 16) & 0xFF); px[2] = static_cast<uint8_t>((color >> 8) & 0xFF); px[3] = static_cast<uint8_t>(color & 0xFF);
    }
    (void)display;
}

// ---- affine blit ----------------------------------------------------------------------------------------------------------------------------------------------

void PPU::executeAffine(const BlitChannel& ch) {
    // The rectangle at (x, y) (signed), W wide and H high, is filled from a texture at SRC, STRIDE bytes a row. Destination pixel (i, j), j counted from the rectangle's own top
    // (so clipping it into bands does not move its texels), samples the texture at u = U0 + i DUDX + j DUDY, v = V0 + i DVDX + j DVDY (signed 16.16, modulo 2^32): column
    // floor(u), row floor(v). FLAGS: bits 0-3 / 4-7 = log2 of the texture's width / height in texels; bit 8 = CLAMP (a sample outside the texture is not drawn; else it wraps
    // at the size); bits 9-10 = format (0 4bpp palette16, high nibble first for an even column; 1 8bpp palette256; 2 direct 16-bit BBGR words, alpha = bit 0; 3 direct 32-bit
    // RGBA, R first in memory); bit 11 = BLEND. A texel with alpha 0 is not drawn. Addresses wrap at 64 KiB. Only rows inside [clip0, clip1) (signed) and the screen are written.
    const uint16_t* w = ch.dw.data();
    const uint16_t src = w[0], stride = w[1];
    const int64_t u0 = static_cast<int32_t>(u32(w[2], w[3])), v0 = static_cast<int32_t>(u32(w[4], w[5]));
    const int64_t dudx = static_cast<int32_t>(u32(w[6], w[7])), dvdx = static_cast<int32_t>(u32(w[8], w[9]));
    const int64_t dudy = static_cast<int32_t>(u32(w[10], w[11])), dvdy = static_cast<int32_t>(u32(w[12], w[13]));
    const int x0 = static_cast<int16_t>(w[14]), y0 = static_cast<int16_t>(w[15]);
    const int width = std::min<uint16_t>(w[16], AFF_MAX_W);
    const uint16_t flags = w[18];
    int lo, hi; clipRows(y0, w[17], w[19], w[20], lo, hi);
    const int i0 = std::max(0, -x0), i1 = std::min(width, 256 - x0);
    if (hi <= lo || i1 <= i0) return;
    const unsigned wlog = flags & 15, hlog = (flags >> 4) & 15;
    const int32_t wmask = (1 << wlog) - 1, hmask = (1 << hlog) - 1;
    const bool clamp = (flags & 0x100) != 0, blend = (flags & 0x800) != 0;
    const unsigned fmt = (flags >> 9) & 3;
    const bool mode16 = display->getRenderMode() == RenderMode::RGBA16;
    const PalSnap& pal = *ch.pal;
    const int shift = drawRowShift(ch);
    for (int r = lo; r < hi; r++) {
        uint8_t* base = display->rowBase(r + shift);
        if (base == nullptr) { if (ch.fromQueue) tqLate = true; continue; }
        const int64_t j = r - y0;
        for (int i = i0; i < i1; i++) {
            const uint32_t u = static_cast<uint32_t>(u0 + i * dudx + j * dudy), v = static_cast<uint32_t>(v0 + i * dvdx + j * dvdy);
            int32_t tx = static_cast<int32_t>(u) >> 16, ty = static_cast<int32_t>(v) >> 16;
            if (clamp) { if (tx < 0 || tx > wmask || ty < 0 || ty > hmask) continue; }
            else { tx &= wmask; ty &= hmask; }
            const uint32_t row = static_cast<uint32_t>(src) + static_cast<uint32_t>(ty) * stride;
            uint32_t color;
            if (fmt == 0) {
                const uint8_t pair = memory[static_cast<uint16_t>(row + (tx >> 1))];
                color = pal.p16[(tx & 1) ? (pair & 0x0F) : (pair >> 4)];
            } else if (fmt == 1) {
                color = pal.p256[memory[static_cast<uint16_t>(row + tx)]];
            } else if (fmt == 2) {
                const uint16_t a = static_cast<uint16_t>(row + 2 * tx);
                color = expandPalette16(static_cast<uint16_t>(memory[a] | (memory[static_cast<uint16_t>(a + 1)] << 8)));
            } else {
                const uint16_t a = static_cast<uint16_t>(row + 4 * tx);
                color = (static_cast<uint32_t>(memory[a]) << 24) | (static_cast<uint32_t>(memory[static_cast<uint16_t>(a + 1)]) << 16) |
                        (static_cast<uint32_t>(memory[static_cast<uint16_t>(a + 2)]) << 8) | memory[static_cast<uint16_t>(a + 3)];
            }
            if ((color & 0xFF) == 0) continue;
            storePixel(*this, display, base, mode16, x0 + i, color, blend, ch.blendMode, ch.translucency[0], &PPU::blendColors);
        }
    }
}

// ---- fill -----------------------------------------------------------------------------------------------------------------------------------------------------

void PPU::executeFill(const BlitChannel& ch) {
    // The rectangle at (x, y) (signed), W wide and H high, in colour C0, or shading from C0 to C1. Colours are 32-bit RGBA (R in the top byte of the high word, A the low byte of
    // the low word); FLAGS bit 3 makes each the 16-bit BBGR word in its low word instead. FLAGS bits 0-1: 0 solid, 1 vertical gradient (C0 on the top row, C1 on the last),
    // 2 horizontal (C0 on the left column, C1 on the last), 3 diagonal (C0 at the top left corner, C1 at the bottom right); each channel is a + (b - a) k / (n - 1) for
    // step k of n, truncating toward zero. Bit 2 = BLEND (as the affine blit's); bit 4 = a colour with alpha 0 is written too (it clears the pixel), else it is skipped.
    const uint16_t* w = ch.dw.data();
    const int x0 = static_cast<int16_t>(w[0]), y0 = static_cast<int16_t>(w[1]);
    const int width = std::min<uint16_t>(w[2], AFF_MAX_W), height = w[3];
    const uint16_t flags = w[8];
    uint32_t c0 = u32(w[4], w[5]), c1 = u32(w[6], w[7]);
    if (flags & 8) { c0 = expandPalette16(w[4]); c1 = expandPalette16(w[6]); }
    int lo, hi; clipRows(y0, height, w[9], w[10], lo, hi);
    const int i0 = std::max(0, -x0), i1 = std::min(width, 256 - x0);
    if (hi <= lo || i1 <= i0) return;
    const unsigned grad = flags & 3;
    const bool blend = (flags & 4) != 0, writeClear = (flags & 16) != 0;
    const bool mode16 = display->getRenderMode() == RenderMode::RGBA16;
    const int shift = drawRowShift(ch);
    for (int r = lo; r < hi; r++) {
        uint8_t* base = display->rowBase(r + shift);
        if (base == nullptr) { if (ch.fromQueue) tqLate = true; continue; }
        const int j = r - y0;
        for (int i = i0; i < i1; i++) {
            uint32_t color = c0;
            if (grad == 1) color = lerpColor(c0, c1, j, height - 1);
            else if (grad == 2) color = lerpColor(c0, c1, i, width - 1);
            else if (grad == 3) color = lerpColor(c0, c1, i + j, width + height - 2);
            if ((color & 0xFF) == 0 && !writeClear) continue;
            storePixel(*this, display, base, mode16, x0 + i, color, blend, ch.blendMode, ch.translucency[0], &PPU::blendColors);
        }
    }
}

// ---- line / triangle ------------------------------------------------------------------------------------------------------------------------------------------

void PPU::executeLineTri(const BlitChannel& ch) {
    // FLAGS bits 0-1: 0 = a line from (X0, Y0) to (X1, Y1), both ends drawn (Bresenham: the major axis steps every pixel, the error term starts at dx - |dy| and a tie moves
    // both axes), 1 = a filled triangle (X0, Y0) (X1, Y1) (X2, Y2), either winding, pixel centres at the integers + 1/2, a pixel exactly on an edge drawn only when the edge is a
    // top or a left one (so triangles sharing an edge never double-draw or leave a gap); other values draw nothing. Bit 2 = BLEND, bit 3 = the colour is 16-bit BBGR in its low
    // word, bit 4 = an alpha-0 colour is written too. Only rows inside [clip0, clip1) (signed) and the screen are written; x outside 0..255 is dropped per pixel.
    const uint16_t* w = ch.dw.data();
    const uint16_t flags = w[0];
    const unsigned cmd = flags & 3;
    uint32_t color = u32(w[7], w[8]);
    if (flags & 8) color = expandPalette16(w[7]);
    if ((color & 0xFF) == 0 && !(flags & 16)) return;
    const bool blend = (flags & 4) != 0;
    const bool mode16 = display->getRenderMode() == RenderMode::RGBA16;
    const int lo = std::max(static_cast<int>(static_cast<int16_t>(w[9])), 0), hi = std::min(static_cast<int>(static_cast<int16_t>(w[10])), 256);
    if (hi <= lo) return;
    const int shift = drawRowShift(ch);
    auto plot = [&](int x, int y) {
        if (y < lo || y >= hi || x < 0 || x >= 256) return;
        uint8_t* base = display->rowBase(y + shift);
        if (base == nullptr) { if (ch.fromQueue) tqLate = true; return; }
        storePixel(*this, display, base, mode16, x, color, blend, ch.blendMode, ch.translucency[0], &PPU::blendColors);
    };
    int ax = static_cast<int16_t>(w[1]), ay = static_cast<int16_t>(w[2]);
    int bx = static_cast<int16_t>(w[3]), by = static_cast<int16_t>(w[4]);
    if (cmd == 0) {
        const int dx = std::abs(bx - ax), dy = -std::abs(by - ay);
        const int sx = ax < bx ? 1 : -1, sy = ay < by ? 1 : -1;
        int err = dx + dy;
        for (;;) {
            plot(ax, ay);
            if (ax == bx && ay == by) break;
            const int e2 = 2 * err;
            if (e2 >= dy) { err += dy; ax += sx; }
            if (e2 <= dx) { err += dx; ay += sy; }
        }
        return;
    }
    if (cmd != 1) return;
    int cx = static_cast<int16_t>(w[5]), cy = static_cast<int16_t>(w[6]);
    int64_t area2 = static_cast<int64_t>(bx - ax) * (cy - ay) - static_cast<int64_t>(by - ay) * (cx - ax);
    if (area2 == 0) return;
    if (area2 < 0) { std::swap(bx, cx); std::swap(by, cy); }   // the third vertex is on the positive side of the first edge
    const int px[3] = {ax, bx, cx}, py[3] = {ay, by, cy};
    const int minx = std::max(std::min({ax, bx, cx}), 0), maxx = std::min(std::max({ax, bx, cx}), 255);
    const int miny = std::max(std::min({ay, by, cy}), lo), maxy = std::min(std::max({ay, by, cy}), hi - 1);
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            bool inside = true;
            for (int e = 0; e < 3 && inside; e++) {
                const int p = e, q = (e + 1) % 3;
                const int64_t dx = px[q] - px[p], dy = py[q] - py[p];
                const int64_t e2 = dx * (2LL * y + 1 - 2LL * py[p]) - dy * (2LL * x + 1 - 2LL * px[p]);
                const bool topLeft = dy < 0 || (dy == 0 && dx > 0);
                if (e2 < 0 || (e2 == 0 && !topLeft)) inside = false;
            }
            if (inside) plot(x, y);
        }
    }
}

}  // namespace ZeroPoint
