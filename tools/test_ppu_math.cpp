// The PPU math port (rev 15; docs/ppu.md "Math port"): words at $0220-$022F, switched on by $0362 bit 1.
//   write A ($0220), B ($0222), ANGLE ($022A);  read PRODLO ($0224), PRODHI signed ($0226), PRODHI unsigned ($0228), SIN ($022C), COS ($022E)
// Checks, against references that do not share code with the port:
//   - off (the default, and after a reset) the addresses are plain memory, exactly as on rev 13;
//   - on, every product word against 64-bit integer maths (edge cases, then millions of random pairs), byte reads included;
//   - sin and cos for every one of the 65536 angles against the Boot ROM's COP #$F0 / #$F1 functions (one table, one answer);
//   - a real PPU program doing it with SETDP / MOVDP / MOV, which costs what any memory word costs;
//   - the state hash: untouched while the port is off, different once on, identical for two identical runs.
#include "boot_hle.h"
#include "system.h"
#include <cstdint>
#include <cstdio>
#include <random>

using namespace ZeroPoint;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); } } while (0)

static uint16_t rd16(PPU& p, uint16_t addr) { return static_cast<uint16_t>(p.readMemory(addr) | (p.readMemory(addr + 1) << 8)); }
static void wr16(PPU& p, uint16_t addr, uint16_t v) { p.writeMemory(addr, v & 0xFF); p.writeMemory(addr + 1, v >> 8); }
static void mathOn(PPU& p, bool on) { wr16(p, 0x0362, on ? 2 : 0); }

static const uint16_t A = 0x0220, B = 0x0222, LO = 0x0224, HI_S = 0x0226, HI_U = 0x0228, ANG = 0x022A, SIN = 0x022C, COS = 0x022E;

