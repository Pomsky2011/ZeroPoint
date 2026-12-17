// Regression test for the cartridge audio ROM (revision 18): the ZPB container (header flags bit 1, windows + a tail word), the mixer reading its samples from
// $9000-$FFFF with the AROM bank latched at channel start, the APU's own bank register ($0080), and that a machine without an audio ROM is exactly what it
// was on revision 17.
#include "apu.h"
#include "rom.h"
#include "system.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace ZeroPoint;

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static void writeBlock(APU& apu, uint16_t addr, uint8_t byte1, const int8_t* s) {
    apu.writeByte(addr + 0, 0);
    apu.writeByte(addr + 1, byte1);
    apu.writeByte(addr + 2, 0);
    apu.writeByte(addr + 3, 0);
    for (int i = 0; i < 12; i++) apu.writeByte(addr + 4 + i, static_cast<uint8_t>(s[i]));
}

static void writeStl(APU& apu, uint16_t stl, uint16_t start) {
    apu.writeByte(stl + 0, start & 0xFF);
    apu.writeByte(stl + 1, start >> 8);
    apu.writeByte(stl + 2, 0);
    apu.writeByte(stl + 3, 0);
}

static void startChannel0(APU& apu, uint16_t stl) {
    apu.writeByte(0x00, 0x00); apu.writeByte(0x01, 0x10);   // pitch $1000: one sample a tick
    apu.writeByte(0x20, 255);
    apu.writeByte(0x30, 255);                               // full right: the output is the sample * 256
    apu.writeByte(0x50, stl & 0xFF);
    apu.writeByte(0x51, stl >> 8);
}

static std::vector<int> run(APU& apu, int frames) {
    std::vector<int> out;
    for (int i = 0; i < frames; i++) { apu.updateMMP(); out.push_back(apu.getMixedSampleRight() / 256); }
    return out;
}

// the 12 samples of block `blk` of bank `bank`'s window: values that tell the bank and the block apart
static void bankSamples(int bank, int blk, int8_t* s) { for (int i = 0; i < 12; i++) s[i] = static_cast<int8_t>(10 * (bank + 1) + 3 * blk + i - 40); }

// A window per bank: block 0 (not final) and block 1 (final, loops) hold a 24-sample sector at the window's start
static std::vector<uint8_t> makeAudioRom(int banks) {
    std::vector<uint8_t> rom(static_cast<size_t>(banks) * 12288, 0);
    for (int k = 0; k < banks; k++) for (int b = 0; b < 2; b++) {
        uint8_t* blk = &rom[static_cast<size_t>(k) * 12288 + 16 * b];
        blk[1] = b == 1 ? 0x04 : 0x00;
        int8_t s[12]; bankSamples(k, b, s);
        for (int i = 0; i < 12; i++) blk[4 + i] = static_cast<uint8_t>(s[i]);
    }
    return rom;
}

static std::vector<int> expected(int bank) {
    std::vector<int> v;
    for (int b = 0; b < 2; b++) { int8_t s[12]; bankSamples(bank, b, s); for (int i = 0; i < 12; i++) v.push_back(s[i]); }
    return v;
}

static std::vector<int> repeat(const std::vector<int>& cycle, int frames) {
    std::vector<int> v;
    for (int i = 0; i < frames; i++) v.push_back(cycle[i % cycle.size()]);
    return v;
}

// a ZPB image: header + code + audio windows + the tail word (n = windows, written as given)
static std::vector<uint8_t> makeImage(const std::vector<uint8_t>& windows, uint32_t tailN, uint8_t flags, size_t codeBytes = 256) {
    std::vector<uint8_t> data(codeBytes, 0xEA);
    data.insert(data.end(), windows.begin(), windows.end());
    for (int i = 0; i < 4; i++) data.push_back(static_cast<uint8_t>(tailN >> (8 * i)));
    std::vector<uint8_t> img(64, 0);
    std::memcpy(&img[0], "ZPB\0", 4);
    img[4] = 1; img[5] = flags; img[6] = 64;
    const uint32_t sz = static_cast<uint32_t>(data.size());
    for (int i = 0; i < 4; i++) img[8 + i] = static_cast<uint8_t>(sz >> (8 * i));
    img.insert(img.end(), data.begin(), data.end());
    return img;
}

