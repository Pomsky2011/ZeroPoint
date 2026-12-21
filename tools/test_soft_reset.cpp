// test_soft_reset: the reset button as an NMI (docs/zpb-format.md "NMI reset"). tools/test_soft_reset.sh builds the three cartridges.
//
//   test_soft_reset <bootrom.bin|none> <default.zpb> <handler.zpb> <noflag.zpb>
//
// Each cartridge counts its entries in Work RAM ($80:4000); a Work RAM byte the host plants ($80:4020) says RAM is kept. Run to the first entry, press the reset button
// (softReset()), then:
//   a flagged cartridge (header flags bit 2) is entered again within a couple of frames, whichever boot it has: the Boot ROM, whose splash and signature check take seconds,
//     never ran. Its registers are what the boot leaves, the trampoline is in Work RAM, and a cartridge with its own handler saw exactly one NMI;
//   one without the flag runs the boot ROM again (immediately, under the HLE boot; after the splash under the real one), as every reset did before revision 19.
// Also prints the CPU cycles from the reset button to the entry point, under this boot: the HLE's COST_ENTER is set so that it matches the real ROM's.
#include "system.h"
#include <cstdio>
#include <string>

using namespace ZeroPoint;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

constexpr uint32_t ENTRIES = 0x804000, MARKER = 0x804010, KEPT = 0x804020, NMIS = 0x804100;   // clear of the first KB of work RAM, which the real Boot ROM zeroes at every boot

struct Machine {
    System sys;
    bool ok = false;
    explicit Machine(const std::string& boot, const std::string& rom, uint32_t revision = System::CORE_REVISION) {
        sys.setRevision(revision);
        if (boot != "none" && !sys.loadBootROM(boot)) { std::fprintf(stderr, "cannot load boot ROM %s\n", boot.c_str()); return; }
        sys.setVerifySignatures(true);
        if (!sys.loadROM(rom)) { std::fprintf(stderr, "cannot load %s\n", rom.c_str()); return; }
        sys.powerOn();
        ok = true;
    }
    uint8_t rd(uint32_t a) { return sys.getCPU().readByte(a); }
    // runs frames until the entry counter reaches n; returns the frames it took (-1: not in `limit`)
    int runToEntry(int n, int limit) {
        for (int f = 0; f < limit; f++) {
            if (rd(ENTRIES) >= n) return f;
            sys.stepFrame();
        }
        return rd(ENTRIES) >= n ? limit : -1;
    }
};

// CPU cycles from the reset button to the first instruction of the entry point, with the default NMI handler: the NMI itself, `COP #$F8`, and the service
uint64_t resetToEntry(Machine& m) {
    CPU& cpu = m.sys.getCPU();
    for (int i = 0; i < 20000000; i++) {
        m.sys.step();
        if (cpu.getPB() == 0 && cpu.getPC() == 0x8000) return cpu.getCycleCount();
    }
    return 0;
}

void flagged(const std::string& boot, const char* name, const std::string& rom, bool ownHandler, uint32_t revision = System::CORE_REVISION) {
    std::printf("%s cartridge, boot %s, revision %u\n", name, boot == "none" ? "HLE" : "real", revision);
    Machine m(boot, rom, revision);
    if (!m.ok) { check(false, "loads"); return; }
    int first = m.runToEntry(1, 1500);
    check(first >= 0, "enters its program after the boot");
    check(m.rd(MARKER) == 0xA5, "...and sets its marker");
    m.sys.getCPU().writeByte(KEPT, 0x5C);
    m.sys.getCPU().writeByte(MARKER, 0x00);
    uint64_t cyc = 0;
    for (int i = 0; i < 100000; i++) m.sys.step();                           // the raster is mid-frame when the button goes down
    const int rasterBefore = m.sys.getDisplay().getCurrentScanline();
    m.sys.softReset();
    if (revision >= System::RASTER_RESET_REVISION) check(rasterBefore > 0 && m.sys.getDisplay().getCurrentScanline() == 0, "the display raster restarts with the master clock (scanline 0 right after the button)");
    else check(rasterBefore > 0 && m.sys.getDisplay().getCurrentScanline() == rasterBefore, "revision 19: the display raster keeps its phase through the button");
    if (!ownHandler) cyc = resetToEntry(m);
    int again = m.runToEntry(2, 3);
    check(again >= 0, "the reset button re-enters it within 3 frames (the Boot ROM, with its splash, never ran)");
    check(m.rd(ENTRIES) == 2, "...exactly once more");
    check(m.rd(KEPT) == 0x5C, "work RAM is kept");
    check(m.rd(MARKER) == 0xA5, "its program ran from the start again (it wrote its marker)");
    check(m.rd(NMIS) == (ownHandler ? 1 : 0), ownHandler ? "its own NMI handler ran exactly once" : "no handler of its own ran");
    CPU& cpu = m.sys.getCPU();
    check(cpu.getSP() == 0x01FF && cpu.getX() == 0 && cpu.getY() == 0 && cpu.getD() == 0 && cpu.getDB() == 0, "SP = $01FF, X = Y = D = DB = 0 (what a reset leaves)");
    check(m.rd(0x800000) == 0x10 && m.rd(0x800001) == 0x00 && m.rd(0x800002) == 0x80 && m.rd(0x800003) == 0x00, "the trampoline JMP $00:8000 is in work RAM, as after the boot");
    check(cpu.getFlags().I, "interrupts are off");
    if (cyc) std::printf("  info: reset button to the entry point (NMI + COP #$F8 + service): %llu CPU cycles\n", (unsigned long long)cyc);
}

void unflagged(const std::string& boot, const std::string& rom) {
    std::printf("cartridge without the flag, boot %s\n", boot == "none" ? "HLE" : "real");
    Machine m(boot, rom);
    if (!m.ok) { check(false, "loads"); return; }
    check(m.runToEntry(1, 1500) >= 0, "enters its program after the boot");
    m.sys.getCPU().writeByte(KEPT, 0x5C);
    m.sys.softReset();
    int quick = m.runToEntry(2, 3);
    if (boot == "none") {
        check(quick >= 0, "the HLE boot starts it again at once");
    } else {
        check(quick < 0, "the Boot ROM runs again (its splash is not over in 3 frames)");
        check(m.runToEntry(2, 1500) >= 0, "...and starts the cartridge after it");
    }
    check(m.rd(NMIS) == 0 && m.rd(KEPT) == 0x5C, "no NMI was taken, work RAM is kept (past the first KB the Boot ROM zeroes)");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: %s <bootrom.bin|none> <default.zpb> <handler.zpb> <noflag.zpb>\n", argv[0]);
        return 2;
    }
    const std::string boot = argv[1];
    flagged(boot, "default-vector", argv[2], false);
    flagged(boot, "own-handler", argv[3], true);
    flagged(boot, "default-vector", argv[2], false, 19);          // the old reset: the raster keeps running
    flagged(boot, "own-handler", argv[3], true, 19);
    unflagged(boot, argv[4]);
    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