int main() {
    System sys;
    PPU& ppu = sys.getPPU();

    std::printf("== off: plain memory, as on rev 13\n");
    for (uint16_t a = 0x0220; a <= 0x022F; a++) ppu.writeMemory(a, static_cast<uint8_t>(0xA0 + (a & 15)));
    bool plain = true;
    for (uint16_t a = 0x0220; a <= 0x022F; a++) plain &= ppu.readMemory(a) == static_cast<uint8_t>(0xA0 + (a & 15));
    CHECK(plain, "with the port off a word written at $0220-$022F does not read back");
    const uint64_t offHash = ppu.stateHash();

    std::printf("== on: the operands read back, the results are computed\n");
    mathOn(ppu, true);
    wr16(ppu, A, 0x1234); wr16(ppu, B, 0x0007); wr16(ppu, ANG, 0x4000);
    CHECK(rd16(ppu, A) == 0x1234 && rd16(ppu, B) == 0x0007 && rd16(ppu, ANG) == 0x4000, "A, B and ANGLE do not read back what was written");
    CHECK(rd16(ppu, LO) == ((0x1234 * 7) & 0xFFFF) && rd16(ppu, HI_U) == 0 && rd16(ppu, HI_S) == 0, "0x1234 * 7: %04X %04X %04X", rd16(ppu, LO), rd16(ppu, HI_U), rd16(ppu, HI_S));
    CHECK(rd16(ppu, SIN) == 0x7FFF && rd16(ppu, COS) == 0, "sin and cos of a quarter turn: %04X %04X", rd16(ppu, SIN), rd16(ppu, COS));
    CHECK(ppu.stateHash() != offHash, "the state hash does not see the port being on");

    std::printf("== products: edge cases\n");
    struct Edge { uint16_t a, b; };
    const Edge edges[] = {{0, 0}, {1, 1}, {0xFFFF, 0xFFFF}, {0x8000, 0x8000}, {0x8000, 0x7FFF}, {0x7FFF, 0x7FFF}, {0xFFFF, 1}, {1, 0xFFFF}, {0x8000, 0xFFFF}, {0x0100, 0x0100}, {0xFF00, 0x0100}, {0x00FF, 0xFF00}};
    for (const Edge& e : edges) {
        wr16(ppu, A, e.a); wr16(ppu, B, e.b);
        const uint32_t pu = static_cast<uint32_t>(e.a) * e.b;
        const int32_t ps = static_cast<int32_t>(static_cast<int16_t>(e.a)) * static_cast<int32_t>(static_cast<int16_t>(e.b));
        CHECK(rd16(ppu, LO) == (pu & 0xFFFF) && rd16(ppu, HI_U) == (pu >> 16) && rd16(ppu, HI_S) == (static_cast<uint32_t>(ps) >> 16),
              "%04X x %04X: got lo %04X hiU %04X hiS %04X, want %04X %04X %04X", e.a, e.b, rd16(ppu, LO), rd16(ppu, HI_U), rd16(ppu, HI_S), pu & 0xFFFF, pu >> 16, static_cast<uint32_t>(ps) >> 16);
    }
    wr16(ppu, A, 0x8000); wr16(ppu, B, 0x8000);   // the one signed case that overflows 31 bits: -32768 * -32768 = 2^30
    CHECK(rd16(ppu, HI_S) == 0x4000 && rd16(ppu, HI_U) == 0x4000, "-32768 * -32768 high words: %04X %04X", rd16(ppu, HI_S), rd16(ppu, HI_U));

    std::printf("== products: 4 million random pairs, byte by byte\n");
    std::mt19937 rng(1);
    long wrong = 0;
    for (int i = 0; i < 4000000; i++) {
        const uint16_t a = static_cast<uint16_t>(rng()), b = static_cast<uint16_t>(rng());
        ppu.writeMemory(A, a & 0xFF); ppu.writeMemory(A + 1, a >> 8); ppu.writeMemory(B, b & 0xFF); ppu.writeMemory(B + 1, b >> 8);
        const uint64_t pu = static_cast<uint64_t>(a) * b;
        const int64_t ps = static_cast<int64_t>(static_cast<int16_t>(a)) * static_cast<int64_t>(static_cast<int16_t>(b));
        const uint16_t wantHiS = static_cast<uint16_t>((ps >> 16) & 0xFFFF);
        wrong += ppu.readMemory(LO) != (pu & 0xFF) || ppu.readMemory(LO + 1) != ((pu >> 8) & 0xFF);
        wrong += ppu.readMemory(HI_U) != ((pu >> 16) & 0xFF) || ppu.readMemory(HI_U + 1) != ((pu >> 24) & 0xFF);
        wrong += ppu.readMemory(HI_S) != (wantHiS & 0xFF) || ppu.readMemory(HI_S + 1) != (wantHiS >> 8);
    }
    CHECK(wrong == 0, "%ld wrong product bytes out of 24 million", wrong);

    std::printf("== sine and cosine: all 65536 angles against COP #$F0 / #$F1\n");
    wrong = 0;
    for (uint32_t ang = 0; ang < 65536; ang++) {
        wr16(ppu, ANG, static_cast<uint16_t>(ang));
        wrong += rd16(ppu, SIN) != BootHLE::sinQ15(static_cast<uint16_t>(ang));
        wrong += rd16(ppu, COS) != BootHLE::cosQ15(static_cast<uint16_t>(ang));
    }
    CHECK(wrong == 0, "%ld angles differ from the Boot ROM's table", wrong);
    wr16(ppu, ANG, 0x4000 * 3);   // -1.0 is $8001, never $8000: the table is symmetric
    CHECK(rd16(ppu, SIN) == 0x8001, "sin of three quarters of a turn is %04X", rd16(ppu, SIN));

    std::printf("== a PPU program: SETDP / MOVDP / MOV\n");
    {   // R10..R19 = the port's addresses, R1 = a, R2 = b, R6 = the angle; the program stores the operands and loads the five results into R3, R4, R5, R7, R8
        static const uint8_t prog[] = {
            0xF2, 10 << 2, 0xF3, 1 << 2,        // SETDP R10 ($0220); MOVDP R1  (A)
            0xF2, 11 << 2, 0xF3, 2 << 2,        // SETDP R11 ($0222); MOVDP R2  (B)
            0xF2, 12 << 2, 0xF8, 3 << 2,        // SETDP R12 ($0224); MOV R3    (PRODLO)
            0xF2, 13 << 2, 0xF8, 4 << 2,        // SETDP R13 ($0226); MOV R4    (PRODHI signed)
            0xF2, 14 << 2, 0xF8, 5 << 2,        // SETDP R14 ($0228); MOV R5    (PRODHI unsigned)
            0xF2, 15 << 2, 0xF3, 6 << 2,        // SETDP R15 ($022A); MOVDP R6  (ANGLE)
            0xF2, 16 << 2, 0xF8, 7 << 2,        // SETDP R16 ($022C); MOV R7    (SIN)
            0xF2, 17 << 2, 0xF8, 8 << 2,        // SETDP R17 ($022E); MOV R8    (COS)
        };
        System s2;
        PPU& p = s2.getPPU();
        mathOn(p, true);
        p.loadMicrocode(prog, sizeof prog, 0);
        mathOn(p, true);                         // loading a program resets the PPU's mode, like write-ahead: a program turns the port on itself
        const uint16_t a = 0xC000, b = 0x0123, ang = 0x2000;
        p.setRegister(1, a); p.setRegister(2, b); p.setRegister(6, ang);
        const uint16_t addr[] = {0x0220, 0x0222, 0x0224, 0x0226, 0x0228, 0x022A, 0x022C, 0x022E};
        for (int i = 0; i < 8; i++) p.setRegister(10 + i, addr[i]);
        p.setExecutionPointer(0);
        p.start();
        int cycles = 0;
        for (; cycles < 200 && p.getExecutionPointer() < sizeof prog; cycles++) p.tick();
        const uint32_t pu = static_cast<uint32_t>(a) * b;
        const int32_t ps = static_cast<int32_t>(static_cast<int16_t>(a)) * static_cast<int32_t>(b);
        CHECK(p.getRegister(3) == (pu & 0xFFFF) && p.getRegister(5) == (pu >> 16) && p.getRegister(4) == (static_cast<uint32_t>(ps) >> 16),
              "the program read lo %04X hiS %04X hiU %04X, want %04X %04X %04X", p.getRegister(3), p.getRegister(4), p.getRegister(5), pu & 0xFFFF, static_cast<uint32_t>(ps) >> 16, pu >> 16);
        CHECK(p.getRegister(7) == BootHLE::sinQ15(ang) && p.getRegister(8) == BootHLE::cosQ15(ang), "the program read sin %04X cos %04X", p.getRegister(7), p.getRegister(8));
        // 8 SETDP (2 each) + 3 MOVDP + 5 MOV (3 each) = 40 cycles; the loop stops when the last one issues, 3 cycles before it finishes
        std::printf("  the whole sequence took %d cycles (a SETDP is 2, a MOV or MOVDP 3)\n", cycles);
        CHECK(cycles >= 37 && cycles <= 41, "the sequence took %d cycles, expected about 38", cycles);
    }

    std::printf("== off again: a reset puts it back to plain memory\n");
    sys.softReset();
    PPU& p3 = sys.getPPU();
    p3.writeMemory(LO, 0x5A); p3.writeMemory(LO + 1, 0xA5);
    CHECK(rd16(p3, LO) == 0xA55A, "after a reset the port is still on (read %04X)", rd16(p3, LO));

    std::printf("== the state hash: the same run twice is the same, and the port off changes nothing\n");
    {
        System x, y;
        for (System* s : {&x, &y}) { mathOn(s->getPPU(), true); wr16(s->getPPU(), A, 77); wr16(s->getPPU(), B, 99); wr16(s->getPPU(), ANG, 1234); }
        CHECK(x.getPPU().stateHash() == y.getPPU().stateHash(), "two identical runs hash differently");
        System z; mathOn(z.getPPU(), false);
        System w;
        CHECK(z.getPPU().stateHash() == w.getPPU().stateHash(), "writing 0 to the mode word changed the hash of a machine that never used the port");
    }

    std::printf(failures ? "FAILED: %d\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