int main() {
    std::printf("the container: header flag bit 1, windows at the end of the data, a tail word\n");
    {
        const auto win = makeAudioRom(3);
        ROM rom;
        check(rom.loadMemory(makeImage(win, 3, AUDIO_ROM_FLAG).data(), makeImage(win, 3, AUDIO_ROM_FLAG).size()), "a ROM with 3 windows loads");
        check(rom.getAudioRomBanks() == 3 && std::memcmp(rom.getAudioRom(), win.data(), win.size()) == 0, "...and hands the 3 windows over unchanged");
        auto plain = makeImage(win, 3, 0);
        ROM r2;
        check(r2.loadMemory(plain.data(), plain.size()) && r2.getAudioRomBanks() == 0 && r2.getAudioRom() == nullptr, "the same bytes without the flag have no audio ROM");
        auto zero = makeImage(win, 0, AUDIO_ROM_FLAG);
        auto many = makeImage(win, 19, AUDIO_ROM_FLAG);
        auto big = makeImage(win, 5, AUDIO_ROM_FLAG);   // claims 5 windows, holds 3 + code: too big for the data
        ROM r3, r4, r5;
        check(!r3.loadMemory(zero.data(), zero.size()), "0 windows is refused");
        check(!r4.loadMemory(many.data(), many.size()), "19 windows is refused (there are 18 banks)");
        check(!r5.loadMemory(big.data(), big.size()), "more windows than the data holds is refused");
    }

    std::printf("the mixer reads $D000+ from the bank selected when the channel started\n");
    {
        const auto win = makeAudioRom(3);
        APU apu;
        apu.setAudioRom(win.data(), 3);
        writeStl(apu, 0x7000, 0xD000);
        for (int bank = 0; bank < 3; bank++) {
            apu.writeByte(0x50, 0); apu.writeByte(0x51, 0);          // stop, then restart (the same address again would do nothing)
            apu.writeByte(0x0080, static_cast<uint8_t>(bank));
            startChannel0(apu, 0x7000);
            check(run(apu, 48) == repeat(expected(bank), 48), bank == 0 ? "bank 0's sector plays" : bank == 1 ? "bank 1's sector plays" : "bank 2's sector plays");
        }
        // bank latched at start: select 1, start, then change the register before the first mix
        apu.writeByte(0x50, 0); apu.writeByte(0x51, 0);
        apu.writeByte(0x0080, 1);
        startChannel0(apu, 0x7000);
        apu.writeByte(0x0080, 2);
        check(run(apu, 24) == repeat(expected(1), 24), "a bank change after the start does not move a playing note (bank 1 kept)");
        // ... and the next note picks up the new bank
        apu.writeByte(0x50, 0); apu.writeByte(0x51, 0);
        startChannel0(apu, 0x7000);
        check(run(apu, 24) == repeat(expected(2), 24), "the next note starts from the new bank");
    }

    std::printf("a sample runs from the SST into the AROM window\n");
    {
        const auto win = makeAudioRom(3);
        APU apu;
        apu.setAudioRom(win.data(), 3);
        int8_t s[12];
        for (int i = 0; i < 12; i++) s[i] = static_cast<int8_t>(100 - i);
        writeBlock(apu, 0xCFF0, 0x00, s);          // the last SST block, not final: the sector goes on at $D000
        writeStl(apu, 0x7000, 0xCFF0);
        apu.writeByte(0x0080, 2);
        startChannel0(apu, 0x7000);
        std::vector<int> want;
        for (int i = 0; i < 12; i++) want.push_back(s[i]);
        for (int b = 0; b < 2; b++) { int8_t t[12]; bankSamples(2, b, t); for (int i = 0; i < 12; i++) want.push_back(t[i]); }
        check(run(apu, 36) == want, "12 SST samples, then bank 2's 24, with no gap");
    }

    std::printf("the bank register\n");
    {
        const auto win = makeAudioRom(3);
        APU apu;
        apu.setAudioRom(win.data(), 3);
        apu.writeByte(0x0080, 2);
        check(apu.readByte(0x0080) == 2, "reads back the bank written");
        apu.writeByte(0x0080, 200);
        check(apu.readByte(0x0080) == 2, "a bank above the last (18+) is ignored, the old one stays");
        apu.setROMBank(1);   // the CPU's APU_ROMBANK path
        check(apu.readByte(0x0080) == 1, "the CPU's bank write shows in the register");
        writeStl(apu, 0x7000, 0xD000);
        startChannel0(apu, 0x7000);
        check(run(apu, 24) == repeat(expected(1), 24), "...and selects the bank the mixer reads");
    }

    std::printf("without an audio ROM the machine is what it was on revision 17\n");
    {
        APU apu;
        writeStl(apu, 0x7000, 0xD000);
        apu.writeByte(0x0080, 2);
        const uint8_t marker = 0x5A;
        apu.loadROM(&marker, 1, 0xD000);                  // a byte in bank 0's window: it is still what $D000 shows only if the bank did not move
        check(apu.readByte(0x0080) == 2, "$0080 is plain memory (stored, no effect)");
        check(apu.readByte(0xD000) == 0x5A, "...it does not select a bank");
        apu.setROMBank(3);
        check(apu.readByte(0x0080) == 2, "...the CPU's bank write does not touch it");
        startChannel0(apu, 0x7000);
        check(run(apu, 24) == std::vector<int>(24, 0), "a sample at $D000 is silent");
        APU same, other;
        same.setROMBank(0);
        other.setROMBank(5);
        writeStl(same, 0x7000, 0x9000); writeStl(other, 0x7000, 0x9000);
        int8_t s[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        writeBlock(same, 0x9000, 0x04, s); writeBlock(other, 0x9000, 0x04, s);
        startChannel0(same, 0x7000); startChannel0(other, 0x7000);
        run(same, 30); run(other, 30);
        other.setROMBank(0);
        check(same.stateHash() == other.stateHash(), "starting a channel under another bank leaves no trace in the state hash");
    }

    std::printf("the audio ROM is ROM: it survives reset, and leaves with the cartridge\n");
    {
        const auto win = makeAudioRom(2);
        APU apu;
        apu.setAudioRom(win.data(), 2);
        apu.reset();
        writeStl(apu, 0x7000, 0xD000);
        apu.writeByte(0x0080, 1);
        startChannel0(apu, 0x7000);
        check(run(apu, 24) == repeat(expected(1), 24), "still there after an APU reset");
        apu.clearAudioRom();
        writeStl(apu, 0x7000, 0xD000);
        apu.writeByte(0x50, 0); apu.writeByte(0x51, 0);
        startChannel0(apu, 0x7000);
        check(run(apu, 24) == std::vector<int>(24, 0) && !apu.hasAudioRom(), "gone after clearAudioRom()");
    }

    std::printf("System: a cartridge brings its audio ROM, a yank takes it, another cartridge replaces it\n");
    {
        const auto win = makeAudioRom(3);
        System sys;
        const auto img = makeImage(win, 3, AUDIO_ROM_FLAG);
        check(sys.loadROMImage(img) && sys.getAPU().hasAudioRom(), "loading the cartridge maps its audio ROM");
        sys.reset();
        check(sys.getAPU().hasAudioRom(), "...through a reset");
        sys.hardReset();
        check(sys.getAPU().hasAudioRom(), "...through a power cycle");
        sys.ejectCartridge();
        check(!sys.getAPU().hasAudioRom(), "a yank takes it");
        check(sys.insertCartridge(img) && sys.getAPU().hasAudioRom(), "inserting one brings it back");
        const auto plain = makeImage(std::vector<uint8_t>(), 0, 0);
        check(sys.insertCartridge(plain) && !sys.getAPU().hasAudioRom(), "swapping for one without drops it");
    }

    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
